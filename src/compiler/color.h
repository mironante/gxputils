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

static uint64_t color_input(unsigned internal, unsigned mask, unsigned protect) {
    return UINT64_C(0x3880050080f00000) | (internal<<18) | (mask<<24) |
           ((uint64_t)(mask == 3 ? 4 : mask-1)<<35) | ((uint64_t)protect<<43);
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
        *q++ = UINT64_C(0xf800094000000000);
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
        im->code[0] != UINT64_C(0xfa44070000000000) ||
        im->code[im->count-1] != UINT64_C(0x40c40d7e00198002)) return;
    ScalarOp ops[120] = {0};
    Reg values[120] = {{0}};
    if (im->query && im->code[1] != UINT64_C(0xf800094000000000)) return;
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
        *q++ = UINT64_C(0xf800094000000000);
        if (sub == 2) {
            *q++ = color_input(0,mask,1);
            *q++ = load_vector(1,1,base)&~(UINT64_C(1)<<54);
            *q++ = UINT64_C(0x108047a200001f3d) |
                   (bias.word ? UINT64_C(0x0004000000248000) : 0);
        } else {
            *q++ = load_vector(0,1,base);
            *q++ = color_input(1,mask,0);
            *q++ = UINT64_C(0x10a407a600041f3d) | ((uint64_t)bias.word<<44);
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
            *q++ = UINT64_C(0xf800094000000000);
            if (mul) {
                *q++ = f32_mul(120,x,y) | UINT64_C(0xa0001000) |
                       ((uint64_t)(factor->kind == '-')<<37);
            } else {
                *q++ = color_input(0,mask,1);
            }
        }
        *q++ = load_vector(1,1,base)&~(UINT64_C(1)<<54);
        *q++ = mul ? UINT64_C(0x1080478200000f3d) :
                     UINT64_C(0x048082820003cf3d) | (x<<18) | (y<<20);
    } else {
        if ((mul && scale.bank != PA) || (add && bias.bank != PA)) return;
        mask = (mul ? 1u<<scale.word : 0) | (add ? 1u<<bias.word : 0);
        *q++ = UINT64_C(0xf800094000000000);
        *q++ = load_vector(0,1,base);
        *q++ = color_input(1,mask,0);
        if (mul && add)
            *q++ = UINT64_C(0x04a002820003cf7d) | (scale.word<<20) | ((uint64_t)bias.word<<45);
        else
            *q++ = UINT64_C(0x10a4078600040f3d) | ((uint64_t)(mask == 2)<<44) | (add ? 4096u : 0);
    }
    im->count = 1+(unsigned)(q-code);
    memcpy(im->code+1,code,(im->count-1)*sizeof *code);
    im->flags |= 4;
    im->extended = 1; /* Use the same schedule through the desktop frontend. */
    im->temps = temps;
    im->exact_temps = 1;
    im->pa = mask == 1 ? 4 : 2;
}
