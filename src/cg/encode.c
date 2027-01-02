#include "graph.h"
#include "machine.h"
#include "terms.h"
#include <string.h>

/* Instructions become 64-bit words. Field positions follow docs/USSE.md.
 * Neighbouring words that differ only in evenly spaced register numbers are
 * merged into repeated ones. Waits, phases and scheduling bits come last. */

#define AT(value,at) ((uint64_t)(value)<<(at))
#define BIT(at) (UINT64_C(1)<<(at))
#define GET(word,at,width) ((unsigned)((word)>>(at) & (BIT(width)-1)))

typedef enum {
    WORD_OTHER, WORD_VMAD, WORD_VMUL, WORD_DOT, WORD_MAD, WORD_DUAL, WORD_SCALAR, WORD_MOVE, WORD_PACK,
    WORD_TEST, WORD_BIT, WORD_SAMPLE, WORD_MEMORY, WORD_ADDRESS
} Layout;

typedef struct { unsigned extended, bank, number; } Code;

static const uint64_t NOP = UINT64_C(0xf800014000000000), PHASE = UINT64_C(0xfa44070000000000);
static const uint64_t EMIT = UINT64_C(0xfb275000a0200000), WAIT = UINT64_C(0xf920000000000000);

typedef struct {
    uint64_t bits;
    uint8_t layout, issues; /* instructions or pairs merged into this word */
    uint8_t apart;          /* its result feeds a VDUAL, which forbids merging it with others */
    uint8_t label, tail;    /* branch target, last word of a phase */
    int32_t first;          /* first instruction, -1 for words that have none */
    int32_t rest[3];        /* those of the other issues */
} Word;

typedef LIST(Word) WordList;

typedef struct {
    Cg *cg;
    const Instruction *in;
    uint32_t count;
    int secondary;
    WordList words;
} Encoder;

/* Operand fields ---------------------------------------------------------- */

static const char lane_names[] = "xyzw012h-";
/* Fixed selectors. The first 16 of four_lanes also serve VMUL, VMOV and VDP. */
static const char four_lanes[] =
    "xxxxyyyyzzzzwwwwxyzwyzwwxyzzxxyzxyxyxywzzxywzwzwyzxzxxyyxzwwxyz1"
    "yzxwzwxyxzwyyywwwyzwwzwzxyzxzzwwxwzxyyyxyyyzxzywxxxyzyxwyyzzzzzy";
static const char three_lanes[] =
    "xxxyyyzzzwwwxyzyzwxxyxyxyyxyyzzxyxzyyzxzyxzzyxy1"
    "xyyyxyxxzyxxxy0x10000111hhh222x00";
static const char mad_lanes[3][33] = {
    "xxxxyyyyzzzzwwwwxyzwyzxwxywwzwxy", "xxxxyyyyzzzzwwwwxyzwxyyzyywwwyzw", "xxxxyyyyzzzzwwwwxyzwxzwwxxyzxyzz"
};

/* The first of the selectors, each of size lanes, that offers all wanted lanes. */
static int selector(const char *table, unsigned entries, unsigned size, const uint8_t *lane) {
    for (unsigned i = 0; i < entries; ++i) {
        unsigned k = 0;
        while (k < 4 && (lane[k] == LANE_NONE || (k < size && table[i*size+k] == lane_names[lane[k]]))) ++k;
        if (k == 4) return (int)i;
    }
    return -1;
}

static int register_code(const Encoder *e, const Source *s, unsigned width, int paired, Code *out) {
    unsigned n = s->index, own = e->secondary ? 2 : 3;
    if (s->bank == BANK_INTERNAL) n += (1u<<width)-4;
    else if (paired && s->bank != BANK_IMMEDIATE && s->bank != BANK_SPECIAL) {
        if (n & 1) return 0;
        n /= 2;
    }
    if (s->indexed) {
        if (n >> (width-2)) return 0;
        n |= (s->bank == BANK_TEMP ? 0u : s->bank == BANK_OUTPUT ? 1u : s->bank == BANK_PA ? 2u : own)<<(width-2);
        *out = (Code){1,s->indexed == 1 ? 0 : 3,n};
        return 1;
    }
    switch (s->bank) {
    case BANK_TEMP: case BANK_INTERNAL: *out = (Code){0,0,n}; break;
    case BANK_OUTPUT: *out = (Code){0,1,n}; break;
    case BANK_PA: *out = (Code){0,2,n}; break;
    case BANK_SA: *out = (Code){0,own,n}; break;
    case BANK_SPECIAL: *out = (Code){1,1,64+n}; break;
    case BANK_IMMEDIATE: *out = (Code){1,2,s->value[0]}; break;
    default: return 0;
    }
    return !(out->number >> width);
}

/* Bits of one lane of a hardware constant as binary32. Returns 0 past the table. */
/* Half constants are compared after rounding. */
static uint32_t constant_bits(uint32_t value, int half) { return half ? cg_half(value) : value; }
static int constant_lane(unsigned slot, unsigned lane, int half, uint32_t *bits) {
    GxpOperand o = {0};
    float value;
    o.bank = GXP_BANK_CONSTANT;
    o.format = half ? GXP_FMT_F16 : GXP_FMT_F32;
    o.value = slot;
    if (!gxp_constant(&o,lane,&value)) return 0;
    memcpy(bits,&value,sizeof *bits);
    *bits = constant_bits(*bits,half);
    return 1;
}

/* The lane that a letter of a swizzle names, or -1 for a constant. */
static int letter_lane(char c) { return c == 'w' ? LANE_W : c >= 'x' && c <= 'z' ? c-'x' : -1; }
/* The first constant register that holds the values of all masked lanes, read
 * through a fixed selector if there is a table and freely otherwise. */
static int constant_code(const uint32_t *value, unsigned mask, int half, const char *table, unsigned entries, unsigned size,
                         Code *out, uint8_t *lane) {
    uint32_t bits;
    for (unsigned slot = 0; constant_lane(slot,0,half,&bits); ++slot) {
        for (unsigned i = 0; i < (table ? entries : 1); ++i) {
            unsigned k;
            for (k = 0; k < 4; ++k) {
                lane[k] = LANE_NONE;
                if (!(mask>>k & 1)) continue;
                if (table) {
                    int at = k < size ? letter_lane(table[i*size+k]) : -1;
                    if (at < 0 || !constant_lane(slot,(unsigned)at,half,&bits) || bits != constant_bits(value[k],half)) break;
                    lane[k] = (uint8_t)at;
                } else {
                    unsigned c = 0;
                    while (c < 4 && !(constant_lane(slot,c,half,&bits) && bits == constant_bits(value[k],half))) ++c;
                    if (c == 4) break;
                    lane[k] = (uint8_t)c;
                }
            }
            if (k == 4) { *out = (Code){1,1,slot}; return 1; }
        }
    }
    return 0;
}

/* The first slot that has one of both values while the other one lies there or in the next slot. */
int cg_constant_pair(const uint32_t *bits, unsigned *slot, uint8_t *lane) {
    uint32_t held[4];
    for (unsigned n = 0; constant_lane(n,0,0,held); ++n) {
        unsigned found[2], lanes = constant_lane(n+1,0,0,held+2) ? 4 : 2;
        (void)constant_lane(n,1,0,held+1);
        if (lanes > 2) (void)constant_lane(n+1,1,0,held+3);
        for (unsigned k = 0; k < 2; ++k) for (found[k] = 0; found[k] < lanes && held[found[k]] != bits[k];) ++found[k];
        if (found[0] >= lanes || found[1] >= lanes || (found[0] > 1 && found[1] > 1)) continue;
        *slot = n;
        for (unsigned k = 0; k < 2; ++k) lane[k] = (uint8_t)found[k];
        return !found[0] && found[1] == 1 ? 1 : 2;
    }
    return 0;
}

/* A constant that is loaded into one lane is looked for from the register that this lane has in a vector. */
static int lane_constant(const Source *s, unsigned mask, int half, Code *out, uint8_t *lane) {
    unsigned at = 0;
    uint32_t bits;
    while (!(mask>>at & 1)) ++at;
    if (half || !at || mask != 1u<<at) return 0;
    for (unsigned slot = at/2; constant_lane(slot,at & 1,half,&bits); ++slot) if (bits == s->value[at]) {
        memset(lane,LANE_NONE,4);
        lane[at] = (uint8_t)(at & 1);
        *out = (Code){1,1,slot};
        return 1;
    }
    return 0;
}

static int operand(const Encoder *e, const Source *s, unsigned mask, int half, unsigned width, const char *table, unsigned entries,
                   unsigned size, Code *out, uint8_t *lane) {
    if (s->bank == BANK_CONSTANT && s->index) {
        *out = (Code){1,1,s->index-1u};
        for (unsigned k = 0; k < 4; ++k) lane[k] = mask>>k & 1 ? k & 1 : LANE_NONE;
        return 1;
    }
    if (s->bank == BANK_CONSTANT) return constant_code(s->value,mask,half,table,entries,size,out,lane);
    for (unsigned k = 0; k < 4; ++k) lane[k] = mask>>k & 1 ? s->lane[k] : LANE_NONE;
    return register_code(e,s,width,1,out);
}

/* Places the bank and number of source 1 or 2. */
static uint64_t first_source(Code c, unsigned at) { return AT(c.extended,49) | AT(c.bank,30) | AT(c.number,at); }
static uint64_t second_source(Code c, unsigned at) { return AT(c.extended,48) | AT(c.bank,28) | AT(c.number,at); }

static int destination(const Encoder *e, const Destination *d, unsigned width, int paired, unsigned at, uint64_t *w) {
    Code c;
    if (d->bank == BANK_INDEX) c = (Code){1,2,d->index};
    else {
        Source s = {0};
        s.bank = d->bank;
        s.indexed = d->indexed;
        s.index = d->index;
        if (d->bank < BANK_PA || d->bank > BANK_INTERNAL || !register_code(e,&s,width,paired,&c)) return 0;
        if (d->indexed) c = (Code){d->indexed != 1,3,c.number};
        else if (d->bank == BANK_SA && !e->secondary) c = (Code){1,0,c.number};
    }
    *w |= AT(c.extended,51) | AT(c.bank,32) | AT(c.number,at);
    return 1;
}

static uint64_t modifiers(const Source *s) { return (uint64_t)(s->negative | s->absolute<<1); }

/* Predicate codes of the vector and the short forms, 255 where there is none. */
static const uint8_t vector_when[] = {0,1,2,3,255,4,5}, short_when[] = {0,1,255,255,255,2,255};

/* A half vector in unified registers is masked by whole registers. */
static int pair_mask(const Instruction *i, int half, unsigned *mask) {
    *mask = i->dst.mask;
    if (!half || i->dst.bank == BANK_INTERNAL) return 1;
    unsigned low = *mask & 3, high = *mask >> 2;
    *mask = (low != 0) | (high != 0)<<2;
    return (low == 0 || low == 3) && (high == 0 || high == 3);
}

/* Instruction forms -------------------------------------------------------- */

static int encode_vmul(const Encoder *e, const Instruction *i, uint64_t *w) {
    const Source *a = i->src, *b = i->src+1;
    int half = i->to == FORMAT_F16;
    unsigned mask = i->dst.mask, read = i->op == MOP_DOT ? 15 : mask;
    unsigned when = vector_when[i->when];
    uint8_t lane[4];
    Code c;
    if (when == 255 || b->negative) return 0;
    if (i->op == MOP_DOT && i->detail == 3 && a->lane[3] != LANE_0 && b->lane[3] != LANE_0) return 0; /* it multiplies four lanes */
    *w = AT(half ? 2 : 1,59) | AT(when,56) | AT(mask,39) | AT(modifiers(a),37) | AT(b->absolute,36) | AT(i->op-MOP_MUL,12);
    if (!destination(e,&i->dst,6,1,22,w)) return 0;
    if (a->bank == BANK_CONSTANT) {
        unsigned first = 0, same = 1;
        while (!(read>>first & 1)) ++first;
        uint32_t value = a->value[first];
        for (unsigned k = first; k < 4; ++k) if (read>>k & 1 && a->value[k] != value) same = 0;
        /* A neutral operand comes from the selector constants. */
        if (!half && same && b->bank == BANK_CONSTANT) for (unsigned k = 0; k < 4; ++k) if (read>>k & 1 && a->lane[k] > LANE_W && a->lane[k] != LANE_NONE) same = 0;
        if (!half && same && b->bank != BANK_CONSTANT) {
            uint32_t neutral = i->op == MOP_MUL ? 0x3f800000u : i->op == MOP_ADD ? 0 : ~0u;
            if (!b->absolute && (!a->negative || !value) && value == neutral && (((mask & 3) == 3 && a->lane[first] > LANE_W) || (a->lane[first] > LANE_W && a->lane[first] != LANE_NONE))) same = 0;
        }
        unsigned literal = 0, selectors = 0;
        for (unsigned k = 0; k < 4; ++k) if (read>>k & 1 && a->lane[k] != LANE_NONE) {
            if (a->lane[k] <= LANE_W) literal |= 1u<<k;
            else selectors |= 1u<<k;
        }
        if (same) {
            if (!constant_code(a->value,1u<<first,half,NULL,0,0,&c,lane)) return 0;
            memset(lane,lane[first],4);
        } else if (literal && selectors) { /* a literal beside selector constants */
            if (!constant_code(a->value,literal,half,NULL,0,0,&c,lane)) return 0;
            for (unsigned k = 0; k < 4; ++k) if (!(literal>>k & 1)) lane[k] = selectors>>k & 1 ? a->lane[k] : LANE_X;
        } else {
            c = (Code){1,2,0};
            for (unsigned k = 0; k < 4; ++k) {
                static const uint32_t constants[] = {0,0x3f800000u,0x40000000u,0x3f000000u};
                unsigned n = 0;
                lane[k] = LANE_NONE;
                if (!(read>>k & 1)) continue;
                while (n < 4 && constants[n] != a->value[k]) ++n;
                if (n == 4) return 0;
                lane[k] = (uint8_t)(LANE_0+n);
            }
            unsigned one = lane[first], alike = 1;
            for (unsigned k = 0; k < 4; ++k) alike = alike && (lane[k] == LANE_NONE || lane[k] == one);
            for (unsigned k = 0; k < 4; ++k) if (lane[k] == LANE_NONE)
                lane[k] = a->lane[k] != LANE_NONE ? a->lane[k] : (uint8_t)(alike ? one : k);
        }
    } else {
        if (!register_code(e,a,6,1,&c)) return 0;
        for (unsigned k = 0; k < 4; ++k) lane[k] = a->lane[k] == LANE_NONE ? LANE_X : a->lane[k];
    }
    unsigned select = lane[0] | lane[1]<<3 | lane[2]<<6 | (unsigned)lane[3]<<9;
    *w |= first_source(c,6) | AT(select & 127,15) | AT(select>>7 & 3,34) | AT(select>>9 & 1,50) | AT(select>>10,53);
    if (!operand(e,b,read,half,6,four_lanes,16,4,&c,lane)) return 0;
    int swizzle = selector(four_lanes,16,4,lane);
    if (swizzle < 0) return 0;
    *w |= second_source(c,0) | AT(swizzle,44);
    return 1;
}

static int encode_vmad(const Encoder *e, const Instruction *i, uint64_t *w) {
    const Source *s = i->src;
    int half = i->to == FORMAT_F16, swizzle[3];
    unsigned mask, when = short_when[i->when];
    Code c[3];
    if (when == 255 || s[0].negative || !pair_mask(i,half,&mask)) return 0;
    *w = AT(half,58) | AT(when,56) | AT(mask,39) | AT(s[0].absolute,50) | AT(modifiers(s+1),37) | AT(modifiers(s+2),35);
    if (!destination(e,&i->dst,6,1,22,w) || *w & BIT(51)) return 0;
    for (unsigned k = 0; k < 3; ++k) {
        uint8_t lane[4];
        if (!operand(e,s+k,i->dst.mask,half,6,mad_lanes[k],8,4,c+k,lane)) return 0;
        swizzle[k] = selector(mad_lanes[k],8,4,lane);
        if (swizzle[k] < 0) return 0;
    }
    if (c[0].extended || c[0].bank & 1) return 0;
    *w |= AT(c[0].bank>>1,34) | AT(c[0].number,12) | AT(swizzle[0] & 3,18) | AT(swizzle[0]>>2,53) |
          first_source(c[1],6) | AT(swizzle[1] & 3,20) | AT(swizzle[1]>>2,44) | second_source(c[2],0) | AT(swizzle[2],45);
    return 1;
}

static int is_filled(const Source *s, unsigned mask, uint32_t value) {
    if (s->bank != BANK_CONSTANT) return 0;
    for (unsigned k = 0; k < 4; ++k) if (mask>>k & 1 && s->value[k] != value) return 0;
    return 1;
}

/* a*b+c where b and c are internal. One of them can be the constant that makes this a product or a sum. */
static int encode_mad(const Encoder *e, const Instruction *i, uint64_t *w) {
    const Source *s = i->src;
    unsigned mask = i->dst.mask, when = vector_when[i->when];
    int one = is_filled(s+1,mask,0x3f800000u), zero = is_filled(s+2,mask,0), three = one || zero, swizzle[3];
    const char *table = three ? three_lanes : four_lanes;
    unsigned size = three ? 3 : 4, entries = three ? 27 : 32;
    uint8_t lane[4];
    Code c;
    if (i->to != FORMAT_F32 || when == 255 || (three && mask > 7)) return 0;
    if ((!one && s[1].bank != BANK_INTERNAL) || (!zero && s[2].bank != BANK_INTERNAL)) return 0;
    *w = AT(3,59) | AT(when,56) | BIT(53) | AT(!three,52) | AT(3,47) | AT(mask,39);
    unsigned number = 0;
    while (number < 3 && !(mask>>number & 1)) ++number;
    number = three && s[0].bank == BANK_CONSTANT && (is_filled(s,mask,0x3f800000u) || is_filled(s,mask,0)) ? s[0].lane[number] : LANE_NONE;
    if (!destination(e,&i->dst,6,1,22,w)) return 0;
    if (number == LANE_0 || number == LANE_1) { /* a selector names the constant without a register */
        c = (Code){1,2,0};
        memset(lane,(int)number,4);
    } else if (!operand(e,s,mask,0,6,table,entries,size,&c,lane)) return 0;
    for (unsigned k = 0; k < 3; ++k) {
        if (k || s[0].bank != BANK_CONSTANT) memcpy(lane,s[k].lane,4);
        if (three) lane[3] = LANE_NONE;
        else for (unsigned l = 0; l < 4; ++l) if (!(mask>>l & 1)) lane[l] = LANE_NONE;
        swizzle[k] = k == 1 && one ? 23 : k == 2 && zero ? 22 : selector(table,entries,size,lane);
        if (swizzle[k] >= 0) continue;
        /* The lanes that are not written are only a wish. */
        for (unsigned l = 0; l < 4; ++l) if (!(mask>>l & 1)) lane[l] = LANE_NONE;
        swizzle[k] = selector(table,entries,size,lane);
    }
    if (swizzle[0] < 0 || swizzle[1] < 0 || swizzle[2] < 0) return 0;
    *w |= AT(c.extended,49) | AT(c.bank,30) | AT(c.number,0) | AT(swizzle[0] & 15,6) | AT(swizzle[0]>>4,10) |
          AT(s[0].negative,38) | AT(s[0].absolute,37) |
          AT(one ? 0 : s[1].index,28) | AT(swizzle[1] & 15,18) | AT(swizzle[1]>>4,34) | AT(s[1].negative,11) | AT(s[1].absolute,46) |
          AT(zero ? 0 : s[2].index,12) | AT(swizzle[2] & 15,14) | AT(swizzle[2]>>4,54) | AT(s[2].negative,36) | AT(s[2].absolute,35);
    return 1;
}

/* A dot product whose second operand is internal. */
static int encode_dot(const Encoder *e, const Instruction *i, uint64_t *w) {
    const Source *a = i->src, *b = i->src+1;
    unsigned when = vector_when[i->when], four = i->detail == 4;
    uint8_t lane[4];
    Code c;
    uint8_t free[4];
    if (i->to != FORMAT_F32 || when == 255 || b->bank != BANK_INTERNAL || b->negative) return 0;
    if (a->bank != BANK_CONSTANT && a->lane[3] == LANE_0 && b->lane[3] == LANE_1) return 0; /* VMUL does it */
    *w = AT(3,59) | AT(when,56) | AT(four,52) | AT(3,47) | AT(i->dst.mask,39);
    if (!destination(e,&i->dst,6,1,22,w)) return 0;
    if (a->bank == BANK_CONSTANT) {
        if (!constant_code(a->value,four ? 15 : 7,0,NULL,0,0,&c,free)) return 0;
        if (!four) free[3] = free[0] == free[1] && free[1] == free[2] ? free[0] : LANE_X;
    } else {
        if (!register_code(e,a,6,1,&c)) return 0;
        for (unsigned k = 0; k < 4; ++k) free[k] = a->lane[k] == LANE_NONE ? LANE_X : a->lane[k];
    }
    memcpy(lane,b->lane,4);
    if (!four) lane[3] = LANE_NONE;
    int swizzle = selector(four ? four_lanes : three_lanes,16,four ? 4 : 3,lane);
    if (swizzle < 0) return 0;
    *w |= AT(c.extended,49) | AT(c.bank,30) | AT(c.number,0) | AT(a->negative,38) | AT(a->absolute,37) |
          AT(b->index,28) | AT(swizzle,18) | AT(b->absolute,46);
    for (unsigned k = 0; k < 4; ++k) *w |= AT(free[k],6+3*k);
    return 1;
}

static unsigned short_format(unsigned f) { return f == FORMAT_F32 ? 0 : f == FORMAT_F16 ? 1 : 2; }

static int encode_scalar(const Encoder *e, const Instruction *i, uint64_t *w) {
    const Source *a = i->src;
    uint8_t lane[4];
    Code c;
    *w = AT(6,59) | AT(i->when,56) | AT(short_format(i->to),53) | AT(i->op-MOP_RCP,41) | AT(short_format(i->from),39) |
         AT(modifiers(a),37) | AT(i->dst.mask,0);
    if (!destination(e,&i->dst,7,1,21,w) || !operand(e,a,1,i->from == FORMAT_F16,7,NULL,0,0,&c,lane)) return 0;
    *w |= AT(c.extended,49) | AT(c.bank,30) | AT(c.number,7) | AT(lane[0],35);
    return 1;
}

static int move_format(unsigned f, unsigned *code, int *paired) {
    *paired = f == FORMAT_F16 || f == FORMAT_F32 || f == FORMAT_FX10;
    switch (f) {
    case FORMAT_S8: *code = 0; return 1;
    case FORMAT_S16: *code = 1; return 1;
    case FORMAT_U32: case FORMAT_S32: *code = 2; return 1;
    case FORMAT_FX10: *code = 3; return 1;
    case FORMAT_F16: *code = 4; return 1;
    case FORMAT_F32: *code = 5; return 1;
    default: return 0;
    }
}

static int encode_move(const Encoder *e, const Instruction *i, uint64_t *w) {
    const Source *a = i->src;
    unsigned format, mask;
    int paired;
    Code c;
    if (a->bank == BANK_CONSTANT && a->index && i->dst.mask > 3) return 0; /* two slots */
    if (a->negative || a->absolute || i->src[1].bank || !move_format(i->to,&format,&paired) || !pair_mask(i,i->to == FORMAT_F16,&mask)) return 0;
    *w = AT(7,59) | AT(i->when,56) | AT(format,40) | AT(paired ? mask : 1,24);
    if (!destination(e,&i->dst,6,paired,18,w)) return 0;
    int swizzle = 4;
    if (a->bank == BANK_IMMEDIATE || !paired) {
        if (i->dst.bank == BANK_INTERNAL || !register_code(e,a,6,paired,&c)) return 0;
    } else {
        uint8_t lane[4];
        if (!(a->bank == BANK_CONSTANT && !a->index && lane_constant(a,i->dst.mask,i->to == FORMAT_F16,&c,lane)) &&
            !operand(e,a,i->dst.mask,i->to == FORMAT_F16,6,four_lanes,16,4,&c,lane)) return 0;
        /* One pair of unified registers holds two full lanes. */
        if (i->to == FORMAT_F32 && a->bank != BANK_INTERNAL && a->bank != BANK_CONSTANT)
            for (unsigned k = 0; k < 4; ++k) if (lane[k] != LANE_NONE && lane[k] > LANE_Y) return 0;
        swizzle = selector(four_lanes,16,4,lane);
        if (swizzle < 0) return 0;
    }
    *w |= first_source(c,6) | AT(swizzle,35);
    return 1;
}

/* Finds a constant register that yields the values through the given selector. */
static int chosen_constant(const Source *s, unsigned mask, int half, const char *lanes, Code *out) {
    uint32_t bits;
    for (unsigned slot = s->index ? s->index-1u : 0; constant_lane(slot,0,half,&bits); ++slot) {
        unsigned k = 0;
        while (k < 4 && (!(mask>>k & 1) || (letter_lane(lanes[k]) >= 0 && constant_lane(slot,(unsigned)letter_lane(lanes[k]),half,&bits) &&
                                           bits == constant_bits(s->value[k],half)))) ++k;
        if (k == 4) { *out = (Code){1,1,slot}; return 1; }
    }
    return 0;
}

static int encode_choose(const Encoder *e, const Instruction *i, uint64_t *w) {
    const Source *s = i->src;
    unsigned format, mask;
    int paired, half = i->to == FORMAT_F16;
    Code c[3];
    uint8_t lane[4];
    if (!move_format(i->to,&format,&paired) || !pair_mask(i,half,&mask)) return 0;
    *w = AT(7,59) | AT(i->when,56) | AT(i->detail ? 2 : 1,46) | AT(format,40) | AT(paired ? mask : 15,24) |
         AT(i->relation == REL_LT || i->relation == REL_LE,54) | AT(i->relation == REL_NE || i->relation == REL_LE,39);
    if (!destination(e,&i->dst,6,paired,18,w)) return 0;
    if (!paired) {
        for (unsigned k = 0; k < 3; ++k) {
            if (s[k].bank == BANK_IMMEDIATE) {
                if (s[k].value[0] != ~0u) return 0;
                c[k] = (Code){1,1,56};
            } else if (!register_code(e,s+k,6,0,c+k)) return 0;
        }
        *w |= AT(4,35);
    } else {
        int swizzle = 0;
        if (!operand(e,s,i->dst.mask,half,6,NULL,0,0,c,lane)) return 0;
        for (; swizzle < 16; ++swizzle) {
            const char *lanes = four_lanes+4*swizzle;
            unsigned k;
            for (k = 1; k < 3; ++k) {
                uint8_t wanted[4];
                if (s[k].bank == BANK_CONSTANT) {
                    if (!chosen_constant(s+k,i->dst.mask,half,lanes,c+k)) break;
                    continue;
                }
                for (unsigned n = 0; n < 4; ++n) wanted[n] = i->dst.mask>>n & 1 && s[k].bank != BANK_IMMEDIATE ? s[k].lane[n] : LANE_NONE;
                if (selector(lanes,1,4,wanted) || !register_code(e,s+k,6,1,c+k)) break;
            }
            if (k == 3) break;
        }
        if (swizzle == 16) return 0;
        *w |= AT(swizzle,35);
        if (selector("xyzw",1,4,lane)) return 0;
    }
    if (!c[0].extended && c[0].bank & 1) return 0;
    *w |= AT(c[0].extended,50) | AT(c[0].bank>>1,34) | AT(c[0].number,12) | first_source(c[1],6) | second_source(c[2],0);
    return 1;
}

static int is_real(unsigned format) { return format == FORMAT_F16 || format == FORMAT_F32; }

/* Conversions, and copies that read two register pairs. */
static int encode_pack(const Encoder *e, const Instruction *i, uint64_t *w) {
    const Source *a = i->src, *b = i->src+1;
    unsigned c[4] = {0,0,0,0}, mask = i->dst.mask, low = 0;
    int wide = i->from == FORMAT_F32, real = is_real(i->from);
    Code first, second = {1,2,0};
    uint8_t lane[4];
    if (i->to > FORMAT_FX10 || i->from > FORMAT_FX10 || a->negative || a->absolute) return 0;
    if (a->bank != BANK_CONSTANT && a->bank != BANK_IMMEDIATE) /* a pack selects no constants */
        for (unsigned k = 0; k < 4; ++k) if (mask>>k & 1 && a->lane[k] > LANE_W && a->lane[k] != LANE_NONE) return 0;
    *w = AT(8,59) | AT(i->when,56) | AT(i->from,41) | AT(i->to,38) | AT(mask,34) | AT(i->scaled,18);
    if (!destination(e,&i->dst,7,0,21,w)) return 0;
    if (b->bank) {
        /* Lanes X and Y read source 1, Z and W source 2. */
        if (!wide || !register_code(e,a,6,1,&first) || !register_code(e,b,6,1,&second)) return 0;
        for (unsigned k = 0; k < 4; ++k) if (mask>>k & 1 && a->lane[k] <= LANE_W) c[k] = a->lane[k];
    } else {
        unsigned slot;
        if (a->bank == BANK_CONSTANT && !a->index && wide && i->to == FORMAT_F32 && (mask == 3 || mask == 12)) { /* two values */
            unsigned at = mask == 3 ? 0 : 2;
            if (!cg_constant_pair(a->value+at,&slot,lane+at)) return 0;
            first = (Code){1,1,slot};
            if (lane[at] > 1 || lane[at+1] > 1) second = (Code){1,1,slot+1};
            c[at] = lane[at];
            c[at+1] = lane[at+1];
            *w |= first_source(first,8) | second_source(second,1) | AT(c[0] & 1,0) | AT(c[1],16) | AT(c[2],14) | AT(c[3],19) | AT(c[0]>>1,7);
            return 1;
        }
        if (a->bank == BANK_CONSTANT && a->index) { /* two neighbouring slots */
            if (!wide) return 0;
            first = (Code){1,1,a->index-1u};
            second = (Code){1,1,a->index};
            for (unsigned k = 0; k < 4; ++k) lane[k] = mask>>k & 1 ? (uint8_t)k : LANE_NONE;
        } else if (a->bank == BANK_CONSTANT) {
            if (!constant_code(a->value,mask,!wide,NULL,0,0,&first,lane)) return 0;
        } else {
            if (!register_code(e,a,real ? 6 : 7,real,&first)) return 0;
            for (unsigned k = 0; k < 4; ++k) lane[k] = mask>>k & 1 && a->bank != BANK_IMMEDIATE ? a->lane[k] : LANE_NONE;
        }
        if (!real && a->bank != BANK_IMMEDIATE) {
            low = first.number & 1;
            first.number >>= 1;
        }
        unsigned pairs = 0, n = 0;
        for (unsigned k = 0; k < 4; ++k) if (lane[k] != LANE_NONE) pairs |= 1u<<(lane[k]>>1);
        if (wide && a->bank != BANK_INTERNAL && a->bank != BANK_CONSTANT && pairs & 2) {
            if (pairs == 3) second = (Code){first.extended,first.bank,first.number+1};
            else {
                ++first.number;
                for (unsigned k = 0; k < 4; ++k) if (lane[k] != LANE_NONE) lane[k] -= 2;
            }
        }
        for (unsigned k = 0; k < 4; ++k) {
            if (a->bank == BANK_IMMEDIATE && real && i->to == i->from) c[k] = k;
            if (lane[k] != LANE_NONE) c[is_real(i->to) ? k : n++] = lane[k];
        }
    }
    *w |= first_source(first,8) | second_source(second,1) | AT(c[0] & 1,0) | AT(c[1],16) | AT(c[2],14) | AT(c[3],19);
    *w |= wide ? AT(c[0]>>1,7) : AT(c[0]>>1,1) | AT(low,7);
    return 1;
}

static int encode_test(const Encoder *e, const Instruction *i, uint64_t *w) {
    static const uint8_t relations[][3] = {{0,1,1},{0,2,1},{1,2,1},{1,1,0},{2,2,1},{2,1,0}}; /* sign, zero, both */
    const Source *a = i->src, *b = i->src+1;
    const uint8_t *r = relations[i->relation];
    int half = i->from == FORMAT_F16, real = is_real(i->from), lanes = i->dst.bank != BANK_PREDICATE;
    int integer = i->from == FORMAT_U32 || i->from == FORMAT_S32;
    unsigned channel;
    Code c[2];
    uint8_t lane[2][4];
    if (a->absolute || b->absolute || b->negative) return 0;
    *w = AT(lanes ? 15 : 9,59) | AT(i->when,56) | AT(r[0],42) | AT(r[1],40) | AT(r[2],39) | AT(a->negative,50);
    if (i->detail == TEST_AND) *w |= AT(3,18);
    else if (real) *w |= AT(i->detail == TEST_COMPARE ? 14 : i->detail == TEST_ADD ? 2 : i->detail == TEST_MIN ? 9 : i->detail == TEST_MAX ? 10 : 13,14) | AT(!half,47);
    else if (integer) *w |= AT(1,18) | AT(14,14);
    else if (i->from == FORMAT_U8) *w |= AT(2,18) | AT(8,14);
    else return 0;
    if (lanes) {
        *w |= BIT(20);
        if (!destination(e,&i->dst,7,real,21,w)) return 0;
    } else *w |= BIT(51) | AT(1,32) | AT(i->dst.index,34);
    unsigned mask = lanes && real ? 15 : 1;
    for (unsigned k = 0; k < 2; ++k) {
        const Source *s = i->src+k;
        memcpy(lane[k],s->lane,4);
        if (s->bank == BANK_CONSTANT) {
            /* Equal values are read from lane X, others from two neighbouring registers. */
            if (mask == 15 && s->lane[1] == LANE_NONE && s->lane[2] == LANE_NONE && s->lane[3] == LANE_NONE) {
                if (!chosen_constant(s,1,half,"xyzw",c+k)) return 0;
                memcpy(lane[k],(const uint8_t[]){LANE_X,LANE_Y,LANE_Z,LANE_W},4);
            } else if (is_filled(s,mask,s->value[0])) {
                if (!chosen_constant(s,1,half,"xxxx",c+k)) return 0;
                memset(lane[k],LANE_X,4);
            } else if (!constant_code(s->value,mask,half,NULL,0,0,c+k,lane[k])) return 0;
        } else if (s->bank == BANK_IMMEDIATE) {
            c[k] = (Code){1,2,s->value[0]};
            memset(lane[k],LANE_X,4);
        } else if (!register_code(e,s,7,real,c+k)) return 0;
    }
    if (lanes && real) {
        if (selector("xyzw",1,4,lane[0])) return 0;
        channel = i->dst.mask == 1 ? 0 : 2;
        if (selector("xyzw",1,4,lane[1])) {
            if (selector("xxxx",1,4,lane[1])) return 0;
            *w |= BIT(46);
        }
    } else if (lanes) {
        channel = 1;
        *w |= BIT(47);
    } else {
        channel = lane[0][0];
        if (lane[1][0] != channel) {
            if (lane[1][0] != LANE_X) return 0;
            *w |= BIT(46);
        }
    }
    *w |= AT(channel,36) | first_source(c[0],7) | second_source(c[1],0);
    return 1;
}

static int encode_bit(const Encoder *e, const Instruction *i, uint64_t *w) {
    static const uint8_t codes[] = {20,21,22,24,25,26,27}; /* major and bit 35 */
    const Source *b = i->src+1;
    unsigned code = codes[i->op-MOP_AND];
    Code c[2];
    *w = AT(code>>1,59) | AT(i->when,56) | AT(code & 1,35) | AT(i->to == FORMAT_U16,34);
    if (!destination(e,&i->dst,7,0,21,w)) return 0;
    if (i->src[0].bank == BANK_CONSTANT) { /* the register that has it in its first lane */
        uint32_t bits;
        unsigned slot = 0;
        while (constant_lane(slot,0,0,&bits) && bits != i->src[0].value[0]) ++slot;
        if (!constant_lane(slot,0,0,&bits)) return 0;
        c[0] = (Code){1,1,slot};
    } else if (!register_code(e,i->src,7,0,c)) return 0;
    if (b->bank == BANK_IMMEDIATE) {
        /* 16 bits, rotated and perhaps inverted. */
        for (unsigned n = 0;; ++n) {
            if (n == 64) return 0;
            uint32_t v = n>>5 ? ~b->value[0] : b->value[0];
            unsigned turn = n & 31;
            if (turn) v = v>>turn | v<<(32-turn);
            if (v>>16) continue;
            c[1] = (Code){1,2,v & 127};
            *w |= AT(v>>7 & 127,14) | AT(v>>14,36) | AT(turn,38) | AT(n>>5,43);
            break;
        }
    } else {
        if (!register_code(e,b,7,0,c+1)) return 0;
        *w |= AT(b->inverted,43);
    }
    *w |= first_source(c[0],7) | second_source(c[1],0);
    return 1;
}

/* A 32-bit immediate. */
static int encode_immediate(const Encoder *e, const Instruction *i, uint64_t *w) {
    uint32_t v = i->src[0].value[0];
    *w = AT(31,59) | AT(4,56) | BIT(55) | AT(2,52) | AT(v>>26,44) | AT(v>>21 & 31,36) | (v & 0x1fffffu);
    return destination(e,&i->dst,7,0,21,w);
}

static int encode_sample(const Encoder *e, const Instruction *i, uint64_t *w) {
    Code c[3] = {{0,0,0},{0,0,0},{1,2,0}};
    if (i->dst.bank == BANK_OUTPUT) return 0;
    unsigned d = i->dst.index+(i->dst.bank == BANK_INTERNAL ? 124 : 0);
    for (unsigned k = 0; k < 3; ++k) if (i->src[k].bank && !register_code(e,i->src+k,7,1,c+k)) return 0;
    *w = AT(28,59) | AT(i->when,56) | AT(i->to == FORMAT_F16 ? 2 : i->to == FORMAT_F32 ? 3 : 0,46) | AT(i->dimension,42) |
         AT(i->detail,40) | AT(i->dst.bank == BANK_PA || i->dst.bank == BANK_SA,39) | AT(i->halved,35) | AT(i->shadow ? 3 : 0,37) |
         AT(c[0].bank & 1,50) | AT(c[0].bank>>1,34) | AT(c[0].number,14) | AT(d,21) | first_source(c[1],7) | second_source(c[2],0);
    return 1;
}

static int encode_memory(const Encoder *e, const Instruction *i, uint64_t *w) {
    /* The address uses the codes of the primary program in both streams. */
    Encoder primary = *e;
    primary.secondary = 0;
    Code base, offset, data = {1,2,0};
    int store = i->op == MOP_STORE;
    if (!register_code(&primary,i->src,7,0,&base) || !register_code(e,i->src+1,7,0,&offset)) return 0;
    if (store && !register_code(&primary,i->src+2,7,0,&data)) return 0;
    *w = AT(store ? 30 : 29,59) | AT(i->when,56) | AT(i->detail,42) | (i->count ? AT(i->count-1,44) : BIT(53)) |
         AT(e->secondary ? 0 : base.bank & 1,50) | AT(base.bank>>1,34) | AT(base.number,14) | first_source(offset,7) | second_source(data,0);
    if (!store) *w |= AT(i->dst.bank == BANK_PA || i->dst.bank == BANK_SA,39) |
                      AT(i->dst.index+(i->dst.bank == BANK_INTERNAL ? 124 : 0),21);
    return 1;
}

static int encode_address(const Encoder *e, const Instruction *i, uint64_t *w) {
    Code index, base;
    uint32_t bytes = i->src[1].value[0];
    if (i->when || e->secondary || bytes > 63 || i->dst.index > 127 || (i->dst.bank != BANK_TEMP && i->dst.bank != BANK_OUTPUT && i->dst.bank != BANK_PA) ||
        !register_code(e,i->src,7,0,&index) || !register_code(e,i->src+2,7,0,&base)) return 0;
    *w = AT(21,59) | AT(i->src[0].lane[0] & 1,56) | BIT(55) | BIT(49) | BIT(43) | BIT(39) | AT(index.bank>>1,34) | AT(index.bank & 1,50) | AT(index.number,14) |
         AT(i->dst.bank == BANK_TEMP ? 0 : i->dst.bank == BANK_OUTPUT ? 1 : 2,32) | AT(i->dst.index,21) | BIT(31) | AT(bytes,7) | second_source(base,0);
    return 1;
}

/* Dual issue -------------------------------------------------------------- */

enum { DUAL_MAD, DUAL_DOT, DUAL_SQUARE, DUAL_MUL, DUAL_ADD, DUAL_MOV, DUAL_RSQ, DUAL_RCP, DUAL_FMAD, DUAL_FADD, DUAL_FMUL, DUAL_FRACTION, DUAL_EXP, DUAL_LOG };

static const uint8_t dual_sources[] = {3,2,1,2,2,1,1,1,3,2,2,2,1,1};
/* Operand slots of both operations by configuration: U is the unified one, 0..2 are internal. */
static const char *const dual_first[3][4] = {{"U","0","1","2"},{"U1","0U","01",NULL},{"U12","0U2","01U","012"}};
static const char *const dual_second[3][3][4] = {
    {{"0","U","U","U"},{"01","U1","0U","1U"},{"012","U12","0U2","0U1"}},
    {{"0","1","U",NULL},{"02","12","2U",NULL},{NULL,NULL,NULL,NULL}},
    {{"0","1","2","U"},{NULL,NULL,NULL,NULL},{NULL,NULL,NULL,NULL}}
};

/* Both operands of a dot product are the same. */
static int is_square(const Instruction *i) {
    const Source *a = i->src, *b = a+1;
    return a->bank == b->bank && a->index == b->index && a->negative == b->negative && a->absolute == b->absolute && a->indexed == b->indexed &&
        a->bank != BANK_CONSTANT && !memcmp(a->lane,b->lane,i->detail);
}

/* Operation codes for one instruction, the preferred one first. */
static unsigned dual_codes(const Instruction *i, uint8_t *codes) {
    const Source *s = i->src;
    unsigned n = 0, scalar = 1;
    /* A half scalar fills both parts of its register, so the mask does not tell. */
    for (unsigned k = 0; k < 3; ++k) if (s[k].bank && s[k].bank != BANK_CONSTANT)
        scalar = scalar && s[k].lane[1] == LANE_NONE && s[k].lane[2] == LANE_NONE && s[k].lane[3] == LANE_NONE;
    scalar = scalar && s[0].lane[0] != LANE_NONE;
    switch (i->op) {
    case MOP_DOT:
        if (is_square(i)) codes[n++] = DUAL_SQUARE;
        codes[n++] = DUAL_DOT;
        break;
    case MOP_MUL: if (scalar) codes[n++] = DUAL_FMUL; codes[n++] = DUAL_MUL; break;
    case MOP_ADD: if (scalar) codes[n++] = DUAL_FADD; codes[n++] = DUAL_ADD; break;
    case MOP_MAD: if (scalar) codes[n++] = DUAL_FMAD; codes[n++] = DUAL_MAD; break;
    case MOP_MOVE: codes[n++] = DUAL_MOV; break;
    case MOP_FRACTION: if (scalar) codes[n++] = DUAL_FRACTION; break;
    case MOP_RSQ: codes[n++] = DUAL_RSQ; break;
    case MOP_RCP: codes[n++] = DUAL_RCP; break;
    case MOP_EXP: codes[n++] = DUAL_EXP; break;
    case MOP_LOG: codes[n++] = DUAL_LOG; break;
    default: break;
    }
    return n;
}

static const char *dual_selector(int four, int extended, unsigned index) {
    static const char constants[] = "0000hhhh11112222", extra[] = "xzyyzxzyxzzyxy1";
    if (!extended) return index >= 12 ? constants+4*(index-12) : four ? four_lanes+4*index : three_lanes+3*index;
    if (four) return index < 11 ? four_lanes+64+4*index : four_lanes+4*index;
    return index < 6 ? three_lanes+48+3*index : index < 11 ? extra+3*(index-6) : NULL;
}

static int dual_select(int four, int extended, const uint8_t *lane, unsigned count) {
    for (unsigned i = 0; i < 16; ++i) {
        const char *s = dual_selector(four,extended,i);
        unsigned k = 0;
        while (s && k < count && (lane[k] == LANE_NONE || s[k] == lane_names[lane[k]])) ++k;
        if (s && k == count) return (int)i;
    }
    return -1;
}

static int dual_try(const Encoder *e, const Instruction *in, const uint8_t *code, int four, unsigned layout, unsigned unified, uint64_t *w) {
    const char *slots[2] = {dual_first[dual_sources[code[0]]-1][layout],dual_second[dual_sources[code[0]]-1][dual_sources[code[1]]-1][layout]};
    int half = in[0].to == FORMAT_F16 || in[1].to == FORMAT_F16, single = dual_sources[code[0]] == 1;
    unsigned lanes = four ? 4 : 3, when = short_when[in[0].when];
    if (!slots[0] || !slots[1] || when == 255) return 0;
    *w = AT(2,60) | AT(four,59) | AT(when,56) | AT(half,53) | AT(code[0] & 7,44) | AT(code[1]>>3,43) | AT(unified,42) |
         AT(code[1] & 7,18) | AT(layout,16) | AT(four ? 0 : code[0]>>3,54);
    for (unsigned j = 0; j < 2; ++j) {
        const Destination *d = &in[j].dst;
        int vector = code[j] == DUAL_MAD || (code[j] >= DUAL_MUL && code[j] <= DUAL_MOV);
        if (unified == j) {
            if (d->bank != BANK_INTERNAL || (d->mask & 8 && !four)) return 0;
            *w |= AT(d->index,28) | AT(d->mask & 7,7) | AT(d->mask>>3,54);
            continue;
        }
        unsigned bank, number = d->index, mask;
        switch (d->bank) {
        case BANK_TEMP: case BANK_INTERNAL: bank = 0; break;
        case BANK_OUTPUT: bank = 1; break;
        case BANK_PA: bank = 2; break;
        case BANK_SA: if (!e->secondary) return 0; bank = 2; break;
        default: return 0;
        }
        if (d->bank == BANK_INTERNAL) {
            mask = four ? 15 : 7;
            number += 124;
        } else {
            mask = vector ? (half ? 15 : 3) : (half ? 3 : 1);
            if (vector) {
                if (number & 1) return 0;
                number >>= 1;
            }
        }
        if (d->mask != mask || d->indexed) return 0;
        *w |= AT(bank,32) | AT(number,21);
    }
    for (unsigned j = 0; j < 2; ++j) {
        const Instruction *i = in+j;
        int vector = code[j] <= DUAL_MOV;
        for (unsigned n = 0; slots[j][n]; ++n) {
            const Source *s = i->src+n;
            uint8_t lane[4] = {LANE_NONE,LANE_NONE,LANE_NONE,LANE_NONE};
            unsigned count = vector ? lanes : 1;
            char slot = slots[j][n];
            unsigned used = i->op == MOP_DOT ? (1u<<i->detail)-1 : vector ? i->dst.mask : 1;
            for (unsigned k = 0; k < 4; ++k) {
                if (!(used>>k & 1)) continue;
                if (s->bank == BANK_CONSTANT) {
                    static const uint32_t constants[] = {0,0x3f800000u,0x40000000u,0x3f000000u};
                    unsigned c = 0;
                    while (c < 4 && constants[c] != s->value[k]) ++c;
                    if (c == 4) return 0;
                    lane[k] = (uint8_t)(LANE_0+c);
                } else if ((lane[k] = s->lane[k]) == LANE_NONE) return 0;
            }
            if (!vector && !(used & 1)) return 0;
            if (vector && !four && lane[3] != LANE_NONE) {
                /* The three-lane form repeats X in the fourth half lane. */
                if (lane[3] != (slot == '2' ? LANE_W : LANE_X) || i->dst.bank == BANK_INTERNAL) return 0;
                lane[3] = LANE_NONE;
            }
            int pick = dual_select(four,0,lane,count), extended = 0;
            if (slot == 'U') {
                unsigned number = s->index, bank;
                switch (s->bank) {
                case BANK_TEMP: case BANK_INTERNAL: bank = 0; break;
                case BANK_OUTPUT: bank = 1; break;
                case BANK_PA: bank = 2; break;
                case BANK_SA: bank = e->secondary ? 2 : 3; break;
                default: return 0;
                }
                if (s->indexed || (!single && s->absolute)) return 0;
                if (pick < 0) {
                    if (!single) return 0;
                    pick = dual_select(four,1,lane,count);
                    extended = 1;
                    if (pick < 0) return 0;
                }
                if (s->bank == BANK_INTERNAL) number += 124;
                else if (vector) {
                    if (number & 1) return 0;
                    number >>= 1;
                } else if (lane[0] != LANE_X && !half) return 0;
                *w |= AT(s->negative,47) | AT(pick,48) | AT(bank,30) | AT(number,0);
                if (single) *w |= AT(s->absolute | extended<<1,14);
                continue;
            }
            if ((s->bank != BANK_INTERNAL && s->bank != BANK_CONSTANT) || s->absolute || (s->negative && slot != '1')) return 0;
            unsigned number = s->bank == BANK_INTERNAL ? s->index : 0;
            if (slot == '2') {
                static const uint8_t plain[] = {LANE_X,LANE_Y,LANE_Z,LANE_W};
                if ((single && number != 2) || s->bank == BANK_CONSTANT) return 0;
                for (unsigned k = 0; k < count; ++k) if (lane[k] != LANE_NONE && lane[k] != plain[k]) return 0;
                if (!single) *w |= AT(number,14);
            } else if (slot == '0') {
                if (pick < 0 || (pick == 11 && !four)) return 0;
                *w |= AT(pick,38) | AT(number,10);
            } else {
                if (pick < 0) {
                    pick = dual_select(four,1,lane,count);
                    extended = 1;
                }
                if (pick < 0) return 0;
                *w |= AT(s->negative,58) | AT(pick,34) | AT(extended,52) | AT(number,12);
            }
        }
    }
    return 1;
}

static int encode_dual(const Encoder *e, const Instruction *in, uint64_t *w) {
    uint8_t codes[2][2];
    unsigned counts[2] = {dual_codes(in,codes[0]),dual_codes(in+1,codes[1])};
    /* Of two internal results, a sum behind a move to a lower register has the slot that only holds such registers, otherwise the first one. */
    unsigned turned = in[0].op == MOP_MOVE && in[1].op == MOP_ADD && in[0].dst.bank == BANK_INTERNAL && in[1].dst.bank == BANK_INTERNAL && in[0].dst.index < in[1].dst.index;
    for (unsigned n = 0; n < 32; ++n) {
        /* Three lanes first, squares of unusual lanes last. */
        int four = n>>4 & 1, odd = n>>3 & 1, short_dot = 0;
        for (unsigned j = 0; j < 2; ++j) short_dot = short_dot || (in[j].op == MOP_DOT && in[j].detail != (four ? 4 : 3));
        if (short_dot) continue; /* it multiplies as many lanes as the word has */
        for (unsigned a = 0; a < counts[0]; ++a) for (unsigned b = 0; b < counts[1]; ++b) {
            uint8_t code[2] = {codes[0][a],codes[1][b]};
            int strange = 0;
            for (unsigned j = 0; j < 2; ++j) {
                static const uint8_t plain[] = {LANE_X,LANE_Y,LANE_Z,LANE_W};
                if (code[j] == DUAL_SQUARE && (in[j].detail < 3 || memcmp(in[j].src[0].lane,plain,in[j].detail))) strange = 1;
            }
            if (strange != odd || code[1] == DUAL_MAD || (four && code[0] > 7)) continue;
            if (dual_sources[code[0]]+dual_sources[code[1]] > 4 && !(dual_sources[code[0]] == 1 && dual_sources[code[1]] == 3)) continue;
            if (dual_try(e,in,code,four,n>>1 & 3,(n & 1)^turned,w)) return 1;
        }
    }
    return 0;
}

/* Words ------------------------------------------------------------------- */

/* Finds the form of an instruction. Returns 0 when there is none. */
static int find_form(const Encoder *e, const Instruction *i, uint8_t *layout, uint64_t *out) {
    uint64_t w = 0;
    int good = 0;
    *layout = WORD_OTHER;
    for (const Instruction *x = i; x <= i+(i->dual != 0); ++x) for (unsigned s = 0; s < 3; ++s) /* a wrong lane would change other fields */
        for (unsigned k = 0; k < 4 && x->src[s].bank; ++k) if (x->src[s].lane[k] > LANE_NONE) return 0;
    if (i->dual) { *layout = WORD_DUAL; good = encode_dual(e,i,&w); }
    else switch (i->op) {
    case MOP_NOP: w = NOP; good = 1; break;
    case MOP_BRANCH: w = UINT64_C(0xf800004000000000) | AT(i->when,56); good = 1; break;
    case MOP_KILL: w = UINT64_C(0xf9300006f0000000) | AT(i->when == WHEN_NOT_P0 ? 1 : i->when == WHEN_NOT_P1 ? 2 : i->when ? 3 : 0,41) | i->src->index<<7 | i->src->index; good = i->src->index < 128; break;
    case MOP_DEPTH: w = UINT64_C(0xfb300000f0000000) | AT(i->src[0].index/2,14); good = 1; break;
    case MOP_MOVE:
        if (i->src[0].bank == BANK_IMMEDIATE && (i->to == FORMAT_U32 || i->to == FORMAT_S32)) { good = encode_immediate(e,i,&w); break; }
        *layout = WORD_MOVE;
        good = encode_move(e,i,&w);
        if (good) break;
        /* fall through */
    case MOP_PACK: *layout = WORD_PACK; good = encode_pack(e,i,&w); break;
    case MOP_CHOOSE: *layout = WORD_MOVE; good = encode_choose(e,i,&w); break;
    case MOP_MAD:
        *layout = WORD_MAD;
        good = encode_mad(e,i,&w);
        if (!good) { *layout = WORD_VMAD; good = encode_vmad(e,i,&w); }
        break;
    case MOP_DOT:
        *layout = WORD_DOT;
        good = encode_dot(e,i,&w);
        if (!good) { *layout = WORD_VMUL; good = encode_vmul(e,i,&w); }
        break;
    case MOP_RCP: case MOP_RSQ: case MOP_LOG: case MOP_EXP: *layout = WORD_SCALAR; good = encode_scalar(e,i,&w); break;
    case MOP_TEST: *layout = WORD_TEST; good = encode_test(e,i,&w); break;
    case MOP_SAMPLE: *layout = WORD_SAMPLE; good = encode_sample(e,i,&w); break;
    case MOP_LOAD: case MOP_STORE: *layout = WORD_MEMORY; good = encode_memory(e,i,&w); break;
    case MOP_ADDRESS: *layout = WORD_ADDRESS; good = encode_address(e,i,&w); break;
    default:
        if (i->op >= MOP_AND && i->op <= MOP_ASR) { *layout = WORD_BIT; good = encode_bit(e,i,&w); }
        else { *layout = WORD_VMUL; good = encode_vmul(e,i,&w); }
    }
    *out = w;
    return good;
}

static uint64_t encode(const Encoder *e, const Instruction *i, uint8_t *layout) {
    uint64_t w;
    if (!find_form(e,i,layout,&w)) cg_fail(e->cg,NULL,"internal error: an instruction has no encoding");
    return w;
}

int cg_encodes(Cg *cg, const Instruction *in, int secondary) {
    Encoder e = {cg,in,1u+in->dual,secondary,{0}};
    uint8_t layout;
    uint64_t w;
    return find_form(&e,in,&layout,&w);
}

/* Registers as sets of cells: two halves of every unified word, single lanes of internal registers. */
enum { CELL_PA = 0, CELL_SA = 256, CELL_TEMP = 512, CELL_OUTPUT = 768, CELL_INTERNAL = 896, CELL_PREDICATE = 908, CELL_WORDS = 15 };
typedef struct { uint64_t bits[CELL_WORDS]; } Cells;

static void add_cell(Cells *c, unsigned cell) { if (cell < 64*CELL_WORDS) c->bits[cell>>6] |= BIT(cell & 63); }
static int meet(const Cells *a, const Cells *b) {
    uint64_t any = 0;
    for (unsigned i = 0; i < CELL_WORDS; ++i) any |= a->bits[i] & b->bits[i];
    return any != 0;
}
static void unite(Cells *a, const Cells *b) { for (unsigned i = 0; i < CELL_WORDS; ++i) a->bits[i] |= b->bits[i]; }
static void remove_cells(Cells *a, const Cells *b) { for (unsigned i = 0; i < CELL_WORDS; ++i) a->bits[i] &= ~b->bits[i]; }
static int is_empty(const Cells *a) {
    uint64_t any = 0;
    for (unsigned i = 0; i < CELL_WORDS; ++i) any |= a->bits[i];
    return !any;
}
static uint64_t internal_cells(const Cells *c) { return c->bits[CELL_INTERNAL>>6] & AT(0xfff,CELL_INTERNAL & 63); }

static void add_lane(Cells *c, unsigned bank, unsigned index, unsigned lane, int half) {
    unsigned base;
    switch (bank) {
    case BANK_PA: base = CELL_PA; break;
    case BANK_SA: base = CELL_SA; break;
    case BANK_TEMP: base = CELL_TEMP; break;
    case BANK_OUTPUT: base = CELL_OUTPUT; break;
    case BANK_INTERNAL: add_cell(c,CELL_INTERNAL+4*index+lane); return;
    default: return;
    }
    if (half) { add_cell(c,base+2*index+lane); return; }
    add_cell(c,base+2*(index+lane));
    add_cell(c,base+2*(index+lane)+1);
}

static int is_short(unsigned format) { return format == FORMAT_F16 || format == FORMAT_U16 || format == FORMAT_S16; }

static void add_reads(const Instruction *i, Cells *c) {
    if (i->when) add_cell(c,CELL_PREDICATE+(i->when >= WHEN_NOT_P0 ? i->when-WHEN_NOT_P0 : i->when-WHEN_P0));
    unsigned mask = i->dst.mask;
    int half = is_short(i->from);
    if (i->op == MOP_DOT) mask = (1u<<i->detail)-1;
    else if ((i->op >= MOP_RCP && i->op <= MOP_EXP) || (i->op >= MOP_AND && i->op <= MOP_ASR) || (i->op == MOP_TEST && i->dst.bank == BANK_PREDICATE)) mask = 1;
    for (unsigned n = 0; n < 3; ++n) {
        const Source *s = i->src+n;
        if (!s->bank) continue;
        if (i->op == MOP_SAMPLE || i->op == MOP_LOAD || i->op == MOP_STORE || i->op == MOP_DEPTH) {
            int sample = i->op == MOP_SAMPLE;
            unsigned lanes = sample && n == 0 ? i->dimension+1u : 1;
            /* A half coordinate counts as whole registers too. */
            for (unsigned k = 0; k < lanes; ++k) add_lane(c,s->bank,s->index,sample ? s->lane[k] : 0,0);
            continue;
        }
        for (unsigned k = 0; k < 4; ++k) {
            unsigned lane = s->lane[k];
            if (!(mask>>k & 1)) continue;
            if (i->op == MOP_PACK && i->src[1].bank) {
                /* The selectors of both sources stand in the first one. */
                if ((unsigned)i->src[0].lane[k]>>1 != n) continue;
                lane = i->src[0].lane[k] & 1;
            }
            if (lane <= LANE_W) add_lane(c,s->bank,s->index,lane,half);
        }
    }
}

static void add_writes(const Instruction *i, Cells *c) {
    if (i->op == MOP_STORE || i->dst.bank == BANK_NONE) return;
    if (i->dst.bank == BANK_PREDICATE) { add_cell(c,CELL_PREDICATE+i->dst.index); return; }
    unsigned mask = i->op == MOP_SAMPLE ? (1u<<i->width)-1 : i->dst.mask;
    if (i->op == MOP_LOAD) {
        for (unsigned k = 0; k < (i->count ? i->count : 1u); ++k) add_lane(c,i->dst.bank,i->dst.index+k,0,0);
        return;
    }
    for (unsigned k = 0; k < 4; ++k) if (mask>>k & 1) add_lane(c,i->dst.bank,i->dst.index,k,is_short(i->to));
}

static int word_op(const Encoder *e, const Word *w) { return w->first < 0 ? -1 : e->in[w->first].op; }
/* Instructions of one issue of a word. */
static unsigned issue_size(const Encoder *e, const Word *w) { return e->in[w->first].dual ? 2 : 1; }

static void issue_access(const Encoder *e, const Word *w, unsigned issue, Cells *reads, Cells *writes) {
    memset(reads,0,sizeof *reads);
    memset(writes,0,sizeof *writes);
    if (w->first < 0) return;
    unsigned n = issue_size(e,w);
    for (unsigned k = 0; k < n; ++k) {
        const Instruction *i = e->in+(issue ? w->rest[issue-1] : w->first)+k;
        add_reads(i,reads);
        add_writes(i,writes);
    }
}

/* Repeats ----------------------------------------------------------------- */

/* How one register number moves between the iterations of repeated words. */
typedef struct { uint8_t offsets, count; int16_t step; uint8_t at[4]; } Increment;
typedef struct { Increment slot[4]; } Increments;

static const Increments default_increments = {{{0,0,1,{0}},{0,0,1,{0}},{0,0,1,{0}},{0,0,1,{0}}}};

static int repeats(const Word *w) {
    if (w->layout == WORD_PACK) return !((GET(w->bits,41,3) == 3 || GET(w->bits,41,3) == 4) && GET(w->bits,38,3) == 5);
    return w->layout == WORD_MOVE || w->layout == WORD_SCALAR || w->layout == WORD_BIT;
}

/* Splits a word into the register numbers that increments change, -1 where there is none, and the rest. */
static uint64_t template_of(const Word *w, int *numbers) {
    uint64_t t = w->bits;
    int one = !(GET(t,49,1) && GET(t,30,2) == 2), two = !(GET(t,48,1) && GET(t,28,2) == 2); /* not immediate */
    numbers[0] = numbers[1] = numbers[2] = numbers[3] = -1;
#define TAKE(slot,at,width) (numbers[slot] = (int)GET(w->bits,at,width), t &= ~AT(BIT(width)-1,at))
    switch (w->layout) {
    case WORD_MOVE:
        TAKE(0,18,6);
        if (GET(t,46,2)) {
            TAKE(1,12,6);
            if (two) TAKE(3,0,6);
        }
        if (one) TAKE(2,6,6);
        break;
    case WORD_PACK:
        TAKE(0,21,7);
        if (GET(t,41,3) == FORMAT_F16 || GET(t,41,3) == FORMAT_F32) {
            if (one) TAKE(2,8,6);
            if (two) TAKE(3,1,6);
        } else {
            TAKE(2,8,6);
            numbers[2] = numbers[2]*2+(int)GET(w->bits,7,1);
            t &= ~BIT(7);
        }
        break;
    case WORD_SCALAR: TAKE(0,21,7); TAKE(2,7,7); break;
    case WORD_BIT:
        TAKE(0,21,7);
        if (one) TAKE(2,7,7);
        if (two) TAKE(3,0,7);
        break;
    default: t &= ~(AT(15,39) | AT(63,0) | AT(3,28) | AT(63,22)); break; /* VDP and VMAD34 */
    }
#undef TAKE
    return t;
}

static int find_increment(const int *v, unsigned n, int stride_first, Increment *out) {
    int low = v[0], high = v[0], even = 1;
    for (unsigned k = 1; k < n; ++k) {
        if (v[k] < low) low = v[k];
        if (v[k] > high) high = v[k];
        if (v[k]-v[k-1] != v[1]-v[0]) even = 0;
    }
    int step = v[1]-v[0], strides = even && step >= -128 && step <= 127, close = high-low <= 3;
    memset(out,0,sizeof *out);
    if (strides && (stride_first || !close || step < 0)) { out->step = (int16_t)step; return 1; }
    if (!close) return 0;
    out->offsets = 1;
    out->count = (uint8_t)n;
    for (unsigned k = 0; k < n; ++k) out->at[k] = (uint8_t)(v[k]-low);
    return 1;
}

static int same_increment(const Increment *state, const Increment *need, unsigned n) {
    if (state->offsets != need->offsets) return 0;
    if (!need->offsets) return state->step == need->step;
    for (unsigned k = 0; k < 4; ++k) if ((k < state->count ? state->at[k] : 0) != (k < n ? need->at[k] : 0)) return 0; /* the words are equal */
    return 1;
}

/* The increments that make n words one repeated word. Bits of used tell which slots matter. */
static int requirement(const Word *w, unsigned n, Increments *need, unsigned *used) {
    int numbers[4][4];
    uint64_t first = template_of(w,numbers[0]);
    *used = 0;
    for (unsigned k = 1; k < n; ++k)
        if (w[k].layout != w->layout || w[k].apart != w->apart || template_of(w+k,numbers[k]) != first) return 0;
    for (unsigned s = 0; s < 4; ++s) {
        int v[4];
        if (numbers[0][s] < 0) continue;
        for (unsigned k = 0; k < n; ++k) v[k] = numbers[k][s];
        if (!find_increment(v,n,1,&need->slot[s])) return 0;
        *used |= 1u<<s;
    }
    return 1;
}

/* Rows of a product are taken in order, other lanes are separate dot products. */
static int in_order(const Encoder *e, const Word *w, uint32_t count) {
    const Instruction *a = e->in+w->first;
    for (uint32_t k = 1; k < 9 && k < count; ++k) {
        if (w[k].layout != WORD_DOT) continue;
        const Instruction *b = e->in+w[k].first;
        unsigned lane = 0;
        if (memcmp(b->src+1,a->src+1,sizeof *b->src) || b->dst.bank != a->dst.bank || b->src[0].bank != a->src[0].bank ||
            memcmp(b->src[0].lane,a->src[0].lane,4) || b->dst.mask & (b->dst.mask-1)) continue;
        while (!(b->dst.mask>>lane & 1)) ++lane;
        if (a->dst.bank == BANK_INTERNAL) { if (b->dst.index != a->dst.index) continue; }
        else if (b->dst.index < a->dst.index) continue;
        else lane += b->dst.index-a->dst.index;
        if (lane < 1 || lane > 3) continue;
        unsigned from = a->src[0].index, to = b->src[0].index;
        if (to != from+4*lane && to > from && to <= from+12 && (to-from)%4 == 0) return 0;
    }
    return 1;
}

/* Dot products with the rows of a matrix (mode 0) or with successive internal registers (mode 1). */
static unsigned matrix_rows(const Encoder *e, const Word *w, uint32_t count, unsigned *mode) {
    int unused[4];
    uint64_t first = template_of(w,unused);
    unsigned n = 1;
    *mode = 3;
    if (w->layout == WORD_DOT && GET(w->bits,39,4) != 1) return 1;
    for (; n < 4 && n < count; ++n) {
        const Word *b = w+n, *p = b-1;
        int row = (int)GET(b->bits,0,6)-(int)GET(p->bits,0,6), internal = (int)GET(b->bits,28,2)-(int)GET(p->bits,28,2);
        unsigned m;
        if (b->layout != w->layout || b->label || template_of(b,unused) != first || GET(b->bits,22,6) != GET(w->bits,22,6)) break;
        if (w->layout == WORD_DOT) {
            if (GET(b->bits,39,4) != GET(p->bits,39,4)<<1) break;
            m = row == 2 && !internal ? 0 : !row && internal == 1 ? 1 : 3;
            if (!m && !(((e->in[w->first].matrix && e->in[b->first].matrix) || e->cg->fragment) && in_order(e,w,count))) break;
        } else {
            Cells reads = {{0}}, writes = {{0}};
            add_reads(e->in+b->first,&reads);
            add_writes(e->in+w->first,&writes);
            if (n == 2 || GET(b->bits,39,4) != GET(w->bits,39,4) || meet(&reads,&writes)) break;
            m = row == 2 && !internal ? 0 : 3;
        }
        if (m == 3 || (n > 1 && m != *mode)) break;
        *mode = m;
    }
    return n;
}

/* Other dot products into successive lanes step through their first source. */
static unsigned stepped_rows(const Word *w, uint32_t count, Increments *need, unsigned *used) {
    int unused[4], v[4];
    uint64_t first = template_of(w,unused);
    unsigned n = 1;
    if (w->layout != WORD_DOT || GET(w->bits,39,4) != 1) return 1;
    v[0] = (int)GET(w->bits,0,6);
    for (; n < 4 && n < count; ++n) {
        const Word *b = w+n;
        Increment step;
        if (b->layout != w->layout || b->label || template_of(b,unused) != first || GET(b->bits,22,6) != GET(w->bits,22,6) ||
            GET(b->bits,28,2) != GET(w->bits,28,2) || GET(b->bits,39,4) != GET(b[-1].bits,39,4)<<1) break;
        v[n] = (int)GET(b->bits,0,6);
        if (!find_increment(v,n+1,0,&step)) break;
        need->slot[2] = need->slot[3] = step;
        *used = 12;
    }
    return n;
}

/* Marks internal results that a VDUAL reads through its internal slots. */
static void mark_dual(const Encoder *e, WordList *words) {
    uint64_t need = 0;
    for (uint32_t i = words->count; i-- > 0;) {
        Word *w = words->items+i;
        Cells reads, writes;
        issue_access(e,w,0,&reads,&writes);
        uint64_t result = internal_cells(&writes);
        w->apart = (result & need) && w->layout != WORD_DOT && w->layout != WORD_MAD;
        need &= ~result;
        if (w->layout != WORD_DUAL) continue;
        unsigned number = GET(w->bits,0,7);
        for (unsigned j = 0; j < 2; ++j) {
            /* The unified slot can name an internal register too, but does not count. */
            Instruction copy = e->in[w->first+(int32_t)j];
            for (unsigned n = 0; n < 3; ++n) if (copy.src[n].bank == BANK_INTERNAL && number == 124u+copy.src[n].index && !GET(w->bits,30,2)) copy.src[n].bank = BANK_NONE;
            Cells inner = {{0}};
            add_reads(&copy,&inner);
            need |= internal_cells(&inner);
        }
    }
}

static uint64_t increment_word(const Increments *state) {
    uint64_t w = UINT64_C(0xfa10000000000000);
    for (unsigned i = 0; i < 4; ++i) {
        const Increment *s = state->slot+i;
        unsigned v = (unsigned)s->step & 255;
        if (s->offsets) {
            v = 0;
            for (unsigned k = 0; k < s->count; ++k) v |= (unsigned)s->at[k]<<2*k;
            w |= BIT(35-i);
        }
        w |= AT(v,24-8*i);
    }
    return w;
}

/* Iteration 0 does not start at the register in the word. */
static int shifts_first(const Increments *state) {
    for (unsigned i = 0; i < 4; ++i) if (state->slot[i].offsets && state->slot[i].at[0]) return 1;
    return 0;
}

static int is_default(const Increments *state) {
    for (unsigned i = 0; i < 4; ++i) if (state->slot[i].offsets || state->slot[i].step != 1) return 0;
    return 1;
}

static void insert_word(Encoder *e, WordList *list, uint32_t at, uint64_t bits) {
    PUSH(e->cg,*list);
    memmove(list->items+at+1,list->items+at,(list->count-1-at)*sizeof *list->items);
    memset(list->items+at,0,sizeof *list->items);
    list->items[at].bits = bits;
    list->items[at].first = -1;
    list->items[at].issues = 1;
}

/* The access of a and b to registers fixes their order. */
static int words_conflict(const Encoder *e, const Word *a, const Word *b) {
    Cells reads, writes, r, w;
    issue_access(e,b,0,&reads,&writes);
    for (unsigned k = 0; k < a->issues; ++k) {
        issue_access(e,a,k,&r,&w);
        if (meet(&w,&reads) || meet(&r,&writes) || meet(&w,&writes)) return 1;
    }
    return 0;
}
/* The number of words from w on that one repeated word can replace. */
static unsigned run_length(const Encoder *e, const Word *w, uint32_t count, Increments *need, unsigned *used, unsigned *mode) {
    unsigned n = 1;
    *mode = 3;
    *used = 0;
    if (w->layout == WORD_DOT || w->layout == WORD_MAD) {
        n = matrix_rows(e,w,count,mode);
        if (n == 1) { *mode = 3; n = stepped_rows(w,count,need,used); }
    } else if (repeats(w)) {
        Increments wider = default_increments;
        unsigned slots;
        while (n < 4 && n < count && !w[n].label && requirement(w,n+1,&wider,&slots)) { ++n; *need = wider; *used = slots; }
    }
    return n;
}
/* Parts of a vector do not pass earlier parts. */
static int keeps_order(const Encoder *e, const Word *a, const Word *b) {
    if (a->first < 0 || b->first < 0) return 0;
    const Instruction *x = e->in+a->first, *y = e->in+b->first;
    return x->vector && x->vector == y->vector && x->row < y->row;
}
/* Moves later words up that repeat the first one when nothing between depends on them. */
static unsigned gather(const Encoder *e, Word *w, uint32_t count, int saved) {
    unsigned moved = 0, used, mode;
    Increments need = default_increments;
    unsigned n = run_length(e,w,count,&need,&used,&mode);
    if (w->layout != WORD_MOVE && w->layout != WORD_DOT && w->layout != WORD_MAD && !(w->layout == WORD_BIT && !e->cg->fragment) && !(w->layout == WORD_PACK && (e->cg->fragment ? n > 1 : n == 1 && saved > 0 && w->first >= 0 && e->in[w->first].dst.bank == BANK_INTERNAL))) return 0;
    for (uint32_t u = n+1; u < count && n < 4; ++u) {
        int blocked = w[u].layout != w->layout || w[u].issues != 1;
        for (uint32_t k = n; k < u && !blocked && !e->cg->fragment && w->layout == WORD_MOVE && w[u].first >= 0 && e->in[w[u].first].trails; ++k) blocked = w[k].layout == WORD_DOT;
        for (uint32_t v = n; v < u && !blocked; ++v) blocked = w[v].first >= 0 && e->in[w[v].first].when; /* no word passes one with a predicate */
        for (uint32_t v = n; v < u && !blocked; ++v) blocked = words_conflict(e,w+v,w+u) || keeps_order(e,w+v,w+u);
        if (blocked) continue;
        Word x = w[u];
        memmove(w+n+1,w+n,(u-n)*sizeof x);
        w[n] = x;
        unsigned longer = run_length(e,w,count,&need,&used,&mode);
        /* Copies stay where they are when that needs other increments. */
        if (longer > n && ((w->layout != WORD_MOVE && !(w->layout == WORD_PACK && w->first >= 0 && e->in[w->first].dst.bank != BANK_INTERNAL)) || is_default(&need) || (!e->cg->fragment && w->layout == WORD_PACK && saved > 0))) { moved += 1; n = longer; continue; }
        memmove(w+n,w+n+1,(u-n)*sizeof x);
        w[u] = x;
    }
    return moved;
}

/* Merges the words of one basic block. The increments are the default ones at
 * both of its ends when more code follows. saved counts the words won in the block. */
static void merge_block(Encoder *e, Word *w, uint32_t count, WordList *out, int *saved, int more) {
    Increments state = default_increments;
    uint32_t last = NO_BLOCK; /* behind the last word that depends on the increments */
    int dirty = 0;            /* plain words behind it need a first offset of zero */
    for (uint32_t i = 0; i < count;) {
        Increments need = default_increments;
        unsigned used = 0, mode = 3, n;
        Word *before = cg_alloc(e->cg,(count-i)*sizeof *before);
        memcpy(before,w+i,(count-i)*sizeof *before);
        int gathered = gather(e,w+i,count-i,*saved) > 0;
retry:
        need = default_increments;
        n = run_length(e,w+i,count-i,&need,&used,&mode);
        if (n > 1 && mode != 3) {
            Word *r = PUSH(e->cg,*out);
            *r = w[i];
            r->issues = (uint8_t)n;
            for (unsigned k = 1; k < n; ++k) r->rest[k-1] = w[i+k].first;
            r->bits = (r->bits & ~AT(3,47)) | AT(mode,47) | AT(n-1,44);
            if (r->layout == WORD_MAD) r->bits -= AT(2,22);
            *saved += (int)n-1;
            i += n;
            if (!dirty) last = out->count;
            continue;
        }
        if (n > 1) {
            int ready = !(dirty && shifts_first(&state));
            for (unsigned s = 0; s < 4; ++s) if (used>>s & 1 && !same_increment(state.slot+s,need.slot+s,n)) ready = 0;
            if (ready || n > 2 || *saved > 0) {
                if (!ready) {
                    for (unsigned s = 0; s < 4; ++s) if (!(used>>s & 1)) {
                        need.slot[s] = default_increments.slot[s];
                        /* A real immediate stays. */
                        if (s == 3 && w[i].layout == WORD_BIT && GET(w[i].bits,48,1) && GET(w[i].bits,28,2) == 2 &&
                            (GET(w[i].bits,0,7) || GET(w[i].bits,14,7) || GET(w[i].bits,36,2) || GET(w[i].bits,43,1))) need.slot[s].step = 0;
                    }
                    if (dirty && shifts_first(&need)) {
                        insert_word(e,out,last,increment_word(&default_increments));
                        --*saved;
                    }
                    insert_word(e,out,last == NO_BLOCK || shifts_first(&need) ? out->count : last,increment_word(&need));
                    state = need;
                    --*saved;
                }
                Word *r = PUSH(e->cg,*out);
                int numbers[4];
                *r = w[i];
                r->issues = (uint8_t)n;
                for (unsigned k = 1; k < n; ++k) r->rest[k-1] = w[i+k].first;
                template_of(r,numbers);
                r->bits |= AT(n-1,44);
                /* The word names the register of offset zero. */
                if (r->layout == WORD_DOT) r->bits -= state.slot[2].offsets ? state.slot[2].at[0] : 0;
                else for (unsigned s = 0; s < 4; ++s) if (numbers[s] >= 0 && state.slot[s].offsets) {
                    static const uint8_t places[4][4] = {{18,12,6,0},{21,0,7,1},{21,0,7,0},{21,0,7,0}};
                    unsigned row = r->layout == WORD_MOVE ? 0 : r->layout == WORD_PACK ? 1 : r->layout == WORD_SCALAR ? 2 : 3, at = places[row][s];
                    if (r->layout == WORD_PACK && s == 2 && is_real(GET(r->bits,41,3))) at = 8;
                    r->bits -= AT(state.slot[s].at[0],at);
                }
                *saved += (int)n-1;
                i += n;
                last = out->count;
                dirty = 0;
                continue;
            }
        }
        if (gathered) {
            memcpy(w+i,before,(count-i)*sizeof *before);
            gathered = 0;
            goto retry;
        }
        *PUSH(e->cg,*out) = w[i];
        if (shifts_first(&state) && (w[i].layout != WORD_OTHER || w[i].bits == EMIT)) dirty = 1;
        ++i;
    }
    if (dirty || (more && !is_default(&state))) {
        insert_word(e,out,last,increment_word(&default_increments));
        --*saved;
    }
}

static void merge(Encoder *e) {
    WordList in = e->words, out = {0};
    uint32_t start = 0;
    for (uint32_t i = 0; i <= in.count; ++i) {
        int leaves = i < in.count && word_op(e,in.items+i) == MOP_BRANCH;
        if (i < in.count && !in.items[i].label && !leaves) continue;
        if (i > start) {
            WordList block = {in.items+start,i-start};
            uint32_t first = out.count;
            uint8_t label = block.items->label;
            int saved = 0;
            mark_dual(e,&block);
            merge_block(e,block.items,block.count,&out,&saved,i < in.count);
            for (uint32_t k = first; k < out.count; ++k) out.items[k].label = 0;
            out.items[first].label = label; /* also when the increments are set in front of it */
        }
        start = i;
        if (leaves) { *PUSH(e->cg,out) = in.items[i]; start = i+1; }
    }
    e->words = out;
}

/* The first instruction may not write an internal register. One that can move goes before it, but not the second one alone. */
static void start_program(Encoder *e, uint32_t begin) {
    WordList *ws = &e->words;
    Cells reads, writes;
    if (ws->count <= begin || ws->items[begin].first < 0) return;
    issue_access(e,ws->items+begin,0,&reads,&writes);
    if (!internal_cells(&writes)) return;
    for (uint32_t i = begin, at = 0; i < ws->count; ++i) {
        const Word *w = ws->items+i;
        int op = word_op(e,w), blocked = 0;
        if (w->bits == EMIT || op == MOP_BRANCH || op == MOP_KILL || op == MOP_DEPTH || (i > begin && op == MOP_SAMPLE) || (i > begin && w->label)) break;
        if (w->first < 0) break; /* nothing moves across new increments */
        if (at > 1 && w->issues > 1) break;
        if (at++ > 1 && w->issues == 1 && issue_size(e,w) == 1) {
            issue_access(e,w,0,&reads,&writes);
            blocked = internal_cells(&reads) || internal_cells(&writes);
            for (uint32_t k = begin; k < i && !blocked; ++k) blocked = words_conflict(e,ws->items+k,w);
            if (blocked) continue;
            Word x = *w;
            x.label = ws->items[begin].label;
            ws->items[begin].label = 0;
            memmove(ws->items+begin+1,ws->items+begin,(i-begin)*sizeof x);
            ws->items[begin] = x;
            return;
        }
    }
    uint8_t label = ws->items[begin].label;
    ws->items[begin].label = 0;
    insert_word(e,ws,begin,NOP);
    ws->items[begin].label = label;
}

/* Waits, phases and flags ------------------------------------------------- */

static int is_nop(const Word *w) { return w->layout == WORD_OTHER && (w->bits & ~(BIT(43) | BIT(50) | BIT(55))) == NOP; }
static int ends_phase(int op) { return op == MOP_KILL || op == MOP_DEPTH; }

/* Lanes of internal registers that are live before every word. They do not
 * survive branches and labels, and count only once something in the block has
 * written them. Tests and dual words work on more lanes than the program
 * needs, so they read only the lanes whose result is used later. */
static uint64_t *internal_live(const Encoder *e) {
    const WordList *ws = &e->words;
    uint32_t n = ws->count;
    uint64_t *live = cg_alloc(e->cg,(n+3)*sizeof *live), now = 0, have = 0;
    struct Access { uint64_t reads, writes; } *access = cg_alloc(e->cg,(n+1)*4*sizeof *access);
    Cells dead = {{0}}; /* unified cells that are overwritten before they are read */
    for (uint32_t i = n; i-- > 0;) {
        const Word *w = ws->items+i;
        for (unsigned k = w->first < 0 ? 0 : w->issues; k-- > 0;) {
            const Instruction *in = e->in+w->first+k*issue_size(e,w);
            struct Access *a = access+4*i+k;
            Cells reads = {{0}}, writes = {{0}};
            if (in->op == MOP_BRANCH || in->op == MOP_KILL) { memset(&dead,0,sizeof dead); now = 0; }
            for (unsigned j = 0; j < issue_size(e,w); ++j) {
                Instruction copy = in[j];
                Cells from = {{0}}, to = {{0}};
                add_reads(in+j,&reads);
                add_reads(in+j,&from);
                add_writes(in+j,&to);
                int lanewise = copy.op == MOP_MUL || copy.op == MOP_ADD || copy.op == MOP_MAD || copy.op == MOP_MOVE || copy.op == MOP_MIN ||
                               copy.op == MOP_MAX || copy.op == MOP_FRACTION || copy.op == MOP_TEST;
                if ((w->layout == WORD_DUAL || w->layout == WORD_TEST) && lanewise && copy.dst.bank != BANK_PREDICATE && !copy.when) {
                    copy.dst.mask = 0;
                    for (unsigned c = 0; c < 4; ++c) {
                        Instruction one = in[j];
                        Cells lane = {{0}};
                        one.dst.mask = (uint8_t)(1u<<c);
                        if (!(in[j].dst.mask & one.dst.mask)) continue;
                        add_writes(&one,&lane);
                        uint64_t internal = internal_cells(&lane) & now;
                        remove_cells(&lane,&dead);
                        if (one.dst.bank == BANK_INTERNAL ? internal != 0 : !is_empty(&lane)) copy.dst.mask |= one.dst.mask;
                    }
                    /* A scalar source feeds all lanes. */
                    if (copy.dst.mask) for (unsigned s = 0; s < 3; ++s) if (copy.src[s].bank && copy.src[s].lane[1] == LANE_NONE) copy.dst.mask |= 1;
                    memset(&from,0,sizeof from);
                    add_reads(&copy,&from);
                }
                a->reads |= internal_cells(&from) | (copy.when ? internal_cells(&to) : 0);
                a->writes |= internal_cells(&to);
                if (!copy.when) unite(&writes,&to);
            }
            unite(&dead,&writes);
            remove_cells(&dead,&reads);
            now = (now & ~a->writes) | a->reads;
        }
        if (w->label) { memset(&dead,0,sizeof dead); now = 0; }
    }
    for (uint32_t i = 0; i < n; ++i) {
        const Word *w = ws->items+i;
        if (w->label) have = 0;
        for (unsigned k = 0; w->first >= 0 && k < w->issues; ++k) {
            access[4*i+k].reads &= have;
            have = word_op(e,w) == MOP_BRANCH ? 0 : have | access[4*i+k].writes;
        }
    }
    now = 0;
    for (uint32_t i = n; i-- > 0;) {
        const Word *w = ws->items+i;
        if (word_op(e,w) == MOP_BRANCH) now = 0;
        for (unsigned k = w->first < 0 ? 0 : w->issues; k-- > 0;) now = (now & ~access[4*i+k].writes) | access[4*i+k].reads;
        live[i] = now;
        if (w->label) now = 0;
    }
    return live;
}

/* The wait for a result stands before its first use, moved up above the live
 * range of internal registers. It also completes every earlier request, so
 * requests with the same position share it. The counters alternate, from zero in every block and behind a discard. */
static void add_waits(Encoder *e) {
    WordList *ws = &e->words;
    uint32_t n = ws->count, requests = 0;
    uint32_t *place = cg_alloc(e->cg,(n+1)*sizeof *place); /* the wait of the request in a word */
    uint64_t *live = internal_live(e);
    Cells reads, writes;
    for (uint32_t i = 0; i < n; ++i) {
        int op = word_op(e,ws->items+i);
        Cells result = {{0}};
        if (op != MOP_SAMPLE && op != MOP_LOAD) continue;
        add_writes(e->in+ws->items[i].first,&result);
        uint32_t j = i+1;
        for (; j < n; ++j) {
            const Word *w = ws->items+j;
            int next = word_op(e,w), touches = 0;
            if (w->label || (is_nop(w) && j == n-1) || next == MOP_BRANCH || ends_phase(next)) break;
            for (unsigned k = 0; w->first >= 0 && k < w->issues; ++k) {
                issue_access(e,w,k,&reads,&writes);
                touches |= meet(&reads,&result) || meet(&writes,&result);
            }
            if (touches) break;
        }
        while (j > i+1 && live[j]) --j;
        place[i] = j;
        ++requests;
    }
    if (!requests) return;
    for (uint32_t i = n, low = n; i-- > 0;) {
        if (!place[i]) continue;
        if (place[i] < low) low = place[i];
        place[i] = low;
    }
    WordList out = {0};
    unsigned counter = 0;
    uint32_t begin = 0; /* of the block */
    for (uint32_t i = 0; i <= n; ++i) {
        int found = 0;
        for (uint32_t k = 0; k < i; ++k) if (place[k] == i) found = 1;
        if (found) {
            Word *w = PUSH(e->cg,out);
            w->bits = WAIT | AT(counter,32);
            w->first = -1;
            w->issues = 1;
            counter ^= 1;
        }
        if (i == n) break;
        if (i && (ws->items[i].label || word_op(e,ws->items+i-1) == MOP_BRANCH || word_op(e,ws->items+i-1) == MOP_KILL)) { begin = i; counter = 0; }
        Word *w = PUSH(e->cg,out);
        *w = ws->items[i];
        if (place[i]) {
            /* The counter of the wait this request belongs to. */
            unsigned waits = 0;
            for (uint32_t at = begin+1; at < place[i]; ++at) for (uint32_t k = 0; k < at; ++k) if (place[k] == at) { ++waits; break; }
            w->bits |= AT(waits & 1,32);
        }
    }
    *ws = out;
}

/* The begin of the second phase, 0 if there is one phase only. */
static uint32_t second_phase(const Encoder *e) {
    const WordList *ws = &e->words;
    uint32_t cut = 0;
    for (uint32_t i = 0; i < ws->count; ++i) if (ends_phase(word_op(e,ws->items+i))) cut = i+1;
    return cut && cut < ws->count && is_nop(ws->items+cut) ? cut+1 : cut;
}

/* A kill or a depth output closes a first phase. */
static void add_phases(Encoder *e) {
    WordList *ws = &e->words;
    uint32_t cut = 0;
    int branches = 0;
    for (uint32_t i = 0; i < ws->count; ++i) {
        const Word *w = ws->items+i;
        if (ends_phase(word_op(e,w))) cut = i+1;
        if (word_op(e,w) == MOP_BRANCH) branches = 1;
    }
    if (cut) {
        if (cut < ws->count && is_nop(ws->items+cut)) ws->items[cut++].tail = 1;
        insert_word(e,ws,cut,PHASE);
        insert_word(e,ws,0,UINT64_C(0xfa44010000000000) | AT(branches,45));
    } else insert_word(e,ws,0,PHASE);
}

/* Successors of a word. The end of the program is the word behind the last one. */
static uint32_t branch_target(const Encoder *e, uint32_t index) {
    const WordList *ws = &e->words;
    uint32_t target = e->in[ws->items[index].first].target;
    uint32_t count = ws->count;
    for (uint32_t i = 0; i < count; ++i) if (ws->items[i].first >= 0 && (uint32_t)ws->items[i].first >= target) return i && ws->items[i-1].first < 0 && ws->items[i-1].label ? i-1 : i;
    return count && ws->items[count-1].bits == EMIT ? count-1 : count;
}

static int is_implicit_sample(const Instruction *i) {
    return i->op == MOP_SAMPLE && (i->detail == TEXTURE_PLAIN || i->detail == TEXTURE_BIAS);
}

/* Words that no derivative depends on are skipped for pixels outside the primitive. */
static void add_skips(Encoder *e) {
    WordList *ws = &e->words;
    uint32_t n = ws->count;
    uint8_t *hit = cg_alloc(e->cg,n+1), *root = cg_alloc(e->cg,n+1), *slope = cg_alloc(e->cg,n+1);
    int any = 0;
    if (!e->secondary && e->cg->fragment) {
        /* Cells that depend on uniforms only, before every word. */
        Cells *known = NULL;
        uint8_t *seen = NULL;
        for (uint32_t i = 0; i < n; ++i) {
            const Word *w = ws->items+i;
            if (w->first < 0) continue;
            const Instruction *in = e->in+w->first;
            if (is_implicit_sample(in) || (in->op == MOP_TEST && in->detail == TEST_AND)) root[i] = 1;
            for (unsigned k = 0; k < issue_size(e,w); ++k) if (in[k].op == MOP_DDX || in[k].op == MOP_DDY) slope[i] = 1; /* issues of a word agree in the operation */
            if (in->op != MOP_BRANCH || !in->when) continue;
            unsigned p = in->when >= WHEN_NOT_P0 ? in->when-WHEN_NOT_P0 : in->when-WHEN_P0;
            uint32_t j = i;
            while (j > 0 && !(word_op(e,ws->items+j) == MOP_TEST && e->in[ws->items[j].first].dst.bank == BANK_PREDICATE && e->in[ws->items[j].first].dst.index == p)) --j;
            if (word_op(e,ws->items+j) != MOP_TEST) continue;
            if (!known) {
                known = cg_alloc(e->cg,(n+1)*sizeof *known);
                seen = cg_alloc(e->cg,n+1);
                seen[0] = 1;
                for (int changed = 1; changed;) {
                    changed = 0;
                    for (uint32_t a = 0; a < n; ++a) {
                        if (!seen[a]) continue;
                        Cells now = known[a], reads, writes;
                        const Word *x = ws->items+a;
                        for (unsigned k = 0; x->first >= 0 && k < x->issues; ++k) {
                            issue_access(e,x,k,&reads,&writes);
                            int uniform = !is_empty(&reads) && word_op(e,x) != MOP_SAMPLE;
                            Cells rest = reads;
                            remove_cells(&rest,&now);
                            for (unsigned b = 0; b < CELL_WORDS; ++b) if (rest.bits[b] && (b < CELL_SA>>6 || b >= CELL_TEMP>>6)) uniform = 0;
                            if (uniform) unite(&now,&writes);
                            else remove_cells(&now,&writes);
                        }
                        uint32_t next[2] = {a+1,NO_BLOCK};
                        if (word_op(e,x) == MOP_BRANCH) {
                            next[1] = branch_target(e,a);
                            if (!e->in[x->first].when) next[0] = NO_BLOCK;
                        }
                        for (unsigned s = 0; s < 2; ++s) {
                            if (next[s] == NO_BLOCK) continue;
                            Cells merged = now;
                            if (seen[next[s]]) for (unsigned b = 0; b < CELL_WORDS; ++b) merged.bits[b] &= known[next[s]].bits[b];
                            if (seen[next[s]] && !memcmp(&merged,known+next[s],sizeof merged)) continue;
                            known[next[s]] = merged;
                            seen[next[s]] = 1;
                            changed = 1;
                        }
                    }
                }
            }
            Cells reads, writes;
            issue_access(e,ws->items+j,0,&reads,&writes);
            int uniform = !is_empty(&reads);
            remove_cells(&reads,known+j);
            for (unsigned b = 0; b < CELL_WORDS; ++b) if (reads.bits[b] && (b < CELL_SA>>6 || b >= CELL_TEMP>>6)) uniform = 0;
            if (uniform) ws->items[j].bits |= BIT(53);
            else root[j] = 1;
        }
        for (uint32_t i = 0; i < n; ++i) any |= root[i] | slope[i];
    }
    if (any) {
        Cells *need = cg_alloc(e->cg,(n+1)*sizeof *need);
        for (int changed = 1; changed;) {
            changed = 0;
            for (uint32_t i = n; i-- > 0;) {
                const Word *w = ws->items+i;
                Cells now = need[i+1], reads, writes;
                if (word_op(e,w) == MOP_BRANCH) {
                    uint32_t to = branch_target(e,i);
                    if (e->in[w->first].when) unite(&now,need+to);
                    else now = need[to];
                }
                if (root[i]) hit[i] = 1;
                for (unsigned k = w->first < 0 ? 0 : w->issues; k-- > 0;) {
                    issue_access(e,w,k,&reads,&writes);
                    if (root[i] || meet(&writes,&now)) {
                        hit[i] = 1;
                        if (!e->in[w->first].when) remove_cells(&now,&writes);
                        unite(&now,&reads);
                    } else if (slope[i]) unite(&now,&reads);
                }
                if (memcmp(&now,need+i,sizeof now)) { need[i] = now; changed = 1; }
            }
        }
    }
    for (uint32_t i = 0; i < n; ++i) if (ws->items[i].layout != WORD_OTHER) ws->items[i].bits |= AT(!hit[i],55);
}

/* The pixels of a quad run together in front of a derivative behind a branch. */
static void add_syncs(Encoder *e) {
    WordList *ws = &e->words;
    int any = 0;
    for (uint32_t i = 0; i < ws->count; ++i) any |= ws->items[i].first >= 0 && e->in[ws->items[i].first].sync;
    for (uint32_t i = 0; i < ws->count && any; ++i) {
        Word *w = ws->items+i;
        int sync = word_op(e,w) == MOP_BRANCH && e->in[w->first].sync;
        if (i+1 < ws->count && w[1].first >= 0) {
            unsigned op = word_op(e,w+1);
            sync |= ((op == MOP_DDX || op == MOP_DDY) && e->in[w[1].first].sync) || is_implicit_sample(e->in+w[1].first);
        }
        if (sync && (w->layout == WORD_MAD || w->layout == WORD_DOT || w->layout == WORD_DUAL)) insert_word(e,ws,i+1,NOP | BIT(55)); /* the bit selects their lanes, so another word has it */
        else if (sync) w->bits |= BIT(w->layout == WORD_OTHER ? 55 : 52);
    }
}

/* A word may not be separated from its successor while an internal lane is live behind the successor. */
static void add_locks(Encoder *e) {
    WordList *ws = &e->words;
    const uint64_t *live = internal_live(e);
    for (uint32_t i = 0; i < ws->count; ++i) {
        Word *w = ws->items+i;
        int lock = i+2 < ws->count && live[i+2];
        unsigned at = 43;
        switch (w->layout) {
        case WORD_DUAL: case WORD_ADDRESS: continue;
        case WORD_PACK: case WORD_BIT: case WORD_SAMPLE: case WORD_MEMORY: case WORD_TEST: at = 54; break;
        case WORD_OTHER:
            if (w->bits>>56 == 0xfa) {
                if (GET(w->bits,52,2) != 1) continue;
                at = 50;
            }
            break;
        default: break;
        }
        w->bits = (w->bits & ~BIT(at)) | AT(lock,at);
    }
}

static int can_end(const Word *w) {
    switch (w->layout) {
    case WORD_MOVE: case WORD_PACK: case WORD_SCALAR: case WORD_DOT: case WORD_MAD: case WORD_BIT: return 1;
    case WORD_OTHER: return is_nop(w) || (w->bits>>59 == 31 && GET(w->bits,56,3) == 4);
    default: return 0;
    }
}

void cg_encode(Cg *cg, const Instructions *stream, int secondary, Words *out) {
    Encoder e = {cg,stream->items,stream->count,secondary,{0}};
    uint8_t *labels = cg_alloc(cg,stream->count+1);
    for (uint32_t i = 0; i < stream->count; ++i)
        if (stream->items[i].op == MOP_BRANCH && stream->items[i].target <= stream->count) labels[stream->items[i].target] = 1;
    for (uint32_t i = 0; i < stream->count; ++i) {
        Word *w = PUSH(cg,e.words);
        w->bits = encode(&e,stream->items+i,&w->layout);
        w->first = (int32_t)i;
        w->issues = 1;
        w->label = labels[i];
        if (stream->items[i].dual) ++i;
    }
    if (!secondary && !cg->fragment) insert_word(&e,&e.words,e.words.count,EMIT);
    merge(&e);
    for (uint32_t i = 0; i < e.words.count; ++i) if (!i || (!secondary && (i == second_phase(&e) || e.words.items[i].label || word_op(&e,e.words.items+i-1) == MOP_BRANCH))) start_program(&e,i);
    add_waits(&e);
    if (!secondary) add_phases(&e);
    add_skips(&e);
    add_locks(&e);
    if (!secondary) add_syncs(&e);
    if (secondary && e.words.count && !can_end(e.words.items+e.words.count-1)) insert_word(&e,&e.words,e.words.count,NOP);
    if (secondary && e.words.count) e.words.items[e.words.count-1].bits |= BIT(50);
    for (uint32_t i = 0; i < e.words.count; ++i) {
        Word *w = e.words.items+i;
        if (w->tail) w->bits |= BIT(50);
        if (word_op(&e,w) == MOP_BRANCH) w->bits |= (branch_target(&e,i)-i) & 0xfffffu;
        *PUSH(cg,*out) = w->bits;
    }
}
