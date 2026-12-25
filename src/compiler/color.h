/* Trace the four output lanes back to a uniform vector and a shared
 * scalar expression. TEMP references here identify producers rather
 * than physical registers, so moves and register reuse are transparent. */
static int color_splat(const ScalarOp *ops, Reg lanes[4], char kind, Reg *scalar) {
    Reg vector[4];
    for (unsigned j = 0; j < 4; ++j) {
        if (lanes[j].bank != TEMP || ops[lanes[j].word].kind != kind) return 0;
    }
    const ScalarOp *first = ops+lanes[0].word;
    for (unsigned side = 0; side < 2; ++side) {
        Reg factor = side ? first->a : first->b;
        if (factor.bank == SA) continue;
        unsigned j = 0;
        for (; j < 4; ++j) {
            const ScalarOp *op = ops+lanes[j].word;
            if ((!side || kind != '-') && same_source(op->b,factor)) vector[j] = op->a;
            else if ((side || kind != '-') && same_source(op->a,factor)) vector[j] = op->b;
            else break;
        }
        if (j == 4) {
            *scalar = factor;
            memcpy(lanes,vector,sizeof vector);
            return (int)side+1;
        }
    }
    return 0;
}

static uint64_t color_input(unsigned index, unsigned mask, int protect) {
    uint64_t word = encode_move(internal(index,0),mask,(Source){PA,0,mask == MASK_XY ? LANES_XYZW : mask-1,0},0);
    if (protect) hold_next(&word);
    return word;
}

/* Count independent factors in the single-use chain. Group X before
 * Y like the SDK, so the last X read determines when PA0 is reusable.
 * Reassociation can change rounding. Keep shared subtrees intact. */
static unsigned color_product(uint64_t *out, const ScalarOp *ops, Reg result,
                              unsigned *mask, unsigned *temps) {
    unsigned factors[2] = {0};
    while (result.bank == TEMP) {
        const ScalarOp *op = ops+result.word;
        if (op->kind != '*') return 0;
        Reg left = op->a, right = op->b;
        if (right.bank == TEMP) { left = op->b; right = op->a; }
        if (right.bank != PA) return 0;
        ++factors[right.word];
        result = left;
    }
    if (result.bank != PA) return 0;
    ++factors[result.word];
    unsigned n = factors[0]+factors[1], last_x = factors[0];
    *mask = (last_x != 0) | ((factors[1] != 0)<<1);
    unsigned x = last_x == 0, y = last_x < 2;
    uint64_t *q = out;
    if (n == 2) {
        *q++ = NOP_NOSCHED;
        *q++ = f32_mul(120,x,y) | UINT64_C(0xa0000000);
    } else {
        /* X only allocates four PA words. If both lanes are needed
         * and X survives the square, use a single temporary instead. */
        unsigned scratch = last_x > 2 && *mask == 1 ? 2 : 0;
        *temps = last_x > 2 && *mask == 3;
        *q++ = f32_mul(scratch,x,y) | UINT64_C(0xa0000000) |
               (*temps ? 0 : UINT64_C(2)<<32);
        *q++ = f32_mul(120,scratch,last_x <= 2) | UINT64_C(0x20000000) |
               (*temps ? 0 : UINT64_C(2)<<30);
        for (unsigned j = 3; j < n; ++j)
            *q++ = f32_scale(120,0,j >= last_x) | UINT64_C(0x80000000);
    }
    return (unsigned)(q-out);
}

#include "channels.h"

static void schedule_color(Image *im) {
    if (im->count < 10 || im->count > 120 || im->literal_count || im->uniform_base ||
        im->code[0] != PHASE ||
        im->code[im->count-1] != PACK_RESULT) return;
    ScalarOp ops[120] = {0};
    Reg values[120] = {{0}};
    if (im->query && im->code[1] != NOP_NOSCHED) return;
    for (unsigned i = 1+im->query; i+1 < im->count; ++i) {
        ScalarOp *q = ops+i;
        if (!scalar_op(q,im->code[i],i,im->count) ||
            (q->kind != 'm' && q->kind != '+' && q->kind != '-' && q->kind != '*')) return;
        Reg *src[] = {&q->a,&q->b};
        for (unsigned k = 0; k < (q->kind == 'm' ? 1u : 2u); ++k) {
            Reg *r = src[k];
            if (r->bank == TEMP) {
                if (values[r->word].bank == TEMP && !values[r->word].word) return;
                *r = values[r->word];
            } else if (r->bank != SA && (r->bank != PA || r->word > (im->query ? 5u : 1u))) return;
        }
        values[q->dst] = q->kind == 'm' ? q->a : (Reg){TEMP,i};
    }
    if (schedule_channels(im,ops,values) || im->query || !im->iterator) return;
    Reg bias = {0}, scale = {0};
    int add = color_splat(ops,values,'+',&bias);
    int sub = !add ? color_splat(ops,values,'-',&bias) : 0;
    int mul = !sub && color_splat(ops,values,'*',&scale);
    if ((!mul && !add && !sub) || values[0].bank != SA || (values[0].word&1) ||
        values[0].word+4 > im->uniforms) return;
    for (unsigned j = 1; j < 4; ++j)
        if (!adjacent(values[j-1],values[j])) return;

    uint64_t code[124], *q = code;
    unsigned mask = 0, temps = 0, base = values[0].word;
    if (sub) {
        /* The scalar form encodes b-a. Put the negated input in i0. */
        if (bias.bank != PA) return;
        mask = 1u<<bias.word;
        *q++ = NOP_NOSCHED;
        if (sub == 2) {
            *q++ = color_input(0,mask,1);
            *q++ = load_vector(1,1,base)&~(UINT64_C(1)<<54);
            unsigned lane = bias.word;
            *q++ = encode_half_alu('+',minus(internal(0,0)),SELECT(lane,lane,lane,lane),internal(1,LANES_XYZW));
        } else {
            *q++ = load_vector(0,1,base);
            *q++ = color_input(1,mask,0);
            *q++ = encode_half_alu('+',minus(internal(0,0)),SEL_XYZW,internal(1,bias.word));
        }
    } else if ((!mul && bias.bank == TEMP) || (!add && scale.bank == TEMP)) {
        const ScalarOp *factor = ops+(mul ? scale.word : bias.word);
        unsigned x = factor->a.word, y = factor->b.word;
        if (mul && factor->kind == '*') {
            unsigned count = color_product(q,ops,scale,&mask,&temps);
            if (!count) return;
            q += count;
        } else {
            if (factor->a.bank != PA || factor->b.bank != PA ||
                (!mul && factor->kind != '*')) return;
            mask = (1u<<x) | (1u<<y);
            if (x > y && factor->kind != '-') { unsigned t = x; x = y; y = t; }
            *q++ = NOP_NOSCHED;
            if (mul) {
                *q++ = f32_mul(120,x,y) | UINT64_C(0xa0001000) |
                       ((uint64_t)(factor->kind == '-')<<37);
            } else {
                *q++ = color_input(0,mask,1);
            }
        }
        *q++ = load_vector(1,1,base)&~(UINT64_C(1)<<54);
        *q++ = mul ? encode_half_alu('*',internal(0,0),SELECT(SEL_X,SEL_X,SEL_X,SEL_X),internal(1,LANES_XYZW)) :
                     encode_half_mad(internal(0,x),internal(0,y),internal(1,LANES_XYZW));
    } else {
        if ((mul && scale.bank != PA) || (add && bias.bank != PA)) return;
        mask = (mul ? 1u<<scale.word : 0) | (add ? 1u<<bias.word : 0);
        *q++ = NOP_NOSCHED;
        *q++ = load_vector(0,1,base);
        *q++ = color_input(1,mask,0);
        if (mul && add)
            *q++ = encode_half_mad(internal(0,LANES_XYZW),internal(1,scale.word),internal(1,bias.word));
        else
            *q++ = encode_half_alu(add ? '+' : '*',internal(0,0),SEL_XYZW,internal(1,mask == 2));
    }
    im->count = 1+(unsigned)(q-code);
    memcpy(im->code+1,code,(im->count-1)*sizeof *code);
    im->flags |= 4;
    im->extended = 1; /* Use the same schedule through the desktop frontend. */
    im->temps = temps;
    im->exact_temps = 1;
    im->pa = mask == 1 ? 4 : 2;
}
