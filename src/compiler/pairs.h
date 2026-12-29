/* Expression model, and schedules for vertex outputs and uniform-only
 * fragment colors.
 *
 * The SDK evaluates these F32 vectors as two register pairs, XY then ZW. The
 * rules below were derived from its output for generated expressions rather
 * than from individual shaders. tests/pairs.py records the covered families.
 *
 *   - Factors and addends keep source order, but a replicated scalar is second
 *     and a swizzled vector is first. Only the first source of VMUL and VADD
 *     selects lanes freely.
 *   - A subtrahend is a negated first operand. A constant subtrahend becomes a
 *     negative addend instead.
 *   - Uniform-only arithmetic runs once in the secondary stream. */
enum { MAX_TRACE = 256 };

enum { IDENTITY = SELECT(SEL_X,SEL_Y,SEL_Z,SEL_W) };

typedef struct {
    char form;            /* v: two pairs, w: selected lanes, s: replicated register, k: constant */
    unsigned bank, pair[2], lane;
    unsigned component;   /* of a replicated register in its source vector */
    unsigned select;      /* lanes of form w, which may include immediates */
    uint32_t bits;
    int negative;
} Term;

typedef struct {
    char op;              /* =: term a, *, +: a op b, m: a*b+c */
    Term a, b, c;
} Expression;

typedef struct {
    Image *im;            /* naive code and its literals */
    const ScalarOp *ops;
    uint64_t primary[32], secondary[16];
    uint32_t literals[8];
    unsigned primary_count, secondary_count, literal_count;
    unsigned top;         /* first SA pair past every one in use */
    unsigned temps;
    int several;          /* later outputs may read any uniform */
    int swizzles;         /* all lanes of a term come from one vector */
    int secondary_end;    /* the last secondary word carries the end flag */
    int spare_input;      /* no later output reads PA0..1 */
    int arithmetic, failed;
} Pairs;

static uint32_t bits_of(float value) {
    uint32_t bits;
    memcpy(&bits,&value,sizeof bits);
    return bits;
}

static int constant_lane(const Pairs *p, Reg r, uint32_t *bits) {
    if (r.bank == SA && r.word >= p->im->uniforms) {
        *bits = p->im->literals[r.word-p->im->uniforms];
        return 1;
    }
    if (r.bank != TEMP || p->ops[r.word].kind != 'c') return 0;
    *bits = p->ops[r.word].a.word;
    return 1;
}

static int immediate_selector(uint32_t bits) {
    return !bits ? SEL_0 : bits == 0x3f800000u ? SEL_1 : bits == 0x40000000u ? SEL_2 :
           bits == 0x3f000000u ? SEL_HALF : -1;
}

/* First word of the uniform row or stage input that holds a register. */
static unsigned vector_base(const Pairs *p, Reg r) {
    const Image *im = p->im;
    if (r.bank == PA && im->sample_word) return r.word < im->sample_word ? 0 : im->sample_word;
    if (r.bank == PA && im->fp) for (unsigned i = im->input_count; i-- > 0;)
        if (r.word >= im->inputs[i].word) return im->inputs[i].word;
    return r.word&~3u;
}

/* Lanes of one source vector in any order, optionally with immediates. */
static int read_lanes(const Pairs *p, Channels v, Term *t) {
    unsigned base = ~0u;
    t->form = 'w';
    t->select = 0;
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t bits;
        int lane;
        if (constant_lane(p,v.lane[i],&bits)) {
            lane = immediate_selector(bits);
            if (lane < 0) return 0;
        } else {
            Reg r = v.lane[i];
            unsigned first = vector_base(p,r);
            if (r.bank == TEMP || (base != ~0u && (first != base || r.bank != t->bank))) return 0;
            base = first;
            t->bank = r.bank;
            lane = (int)(r.word-first);
        }
        t->select |= (unsigned)lane<<(3*i);
    }
    if (base == ~0u || (base&1)) return 0;
    t->pair[0] = base/2;
    t->pair[1] = base/2+1;
    return 1;
}

static int read_term(const Pairs *p, Channels v, Term *t) {
    *t = (Term){0};
    unsigned constants = 0;
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t bits;
        if (!constant_lane(p,v.lane[i],&bits)) continue;
        if (constants && bits != t->bits) return read_lanes(p,v,t);
        t->bits = bits;
        ++constants;
    }
    if (constants) {
        t->form = 'k';
        return constants == 4 || read_lanes(p,v,t);
    }
    int same = 1;
    for (unsigned i = 0; i < 4; ++i) {
        if (v.lane[i].bank == TEMP) return 0;
        same &= same_source(v.lane[i],v.lane[0]);
    }
    t->bank = v.lane[0].bank;
    if (same) {
        t->form = 's';
        t->pair[0] = t->pair[1] = v.lane[0].word/2;
        t->lane = v.lane[0].word&1;
        t->component = v.lane[0].word-vector_base(p,v.lane[0]);
        return 1;
    }
    if (read_lanes(p,v,t)) {
        if (t->select == IDENTITY) t->form = 'v';
        return 1;
    }
    if (p->swizzles) return 0;
    t->form = 'v';
    for (unsigned i = 0; i < 4; i += 2) {
        if ((v.lane[i].word&1) || !adjacent(v.lane[i],v.lane[i+1]) || v.lane[i].bank != t->bank) return 0;
        t->pair[i/2] = v.lane[i].word/2;
    }
    return 1;
}

static int is_vector(const Term *t) {
    return t->form == 'v' || t->form == 'w';
}

static int same_term(const Term *a, const Term *b) {
    return a->form == b->form && a->bank == b->bank && a->pair[0] == b->pair[0] &&
           a->pair[1] == b->pair[1] && a->lane == b->lane && a->select == b->select && a->bits == b->bits;
}

/* Register that holds one lane of a term without immediates. */
static Reg term_lane(const Term *t, unsigned i) {
    unsigned lane = t->form == 'v' ? 2*(t->pair[i/2]-t->pair[0])+(i&1) : t->form == 's' ? t->lane : t->select>>(3*i)&7;
    return (Reg){t->bank,2*t->pair[0]+lane};
}

static int has_immediate(unsigned select) {
    for (unsigned i = 0; i < 4; ++i) if ((select>>(3*i)&7) > SEL_W) return 1;
    return 0;
}

/* Each half is a register pair or one replicated lane, as VMAD2 requires. ZWXY
 * and XYZZ fit while WZYX does not. */
static int halves_fit(const Term *t) {
    if (t->form != 'w') return 1;
    if (has_immediate(t->select)) return 0;
    for (unsigned i = 0; i < 4; i += 2) {
        Reg x = term_lane(t,i), y = term_lane(t,i+1);
        if (x.word != y.word && ((x.word&1) || y.word != x.word+1)) return 0;
    }
    return 1;
}

static int whole_vector(const Term *t) {
    return t->form == 'v' && t->pair[1] == t->pair[0]+1;
}

/* Copy one binary node. '-' yields left minus right, as in the source. */
static char read_node(const Pairs *p, Channels v, Channels *left, Channels *right) {
    if (v.lane[0].bank != TEMP) return 0;
    char kind = p->ops[v.lane[0].word].kind;
    if ((kind != '*' && kind != '+' && kind != '-') || !split_channels(p->ops,v,kind,left,right)) return 0;
    if (kind == '-') { Channels t = *left; *left = *right; *right = t; }
    return kind;
}

static int read_signed(const Pairs *p, Channels v, Term *t) {
    Channels zero,x;
    Term z;
    if (read_term(p,v,t)) return 1;
    if (read_node(p,v,&zero,&x) != '-' || !read_term(p,zero,&z) || z.form != 'k' || z.bits ||
        !read_term(p,x,t)) return 0;
    if (t->form == 'k') t->bits ^= 0x80000000u;
    else t->negative = 1;
    return 1;
}

static void swap_terms(Term *a, Term *b) {
    Term t = *a;
    *a = *b;
    *b = t;
}

static int read_product(const Pairs *p, Channels v, Term *a, Term *b) {
    Channels left,right;
    if (read_node(p,v,&left,&right) != '*' || !read_signed(p,left,a) || !read_signed(p,right,b)) return 0;
    if (!is_vector(a)) swap_terms(a,b);
    return is_vector(a);
}

static int read_expression(const Pairs *p, Channels v, Expression *e) {
    *e = (Expression){0};
    Channels left,right;
    if (read_term(p,v,&e->a)) { e->op = '='; return 1; }
    char kind = read_node(p,v,&left,&right);
    if (!kind) return 0;
    if (kind == '*') {
        e->op = '*';
        if (!read_product(p,v,&e->a,&e->b)) return 0;
        if (e->b.negative) {
            if (e->a.negative) return 0;
            swap_terms(&e->a,&e->b);
        }
        if (e->b.form == 'k' && e->b.bits == 0x3f800000u && !e->a.negative) e->op = '=';
        return e->b.form != 'k' || (e->b.bits<<1) != 0;
    }
    int minus = kind == '-';
    if (minus && read_term(p,left,&e->a) && e->a.form == 'k' && !e->a.bits) {
        if (read_product(p,right,&e->a,&e->b)) {
            e->op = '*';
            e->a.negative ^= 1;
            return !e->b.negative;
        }
        e->op = '=';
        return read_term(p,right,&e->a) && (e->a.negative = 1);
    }
    if (read_product(p,left,&e->a,&e->b)) {
        if (!read_term(p,right,&e->c)) return 0;
        e->op = 'm';
        if (minus && e->c.form == 'k') e->c.bits ^= 0x80000000u;
        else e->c.negative = minus;
        return !e->a.negative && !e->b.negative;
    }
    if (read_product(p,right,&e->a,&e->b)) {
        if (!read_term(p,left,&e->c) || e->a.negative || e->b.negative) return 0;
        e->op = 'm';
        e->b.negative = minus;
        return 1;
    }
    if (!read_signed(p,left,&e->a) || !read_signed(p,right,&e->b)) return 0;
    e->op = '+';
    if (minus && e->b.form == 'k') e->b.bits ^= 0x80000000u;
    else if (minus) {
        if (e->a.negative || e->b.negative) return 0;
        e->b.negative = 1;
        swap_terms(&e->a,&e->b);
        return is_vector(&e->a) || is_vector(&e->b);
    }
    if (e->b.negative) swap_terms(&e->a,&e->b);
    if (e->b.negative) return 0;
    if (!e->a.negative && !is_vector(&e->a)) swap_terms(&e->a,&e->b);
    if (is_vector(&e->a) && e->b.form == 'k' && !(e->b.bits<<1)) e->op = '=';
    return is_vector(&e->a) || is_vector(&e->b);
}

/* Copies read either lane of the F32 constant bank. Operands and single lanes
 * use only the X lanes and the value one, and take the rest from the pool. */
static int hardware_constant(uint32_t bits, int copied, Source *s) {
    GxpOperand slot = {0};
    slot.bank = GXP_BANK_CONSTANT;
    slot.format = GXP_FMT_F32;
    s->bank = CONSTANT;
    for (unsigned i = 0; i < 100; ++i) {
        float value;
        slot.value = i/2;
        if ((i&1) && !copied && bits != 0x3f800000u) continue;
        if (gxp_constant(&slot,i&1,&value) && bits_of(value) == bits) {
            s->pair = i/2;
            s->lanes = i&1 ? LANES_YYYY : LANES_XXXX;
            return 1;
        }
    }
    return 0;
}

static unsigned pool_literal(Pairs *p, uint32_t bits) {
    unsigned i = 0, base = p->im->uniforms;
    while (i < p->literal_count && p->literals[i] != bits) ++i;
    if (i == sizeof p->literals/sizeof *p->literals || base+i >= 120) {
        p->failed = 1;
        return 0;
    }
    if (i == p->literal_count) p->literals[p->literal_count++] = bits;
    return base+i;
}

/* Turn a constant into a register before planning, addends first. */
static void place_constant(Pairs *p, Term *t) {
    Source s;
    if (t->form != 'k') return;
    if (hardware_constant(t->bits,0,&s)) {
        t->bank = CONSTANT;
        t->pair[0] = t->pair[1] = s.pair;
        t->lane = s.lanes;
    } else {
        unsigned word = pool_literal(p,t->bits);
        t->bank = SA;
        t->pair[0] = t->pair[1] = word/2;
        t->lane = word&1;
    }
    t->form = 's';
}

/* A source of one result pair with fixed selectors. */
static Source term_source(const Term *t, unsigned half, int secondary) {
    Source s = {t->bank,t->pair[half],t->form == 'v' ? LANES_XYZW : t->lane,t->negative};
    if (t->form == 'w') {
        unsigned x = t->select>>(6*half)&7, y = t->select>>(6*half+3)&7;
        s.pair = t->pair[0]+x/2;
        s.lanes = x == y ? x&1 : LANES_XYZW;
    }
    if (t->bank == TEMP && t->pair[0] >= INTERNAL && half) {
        s.pair = INTERNAL;
        s.lanes = LANES_ZWZW;
    }
    if (secondary && s.bank == SA) s.bank = PA;
    return s;
}

/* Swizzles that the SDK reads through the fixed selectors of VMUL and VADD. */
static int fixed_swizzle(const Term *t) {
    return t->form != 'w' || t->select == SELECT(0,1,0,1) || t->select == SELECT(2,3,2,3) || t->select == SELECT(0,0,1,1);
}

/* A first source reads through free selectors. The two lanes past the result
 * hold what the SDK leaves there: the next lanes of the swizzle, or X after
 * the last one. A lane below the lowest one in use becomes zero. */
static Source selected_source(const Term *t, unsigned half, int secondary, unsigned *select) {
    unsigned word = t->form == 'w' ? t->select : IDENTITY, lane[4], low = 4;
    Source s = {t->bank,t->pair[half],0,t->negative};
    if (secondary && s.bank == SA) s.bank = PA;
    if (t->form == 's') {
        unsigned l = t->lane;
        *select = half && (t->component || l) ? SELECT(l,l,SEL_0,SEL_0) : SELECT(l,l,l,l);
        return s;
    }
    if (t->form == 'v') {
        *select = half ? SELECT(SEL_X,SEL_Y,SEL_0,SEL_0) : IDENTITY;
        return s;
    }
    if (half) word >>= 6; /* leaves XX after ZW */
    for (unsigned i = 0; i < 4; ++i) lane[i] = word>>(3*i)&7;
    for (unsigned i = 0; i < 2; ++i) if (lane[i] < low) low = lane[i];
    if (low == 4) {
        /* Both lanes are immediates. */
        s.bank = IMMEDIATE;
        s.pair = 0;
        low = 0;
    } else {
        s.pair = t->pair[0]+low/2;
        /* A pair or a single lane also has a plain name, except when negated. */
        if (!half && !t->negative) {
            if (lane[0] == lane[1]) lane[2] = lane[3] = lane[0];
            else if (!(lane[0]&1) && lane[1] == lane[0]+1) { lane[2] = SEL_Z; lane[3] = SEL_W; }
        }
    }
    for (unsigned i = 0; i < 4; ++i) {
        if (lane[i] > SEL_W) continue;
        lane[i] = i > 1 && lane[i] < low ? SEL_0 : lane[i]-(low&2);
    }
    *select = SELECT(lane[0],lane[1],lane[2],lane[3]);
    return s;
}

static uint64_t alu_half(char op, Source dst, const Expression *e, unsigned half, int secondary) {
    unsigned select;
    Source a = selected_source(&e->a,half,secondary,&select);
    return encode_alu(op,dst,MASK_XY,a,select,term_source(&e->b,half,secondary));
}

/* Settle the operand order of a product or sum. Two swizzled vectors return
 * -1, as the second then has to pass through an internal register. */
static int order_operands(Expression *e) {
    if (e->op == 'm') {
        int a = halves_fit(&e->a), b = halves_fit(&e->b);
        if ((e->a.form == 'w' && has_immediate(e->a.select)) || (e->b.form == 'w' && has_immediate(e->b.select))) return 0; /* VPCK has no constant lanes. */
        if (!halves_fit(&e->c) || (!a && !b) || (!(a && b) && (e->a.negative || e->b.negative))) return 0;
        if (a && !b) swap_terms(&e->a,&e->b);
        return a && b ? 1 : -1;
    }
    if ((e->a.form == 'v' && !whole_vector(&e->a)) || (e->b.form == 'v' && !whole_vector(&e->b)) ||
        (e->b.form == 'w' && has_immediate(e->b.select))) return 0;
    if (e->a.form == 'w' && has_immediate(e->a.select)) return e->b.form == 's' && e->b.bank == CONSTANT && e->b.pair[0] == 1;
    if (!fixed_swizzle(&e->b)) {
        if (e->a.negative && fixed_swizzle(&e->a)) return 0; /* VMAD3 form */
        if (!fixed_swizzle(&e->a)) return -1;
        swap_terms(&e->a,&e->b);
    } else if (!e->a.negative && e->a.form == 'w' && e->b.form == 'v' && fixed_swizzle(&e->a)) swap_terms(&e->a,&e->b);
    return 1;
}

/* A swizzled copy with immediates is a product with one. */
static int copy_product(Expression *e) {
    if (e->op != '=' || e->a.form == 'k' || (!e->a.negative && (e->a.form != 'w' || !has_immediate(e->a.select)))) return 0;
    e->op = '*';
    e->b = (Term){0};
    e->b.form = 'k';
    e->b.bits = 0x3f800000u;
    return 1;
}

/* Both result pairs are equal when every operand repeats its first pair. */
static int repeats(const Expression *e) {
    const Term *terms[] = {&e->a,&e->b,&e->c};
    for (unsigned i = 0; i < 3; ++i) {
        const Term *t = terms[i];
        if (t->bank == TEMP && t->pair[0] >= INTERNAL) return 0; /* One register holds both halves. */
        if ((t->form == 'v' && t->pair[0] != t->pair[1]) || (t->form == 'w' && (t->select&63) != t->select>>6)) return 0;
    }
    return 1;
}

static int reads_pair(const Term *t, unsigned half, unsigned pair) {
    if (!t->form || t->form == 'k' || t->bank != SA) return 0;
    if (t->form != 'w') return t->pair[half] == pair;
    for (unsigned i = 0; i < 2; ++i) {
        unsigned lane = t->select>>(6*half+3*i)&7;
        if (lane < 4 && t->pair[0]+lane/2 == pair) return 1;
    }
    return 0;
}

static int reads_uniform(const Expression *e, unsigned half, unsigned pair) {
    return reads_pair(&e->a,half,pair) || reads_pair(&e->b,half,pair) || reads_pair(&e->c,half,pair);
}

static void secondary_alu(Pairs *p, const Expression *e, const unsigned dst[2]) {
    for (unsigned half = 0; half < 2; ++half) {
        Source d = {PA,dst[half],0,0};
        uint64_t word;
        if (half && repeats(e)) {
            word = encode_move(d,MASK_XY,(Source){PA,dst[0],LANES_XYZW,0},0) | END_MOVE;
            p->secondary_end = 1;
        } else if (e->op == 'm') {
            Source a = term_source(&e->a,half,1), b = term_source(&e->b,half,1), c = term_source(&e->c,half,1);
            /* The allocator exchanges factors in these cases. */
            int vectors = is_vector(&e->a) && is_vector(&e->b) && e->a.bank != TEMP, swap;
            if (!half) swap = vectors && e->b.negative && e->c.form == 's';
            else if (same_term(&e->a,&e->c)) swap = e->b.bank == SA && dst[1] == e->a.pair[1];
            else swap = vectors && is_vector(&e->c) && !same_term(&e->b,&e->c);
            if (swap) {
                int negative = b.negative;
                Source t = a;
                a = b;
                b = t;
                b.negative = negative;
                a.negative = 0;
            }
            if (a.bank == TEMP && half) a.lanes = LANES_ZWXY;
            word = encode_mad(d,a,b,c);
        } else word = alu_half(e->op,d,e,half,1);
        p->secondary[p->secondary_count++] = word;
        if (p->top <= dst[half]) p->top = dst[half]+1;
    }
}

static int uses_bank(const Expression *e, unsigned bank) {
    return (e->a.form && e->a.form != 'k' && e->a.bank == bank) ||
           (e->b.form && e->b.form != 'k' && e->b.bank == bank) ||
           (e->c.form && e->c.form != 'k' && e->c.bank == bank);
}

static Source pair_of(unsigned bank, unsigned pair) {
    return (Source){bank,pair,LANES_XYZW,0};
}

static void primary_word(Pairs *p, uint64_t word) {
    if (p->primary_count == sizeof p->primary/sizeof *p->primary) p->failed = 1;
    else p->primary[p->primary_count++] = word;
}

/* Load the operand whose lanes no fixed selector can read into i0. This is the
 * second operand of a sum or product and the first one of a MAD. */
static int internal_operand(Pairs *p, Expression *e, int secondary) {
    Term *t = e->op == 'm' ? &e->a : &e->b;
    unsigned lanes[4], bank = secondary && t->bank == SA ? PA : t->bank;
    if (t->form != 'w' || p->secondary_count+2 > sizeof p->secondary/sizeof *p->secondary) return 0;
    for (unsigned i = 0; i < 4; ++i) lanes[i] = t->select>>(3*i)&7;
    uint64_t pack = encode_pack(0,pair_of(TEMP,INTERNAL),15,pair_of(bank,t->pair[0]),pair_of(bank,t->pair[0]+1),lanes) |
                    UINT64_C(1)<<54;
    if (secondary) {
        p->secondary[p->secondary_count++] = NOP_NOSCHED;
        p->secondary[p->secondary_count++] = pack;
    } else {
        primary_word(p,NOP_NOSCHED);
        primary_word(p,pack);
    }
    *t = (Term){0};
    t->form = 'v';
    t->bank = TEMP;
    t->pair[0] = t->pair[1] = INTERNAL;
    return 1;
}

/* Copy one output pair from any two register lanes. */
static uint64_t copy_pair(Source dst, Reg x, Reg y) {
    if (same_source(x,y)) {
        Source s = {x.bank,x.word/2,x.word&1,0};
        return encode_move(dst,MASK_XY,s,0);
    }
    if (!(x.word&1) && adjacent(x,y)) return encode_move(dst,MASK_XY,pair_of(x.bank,x.word/2),0);
    unsigned low = (x.word < y.word ? x.word : y.word)/2, high = (x.word < y.word ? y.word : x.word)/2;
    unsigned lanes[4] = {(x.word&1)+2*(x.word/2 != low),(y.word&1)+2*(y.word/2 != low),0,0};
    Source zero = {IMMEDIATE,0,0,0};
    return encode_pack(0,dst,MASK_XY,pair_of(x.bank,low),low == high ? zero : pair_of(x.bank,high),lanes);
}

/* Constant positions, and an input XY pair before two pooled literals. */
static int copy_constants(Pairs *p, Channels v, unsigned output) {
    uint32_t bits[4] = {0};
    unsigned mask = 0;
    for (unsigned i = 0; i < 4; ++i) if (constant_lane(p,v.lane[i],bits+i)) mask |= 1u<<i;
    Source first = {OUTPUT,output,0,0}, second = {OUTPUT,output+1,0,0};
    if (mask == 15) {
        Source s;
        if (bits[0] == bits[1] && bits[0] == bits[2] && bits[0] == bits[3]) {
            int hardware = hardware_constant(bits[0],1,&s);
            if (!hardware) {
                unsigned word = pool_literal(p,bits[0]);
                s = (Source){SA,word/2,word&1,0};
            }
            primary_word(p,encode_move(first,MASK_XY,s,0));
            primary_word(p,encode_move(second,MASK_XY,hardware ? pair_of(OUTPUT,output) : s,0));
            return 1;
        }
        if (!bits[0] && !bits[1] && !bits[2] && bits[3] == 0x3f800000u) {
            primary_word(p,encode_move(first,MASK_XY,pair_of(CONSTANT,0),1));
            return 1;
        }
        return 0;
    }
    if (mask != 12 || bits[2] == bits[3] || v.lane[0].bank != PA || (v.lane[0].word&1) ||
        !adjacent(v.lane[0],v.lane[1])) return 0;
    unsigned literal = pool_literal(p,bits[2]);
    if ((literal&1) || pool_literal(p,bits[3]) != literal+1) return 0;
    primary_word(p,encode_move(first,MASK_XY,pair_of(PA,v.lane[0].word/2),0));
    primary_word(p,encode_move(second,MASK_XY,pair_of(SA,literal/2),0));
    return 1;
}

static int copy_vector(Pairs *p, Channels v, unsigned output) {
    unsigned constants = 0, literal = 0;
    uint32_t bits;
    for (unsigned i = 0; i < 4; ++i) {
        if (constant_lane(p,v.lane[i],&bits)) { ++constants; literal = i; }
        else if (v.lane[i].bank == TEMP) return 0;
    }
    if (constants > 1 || (constants && literal != 3)) return copy_constants(p,v,output);
    if (constants) {
        Source s;
        constant_lane(p,v.lane[3],&bits);
        if (hardware_constant(bits,0,&s)) return 0;
        v.lane[3] = (Reg){SA,pool_literal(p,bits)};
    }
    Source first = {OUTPUT,output,0,0}, second = {OUTPUT,output+1,0,0};
    if (v.lane[0].bank != v.lane[1].bank || v.lane[2].bank != v.lane[3].bank || v.lane[0].bank != v.lane[2].bank) {
        for (unsigned i = 0; i < 4; i += 2) {
            Reg x = v.lane[i], y = v.lane[i+1];
            Source dst = i ? second : first;
            if (x.bank == y.bank) {
                primary_word(p,copy_pair(dst,x,y));
            } else {
                if (x.bank != PA || (x.word&1)) return 0;
                primary_word(p,encode_word_move((Reg){OUTPUT,2*dst.pair},x));
                primary_word(p,encode_move(dst,2,(Source){y.bank,y.word/2,y.word&1,0},0));
            }
        }
        return 1;
    }
    const Reg *r = v.lane;
    uint64_t a = copy_pair(first,r[0],r[1]), b = copy_pair(second,r[2],r[3]);
    int pair = !(r[0].word&1) && adjacent(r[0],r[1]);
    /* One repeated move advances both sides by a pair. */
    if ((pair || same_source(r[0],r[1])) && r[2].word == r[0].word+2 && r[3].word == r[1].word+2) {
        primary_word(p,a | UINT64_C(1)<<44);
    } else if (pair && !r[0].word && !output) {
        /* The coalesced copy of the first pair is emitted last. */
        primary_word(p,b);
        primary_word(p,a);
    } else {
        primary_word(p,a);
        primary_word(p,r[0].word == r[2].word && r[1].word == r[3].word ?
                       encode_move(second,MASK_XY,pair_of(OUTPUT,output),0) : b);
    }
    return 1;
}

/* Vertex results are copied separately, so ZW is allocated first. */
static int uniform_result(Pairs *p, const Expression *e, int copied, unsigned dst[2]) {
    dst[1] = 0;
    if (p->several) {
        /* Stay above every uniform, since the other outputs are not known here. */
        dst[1] = (p->im->uniforms+9)/2;
        if (dst[1] < p->top) dst[1] = p->top;
        dst[0] = dst[1]+1;
        if (2*dst[0]+2 > 120 || repeats(e)) return 0;
        secondary_alu(p,e,dst);
        return 1;
    }
    while (copied && (reads_uniform(e,0,dst[1]) || reads_uniform(e,1,dst[1]))) ++dst[1];
    dst[0] = dst[1]+1;
    while (reads_uniform(e,1,dst[0]) || (copied && reads_uniform(e,0,dst[0]))) ++dst[0];
    if (2*dst[0]+2 > 120 || repeats(e)) return 0;
    secondary_alu(p,e,dst);
    return 1;
}

/* Split a chain of two equal operations, or a scaled sum, into uniform
 * arithmetic that runs once and one operation per vertex. */
static int vertex_chain(Pairs *p, Channels v, Expression *e) {
    Channels side[2],inner[2];
    Expression u = {0};
    Term input = {0}, other;
    char kind = read_node(p,v,side,side+1);
    if (kind != '*' && kind != '+') return 0;
    for (unsigned i = 0; i < 2 && !u.op; ++i) {
        Channels x = side[i], y = side[1-i];
        char below = read_node(p,x,inner,inner+1);
        if (!below) continue;
        if (read_term(p,y,&input) && input.form != 'k' && input.bank == PA) {
            /* (a * b) * input is evaluated as (b * a) * input. */
            if (!read_expression(p,x,&u) || (u.op != '*' && u.op != '+') || uses_bank(&u,PA) || u.a.negative) return 0;
            if (u.op == kind && is_vector(&u.a) && is_vector(&u.b)) swap_terms(&u.a,&u.b);
        } else if (below == kind && read_term(p,y,&u.a)) {
            /* (input * a) * b is evaluated as (b * a) * input. */
            if (!read_term(p,inner[0],&input) || !read_term(p,inner[1],&other)) return 0;
            if (input.form == 'k' || input.bank != PA) swap_terms(&input,&other);
            u.op = kind;
            u.b = other;
            if (is_vector(&u.a) && !is_vector(&u.b)) swap_terms(&u.a,&u.b);
        }
    }
    if (!u.op || input.form == 'k' || input.bank != PA || uses_bank(&u,PA) || (!is_vector(&u.a) && !is_vector(&u.b)) ||
        !fixed_swizzle(&u.a) || !fixed_swizzle(&u.b) || !fixed_swizzle(&input)) return 0;
    place_constant(p,&u.a);
    place_constant(p,&u.b);
    *e = (Expression){kind,{0},input,{0}};
    unsigned dst[2];
    if (!uniform_result(p,&u,0,dst)) return 0;
    e->a.form = 'v';
    e->a.bank = SA;
    e->a.pair[0] = dst[0];
    e->a.pair[1] = dst[1];
    if (u.op != kind && is_vector(&input)) swap_terms(&e->a,&e->b);
    return 1;
}

/* A computed XY pair beside immediates overwrites PA0, which other outputs no
 * longer need. */
static int update_input(Pairs *p, Channels v, char *op) {
    Expression e;
    Channels pair = {{v.lane[0],v.lane[1],v.lane[0],v.lane[1]}};
    if (!p->spare_input || !read_expression(p,pair,&e) || e.op == '=' || !uses_bank(&e,PA)) return 0;
    for (unsigned i = 2; i < 4; ++i) if (v.lane[i].bank == PA && v.lane[i].word < 2) return 0;
    if (e.op == 'm') {
        if (e.a.bank != PA) swap_terms(&e.a,&e.b);
        if (e.a.negative) { e.a.negative = 0; e.b.negative = 1; }
        if (e.a.bank != PA || !is_vector(&e.a) || uses_bank(&(Expression){'*',e.b,e.c,{0}},PA)) return 0;
    } else {
        if (!is_vector(&e.a) || !is_vector(&e.b)) return 0;
        if (e.a.bank == PA && e.b.bank == SA) {
            if (e.a.negative) return 0;
            swap_terms(&e.a,&e.b);
        }
    }
    place_constant(p,&e.c);
    place_constant(p,&e.b);
    Term *terms[] = {&e.a,&e.b,&e.c};
    for (unsigned i = 0; i < 3; ++i) {
        Term *t = terms[i];
        if (t->form != 'w') continue;
        if (!halves_fit(t) || (t->select&7) == (t->select>>3&7)) return 0;
        t->form = 'v';
        t->pair[0] = t->pair[1] = t->pair[0]+(t->select&7)/2;
    }
    Source dst = {PA,0,0,0};
    primary_word(p,e.op == 'm' ? encode_mad(dst,term_source(&e.a,0,0),term_source(&e.b,0,0),term_source(&e.c,0,0)) :
                                 alu_half(e.op,dst,&e,0,0));
    *op = e.op;
    return 1;
}

static int schedule_output(Pairs *p, Channels v, unsigned output) {
    Expression e;
    int copied = 0;
    if (!read_expression(p,v,&e)) {
        char op = 0;
        uint32_t bits;
        if (vertex_chain(p,v,&e)) {
            for (unsigned half = 0; half < 2; ++half)
                primary_word(p,alu_half(e.op,(Source){OUTPUT,output+half,0,0},&e,half,0));
            return p->arithmetic = 1;
        }
        if (v.lane[0].bank != TEMP || v.lane[1].bank != TEMP || !constant_lane(p,v.lane[3],&bits)) return copy_vector(p,v,output);
        if (!update_input(p,v,&op) || (op != 'm' && !constant_lane(p,v.lane[2],&bits))) return 0;
        v.lane[0] = (Reg){PA,0};
        v.lane[1] = (Reg){PA,1};
        e.op = '=';
        /* The updated pair acts as one vector with any later input lane. */
        if (v.lane[2].bank == PA && v.lane[2].word != 2) return 0;
        if (!read_lanes(p,v,&e.a)) return 0;
    }
    if (e.op == '=') {
        if (e.a.form == 'k') return copy_constants(p,v,output);
        if (!(copied = copy_product(&e))) {
            Channels copy;
            for (unsigned i = 0; i < 4; ++i) copy.lane[i] = term_lane(&e.a,i);
            return copy_vector(p,copy,output);
        }
    }
    place_constant(p,&e.c);
    place_constant(p,&e.b);
    if (e.op != 'm' && !uses_bank(&e,SA) && !uses_bank(&e,PA)) return 0;
    int order = order_operands(&e);
    if (!order) return 0;
    if (order < 0 && ((e.op == 'm' ? e.a : e.b).bank != PA || !internal_operand(p,&e,0))) return 0;
    if (order > 0 && !uses_bank(&e,PA)) {
        unsigned dst[2];
        if (!uniform_result(p,&e,copied,dst)) return 0;
        for (unsigned i = 0; i < 2; ++i) {
            unsigned half = i^(unsigned)copied; /* copies leave in reverse */
            primary_word(p,encode_move((Source){OUTPUT,output+half,0,0},MASK_XY,pair_of(SA,dst[half]),0));
        }
        return 1;
    }
    p->arithmetic = !repeats(&e);
    if (e.op == 'm' && e.a.bank == SA && e.b.bank != PA) {
        /* The product has no input, so only the addition is per vertex. */
        Expression product = {'*',e.a,e.b,{0}};
        unsigned dst[2];
        if (e.b.negative || e.c.negative || !uniform_result(p,&product,0,dst)) return 0;
        e.op = '+';
        e.a = e.c;
        e.b = (Term){0};
        e.b.form = 'v';
        e.b.bank = SA;
        e.b.pair[0] = dst[0];
        e.b.pair[1] = dst[1];
        for (unsigned half = 0; half < 2; ++half)
            primary_word(p,alu_half('+',(Source){OUTPUT,output+half,0,0},&e,half,0));
        return 1;
    }
    if (e.op == 'm') {
        if (e.a.bank == SA) {
            int negative = e.b.negative;
            swap_terms(&e.a,&e.b);
            e.a.negative = 0;
            e.b.negative = negative;
        }
        if (e.b.bank == PA && is_vector(&e.b)) return 0; /* VMAD4 form */
    }
    for (unsigned half = 0; half < 2; ++half) {
        Source dst = {OUTPUT,output+half,0,0};
        if (half && repeats(&e)) primary_word(p,encode_move(dst,MASK_XY,pair_of(OUTPUT,output),0));
        else if (e.op == 'm') {
            Source a = term_source(&e.a,half,0);
            if (a.bank == TEMP && half) a.lanes = LANES_ZWXY;
            primary_word(p,encode_mad(dst,a,term_source(&e.b,half,0),term_source(&e.c,half,0)));
        } else primary_word(p,alu_half(e.op,dst,&e,half,0));
    }
    return 1;
}

/* Conversion follows the SDK literal table: round to nearest even. */
static uint32_t half_bits(uint32_t bits) {
    uint32_t sign = bits>>16&0x8000u, magnitude = bits&0x7fffffffu;
    if (magnitude >= 0x47800000u) return ~0u; /* Needs the F32 form. */
    if (magnitude < 0x38800000u) {
        if (magnitude < 0x33000000u) return sign;
        unsigned shift = 126-(magnitude>>23);
        uint32_t mantissa = (magnitude&0x7fffffu) | 0x800000u;
        uint32_t half = mantissa>>shift, rest = mantissa&((1u<<shift)-1), middle = 1u<<(shift-1);
        return sign | (half+(rest > middle || (rest == middle && (half&1))));
    }
    uint32_t half = (magnitude-0x38000000u)>>13, rest = magnitude&0x1fffu;
    half += rest > 0x1000u || (rest == 0x1000u && (half&1));
    return half >= 0x7c00u ? ~0u : sign | half;
}

static int constant_color(Pairs *p, Channels v) {
    uint32_t bits[4], half[4];
    for (unsigned i = 0; i < 4; ++i) {
        if (!constant_lane(p,v.lane[i],bits+i)) return 0;
        half[i] = half_bits(bits[i]);
        if (half[i] == ~0u) return 0;
    }
    if (half[0] == half[1] && half[0] == half[2] && half[0] == half[3]) {
        GxpOperand slot = {0};
        slot.bank = GXP_BANK_CONSTANT;
        slot.format = GXP_FMT_F16;
        for (unsigned i = 0; i < 200; ++i) {
            float value;
            slot.value = i/4;
            if (!gxp_constant(&slot,i&3,&value) || half_bits(bits_of(value)) != half[0]) continue;
            primary_word(p,encode_half_move((Source){CONSTANT,i/4,i&3,0}));
            return 1;
        }
        primary_word(p,encode_half_move((Source){SA,pool_literal(p,half[0] | half[0]<<16)/2,LANES_XYXY,0}));
        return 1;
    }
    unsigned x = pool_literal(p,half[0] | half[1]<<16), y = pool_literal(p,half[2] | half[3]<<16);
    primary_word(p,encode_half_move((Source){SA,x/2,x == y ? LANES_XYXY : LANES_XYZW,0}));
    return 1;
}

static uint64_t color_pack(unsigned bank, unsigned low, unsigned high, const unsigned lanes[4]) {
    Source zero = {IMMEDIATE,0,0,0};
    return encode_pack(1,(Source){PA,0,0,0},15,pair_of(bank,low),low == high ? zero : pair_of(bank,high),lanes);
}

static int swizzled_color(Pairs *p, Channels v, unsigned bank) {
    unsigned low = v.lane[0].word/2, high = low, lanes[4];
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t bits;
        if (v.lane[i].bank != bank || constant_lane(p,v.lane[i],&bits)) return 0;
        unsigned pair = v.lane[i].word/2;
        if (pair < low) low = pair;
        if (pair > high) high = pair;
    }
    for (unsigned i = 0; i < 4; ++i) {
        unsigned pair = v.lane[i].word/2;
        if (pair != low && pair != high) return 0;
        lanes[i] = (v.lane[i].word&1)+2*(pair != low);
    }
    primary_word(p,color_pack(bank,low,high,lanes));
    return 1;
}

static int schedule_uniform_color(Pairs *p, Channels v) {
    static const unsigned identity[4] = {0,1,2,3};
    Expression e;
    if (constant_color(p,v) || swizzled_color(p,v,SA)) return 1;
    if (!read_expression(p,v,&e) || uses_bank(&e,PA)) return 0;
    if (e.op == '=' && !copy_product(&e)) {
        Channels copy;
        if (e.a.form == 'k') return 0;
        for (unsigned i = 0; i < 4; ++i) copy.lane[i] = term_lane(&e.a,i);
        return swizzled_color(p,copy,SA);
    }
    int copied = e.op == '*' && e.b.form == 'k' && e.b.bits == 0x3f800000u;
    place_constant(p,&e.c);
    place_constant(p,&e.b);
    int order = order_operands(&e);
    if (!order || (order < 0 && !internal_operand(p,&e,1))) return 0;
    /* The pack needs two consecutive result pairs. Each may replace an
     * input after its last read. A copy never overlaps its input. */
    unsigned first = 0;
    while ((!repeats(&e) && reads_uniform(&e,1,first)) || (copied && (reads_uniform(&e,0,first) ||
           reads_uniform(&e,0,first+1) || reads_uniform(&e,1,first+1)))) ++first;
    if (2*first+4 > 120) return 0;
    secondary_alu(p,&e,(unsigned[2]){first,first+1});
    primary_word(p,color_pack(SA,first,first+1,identity));
    return 1;
}

/* Match rows of dot(matrix[row], position), as emitted for mul(m, v). The
 * position is a whole input vector, its first three lanes and one, or any XY
 * pair with immediates. */
typedef struct {
    unsigned matrix, input, width, select;
    Reg x,y;
} Transform;

static int read_transform(const Pairs *p, Channels v, Transform *t) {
    const ScalarOp *terms[4][4];
    for (unsigned row = 0; row < 4; ++row) {
        Reg sum = v.lane[row];
        for (unsigned col = 4; col-- > 0;) {
            Reg product = sum;
            if (sum.bank != TEMP) return 0;
            if (col) {
                const ScalarOp *add = p->ops+sum.word;
                if (add->kind != '+') return 0;
                product = add->b;
                sum = add->a;
            }
            if (product.bank != TEMP) return 0;
            terms[row][col] = p->ops+product.word;
            if (terms[row][col]->kind != '*' || terms[row][col]->b.bank != SA) return 0;
        }
    }
    uint32_t bits;
    t->matrix = terms[0][0]->b.word;
    t->x = terms[0][0]->a;
    t->y = terms[0][1]->a;
    t->input = t->x.word;
    t->width = 4;
    t->select = SELECT(SEL_X,SEL_Y,0,0);
    while (t->width > 2 && constant_lane(p,terms[0][t->width-1]->a,&bits)) {
        int lane = immediate_selector(bits);
        if (lane < 0) return 0;
        t->select |= (unsigned)lane<<(3*--t->width);
    }
    if ((t->matrix&1) || (t->width > 2 && (t->x.bank != PA || (t->input&1))) ||
        (t->width == 3 && t->select>>9 != SEL_1)) return 0;
    for (unsigned row = 0; row < 4; ++row) for (unsigned col = 0; col < 4; ++col) {
        const ScalarOp *op = terms[row][col];
        if (op->b.word != t->matrix+4*row+col) return 0;
        if (col >= t->width) {
            uint32_t first;
            if (!constant_lane(p,op->a,&bits) || !constant_lane(p,terms[0][col]->a,&first) || bits != first) return 0;
        } else if (t->width == 2) {
            if (!same_source(op->a,terms[0][col]->a)) return 0;
        } else if (op->a.bank != PA || op->a.word != t->input+col) return 0;
    }
    return 1;
}

static int emit_transform(Pairs *p, const Transform *t, int label) {
    unsigned matrix = t->matrix, input = t->input, index = 0;
    if (t->width == 2 && t->x.bank == TEMP) {
        char op;
        if (!update_input(p,(Channels){{t->x,t->y,{SA,0},{SA,0}}},&op)) return 0;
        input = 0;
        index = 1;
    } else if (t->width == 2 && (t->x.bank != PA || (t->input&1) || !adjacent(t->x,t->y))) return 0;
    uint64_t *protect = p->primary_count && !label ? p->primary+p->primary_count-1 : NULL;
    if (protect) hold_next(protect);
    else primary_word(p,NOP_NOSCHED);
    if (t->width == 2) {
        static const unsigned identity[4] = {0,1,2,3};
        for (unsigned row = 0; row < 4; ++row) {
            primary_word(p,encode_pack(0,pair_of(TEMP,INTERNAL+index),15,pair_of(SA,matrix/2+2*row),
                                       pair_of(SA,matrix/2+2*row+1),identity));
            primary_word(p,encode_row_dot((Reg){OUTPUT,row},input/2,t->select,index,row == 3));
        }
        return 1;
    }
    unsigned lanes[4] = {0,1,2,t->width == 3 ? 0 : 3};
    primary_word(p,encode_pack(0,pair_of(TEMP,INTERNAL),(1u<<t->width)-1,
                               pair_of(PA,input/2),pair_of(PA,input/2+1),lanes));
    /* VDP4 o0, matrix, i0 repeat 3, with xyz1 for a three-lane position. */
    primary_word(p,(t->width == 3 ? UINT64_C(0x18903081c03da200) : UINT64_C(0x18903081c011a200)) | matrix/2);
    return 1;
}

typedef struct {
    unsigned word, width;
    Channels value;
} Output;

/* An unswizzled copy from one bank, starting on a pair. */
static int plain_copy(const Pairs *p, const Output *o) {
    const Reg *r = o->value.lane;
    if (r[0].bank == SA && r[0].word+o->width > p->im->uniforms) return 0; /* Literals of the unscheduled code. */
    if ((o->word&1) || (r[0].word&1) || (r[0].bank != PA && r[0].bank != SA)) return 0;
    for (unsigned i = 1; i < o->width; ++i) if (!adjacent(r[i-1],r[i])) return 0;
    return 1;
}

typedef struct {
    unsigned dst, bank, src;
} PairCopy;

/* Select how source 1 moves, unless the last setting still serves. A single
 * move ignores the spacing, but not a nonzero first offset. */
static void set_step(Pairs *p, uint64_t *step, uint64_t wanted, unsigned moves) {
    int single = moves == 1 && (!(*step>>33&1) || !(*step>>8&3));
    if (*step == wanted || single) return;
    primary_word(p,wanted);
    *step = wanted;
}

/* Emit one repeated move for as many copies as the SDK would merge. Sources
 * may be adjacent, evenly spaced, or within four pairs of each other. */
static unsigned merge_copies(Pairs *p, const PairCopy *copy, unsigned count, uint64_t *step) {
    unsigned run = 1, spaced = 1, near = 1, low = copy->src, high = low, limit = 1;
    while (limit < count && limit < 4 && copy[limit].dst == copy->dst+limit && copy[limit].bank == copy->bank) ++limit;
    while (run < limit && copy[run].src == copy->src+run) ++run;
    while (spaced < limit && copy[spaced].src-copy[spaced-1].src == copy[1].src-copy->src) ++spaced;
    for (; near < limit; ++near) {
        unsigned src = copy[near].src, l = src < low ? src : low, h = src > high ? src : high;
        if (h-l > 3) break;
        low = l;
        high = h;
    }
    Source dst = {OUTPUT,copy->dst,0,0};
    if (run >= near && (run > 1 || spaced == 1)) {
        set_step(p,step,encode_step(1,0),run);
        primary_word(p,encode_move(dst,MASK_XY,pair_of(copy->bank,copy->src),run-1));
        return run;
    }
    if (near > spaced) {
        unsigned offsets = 0;
        for (unsigned i = 0; i < near; ++i) offsets |= (copy[i].src-low)<<(2*i);
        set_step(p,step,encode_step(offsets,1),near);
        primary_word(p,encode_move(dst,MASK_XY,pair_of(copy->bank,low),near-1));
        return near;
    }
    set_step(p,step,encode_step(copy[1].src-copy->src,0),spaced);
    primary_word(p,encode_move(dst,MASK_XY,pair_of(copy->bank,copy->src),spaced-1));
    return spaced;
}

/* Copies precede arithmetic. */
static void emit_copies(Pairs *p, const Output *outputs, unsigned count) {
    PairCopy copy[2*(MAX_VARYINGS+1)];
    unsigned total = 0;
    for (unsigned i = 0; i < count; ++i) {
        const Output *o = outputs+i;
        if (!plain_copy(p,o)) continue;
        for (unsigned k = 0; k < o->width/2; ++k)
            copy[total++] = (PairCopy){o->word/2+k,o->value.lane[0].bank,o->value.lane[0].word/2+k};
    }
    uint64_t step = encode_step(1,0);
    for (unsigned i = 0; i < total;) i += merge_copies(p,copy+i,total-i,&step);
    set_step(p,&step,encode_step(1,0),1);
}

/* The third lane of a float3 output follows as an integer move. */
static void emit_odd_copies(Pairs *p, const Output *outputs, unsigned count) {
    for (unsigned i = 0; i < count; ++i) {
        const Output *o = outputs+i;
        if ((o->width&1) && plain_copy(p,o))
            primary_word(p,encode_word_move((Reg){OUTPUT,o->word+o->width-1},o->value.lane[o->width-1]));
    }
}

/* Find the input lanes that can reach an output. */
static uint64_t live_inputs(const Pairs *p, const Output *outputs, unsigned count) {
    const ScalarOp *ops = p->ops;
    unsigned char live[MAX_TRACE] = {0};
    uint64_t mask = 0;
    for (unsigned i = 0; i < count; ++i) for (unsigned j = 0; j < outputs[i].width; ++j) {
        Reg r = outputs[i].value.lane[j];
        if (r.bank == TEMP) live[r.word] = 1;
        else if (r.bank == PA) mask |= UINT64_C(1)<<r.word;
    }
    for (unsigned i = MAX_TRACE; i-- > 1;) {
        if (!live[i] || ops[i].kind == 'c') continue;
        const Reg src[] = {ops[i].a,ops[i].b};
        for (unsigned k = 0; k < 2; ++k) {
            if (src[k].bank == TEMP) live[src[k].word] = 1;
            else if (src[k].bank == PA) mask |= UINT64_C(1)<<src[k].word;
        }
    }
    return mask;
}

static int schedule_vertex(Pairs *p, const Output *outputs, unsigned count) {
    unsigned copies = 0, rest = 0;
    Transform t;
    p->several = count > 1;
    int transform = read_transform(p,outputs[0].value,&t);
    p->spare_input = 1;
    for (unsigned i = 0; i < count; ++i) {
        if (plain_copy(p,outputs+i)) ++copies;
        else if (i && (live_inputs(p,outputs+i,1)&3)) p->spare_input = 0;
    }
    rest = count-copies-(transform != 0);
    emit_copies(p,outputs,count);
    emit_odd_copies(p,outputs,count);
    p->arithmetic = p->primary_count && p->primary[p->primary_count-1]>>52 == 0xfa1;
    if (transform) {
        if (rest > 1) return 0;
        unsigned before = p->primary_count;
        for (unsigned i = 1; i < count; ++i) {
            if (plain_copy(p,outputs+i)) continue;
            if (outputs[i].width != 4 || (outputs[i].word&1) || !schedule_output(p,outputs[i].value,outputs[i].word/2) ||
                p->primary_count != before+2) return 0;
        }
        /* The transform fills the slot between the halves of the other output. */
        uint64_t last = 0;
        if (rest) last = p->primary[--p->primary_count];
        if (!emit_transform(p,&t,0)) return 0;
        if (rest) primary_word(p,last);
        else p->arithmetic = 0;
        return 1;
    }
    for (unsigned i = 0; i < count; ++i) {
        if (plain_copy(p,outputs+i)) continue;
        if (outputs[i].width != 4 || (outputs[i].word&1) ||
            !schedule_output(p,outputs[i].value,outputs[i].word/2)) return 0;
        p->spare_input = 0;
    }
    return 1;
}
