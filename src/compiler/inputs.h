/* Schedules for fragment colors that read varyings or a texture sample.
 *
 * Operands are loaded into i0..i2 as F32 vectors and combined by one F16
 * instruction. A sample that only meets constants or itself stays in half
 * precision and needs no load. The rules follow SDK output for generated
 * expressions, see tests/pairs.py.
 *
 *   - Loads keep operand order, but the sample is always loaded last.
 *   - Only the first ALU source has free lane selectors. A second source is
 *     limited to the selections in second_lanes.
 *   - A vector of which only XY is read is loaded as one pair. */

static int is_sample(const Pairs *p, const Term *t) {
    unsigned first = p->im->sample_word/2;
    return p->im->query && t->form && t->form != 'k' && t->bank == PA &&
           t->pair[0] >= first && t->pair[0] < first+2;
}

/* The naive code has a lone coordinate after the sample, while the SDK puts
 * every varying in front of it. Unread varyings take no registers. */
static unsigned input_pair(const Pairs *p, unsigned pair) {
    const Image *im = p->im;
    unsigned first = im->sample_word/2;
    if (!im->query) return pair;
    if (pair < first || pair >= first+2) return im->input_count ? pair : pair-2;
    return pair-first+(im->input_count ? (im->inputs[0].width+1)/2 : im->iterator);
}

/* Encoded lane selection for a second source, or -1. */
static int second_lanes(unsigned select) {
    static const unsigned short table[16] = {
        SELECT(0,0,0,0),SELECT(1,1,1,1),SELECT(2,2,2,2),SELECT(3,3,3,3),
        SELECT(0,1,2,3),SELECT(1,2,3,3),SELECT(0,1,2,2),SELECT(0,0,1,2),
        SELECT(0,1,0,1),SELECT(0,1,3,2),SELECT(2,0,1,3),SELECT(2,3,2,3),
        SELECT(1,2,0,2),SELECT(0,0,1,1),SELECT(0,2,3,3),SELECT(0,1,2,SEL_1)
    };
    for (int i = 0; i < 16; ++i) if (table[i] == select) return i;
    return -1;
}

static unsigned term_select(const Term *t) {
    unsigned c = t->component;
    return t->form == 's' ? SELECT(c,c,c,c) : t->form == 'w' ? t->select : IDENTITY;
}

/* A replicated register is named after its component in the source vector,
 * while literals and hardware constants use their physical lane. */
static void name_component(const Pairs *p, Term *t) {
    if (t->form == 's' && (t->bank == CONSTANT || (t->bank == SA && 2*t->pair[0] >= p->im->uniforms)))
        t->component = t->lane;
}

static unsigned lanes_read(unsigned select) {
    unsigned mask = 0;
    for (unsigned i = 0; i < 4; ++i) {
        unsigned lane = select>>(3*i)&7;
        if (lane < 4) mask |= 1u<<lane;
    }
    return mask;
}

/* One internal register, holding lanes of a single vector or constant. */
typedef struct {
    unsigned bank, pair, mask;
    unsigned select; /* lanes moved by the load itself */
    int literal;
} Load;

typedef struct {
    Load load[3];
    unsigned count, slot[3];
} Loads;

static Load load_of(const Pairs *p, const Term *t, int moved) {
    Load l = {t->bank,t->pair[0],lanes_read(term_select(t)),IDENTITY,0};
    l.literal = t->form == 's' && (t->bank == CONSTANT || (t->bank == SA && 2*t->pair[0] >= p->im->uniforms));
    if (t->form == 's' && !l.literal) l.pair = t->pair[0]-t->component/2;
    if (moved && t->form == 'w') {
        l.select = t->select;
        l.mask = 15;
    }
    return l;
}

/* Reserve registers in load order. Operands from one vector share a load. */
static int reserve_load(Pairs *p, Loads *loads, unsigned operand, const Term *t, int moved) {
    Load l = load_of(p,t,moved);
    unsigned i = 0;
    for (; i < loads->count; ++i) {
        Load *old = loads->load+i;
        if (old->bank == l.bank && old->pair == l.pair && old->select == l.select && old->literal == l.literal) {
            old->mask |= l.mask;
            break;
        }
    }
    if (i == 3) return 0;
    if (i == loads->count) loads->load[loads->count++] = l;
    loads->slot[operand] = i;
    return 1;
}

static uint64_t load_word(const Pairs *p, const Load *l, unsigned slot, int last) {
    Source d = {TEMP,INTERNAL+slot,0,0};
    unsigned lanes[4], used = lanes_read(l->select), pair = l->pair, mask = l->mask;
    if (l->bank == PA) pair = input_pair(p,pair);
    for (unsigned i = 0; i < 4; ++i) lanes[i] = l->select>>(3*i)&7;
    if (l->select != IDENTITY && !(used&12) && second_lanes(l->select) >= 0)
        return encode_move(d,15,(Source){l->bank,pair,(unsigned)second_lanes(l->select),0},0) |
               (last ? 0 : UINT64_C(1)<<43);
    if (l->literal || !(mask&(mask-1)) || (mask&~3u) == 0) {
        Source s = {l->bank,pair,LANES_XYZW,0};
        if (!(mask&(mask-1))) {
            unsigned lane = mask == 1 ? 0 : mask == 2 ? 1 : mask == 4 ? 2 : 3;
            s.lanes = lane&1;
            if (!l->literal) s.pair += lane/2;
        }
        return encode_move(d,mask,s,0) | (last ? 0 : UINT64_C(1)<<43);
    }
    if (mask == 7) lanes[3] = 0;
    else mask = 15;
    return encode_pack(0,d,mask,pair_of(l->bank,pair),pair_of(l->bank,pair+1),lanes) |
           (last ? 0 : UINT64_C(1)<<54);
}

static Source loaded_source(const Loads *loads, unsigned operand, const Term *t) {
    const Load *l = loads->load+loads->slot[operand];
    int lanes = l->select != IDENTITY ? LANES_XYZW : second_lanes(term_select(t));
    return (Source){TEMP,INTERNAL+loads->slot[operand],(unsigned)lanes,t->negative};
}

static void emit_loads(Pairs *p, const Loads *loads) {
    for (unsigned i = 0; i < loads->count; ++i)
        primary_word(p,load_word(p,loads->load+i,i,i+1 == loads->count));
}

static int input_mad(Pairs *p, Expression *e) {
    Term *terms[3] = {&e->a,&e->b,&e->c};
    int constant[3];
    for (unsigned i = 0; i < 3; ++i) {
        constant[i] = terms[i]->form == 'k';
        /* The SDK reorders uniform lanes in the secondary program instead. */
        if (terms[i]->form == 'w' && (terms[i]->bank != PA || has_immediate(terms[i]->select))) return 0;
    }
    if (constant[1] && constant[2] && p->im->query) return 0;
    place_constant(p,&e->c);
    place_constant(p,&e->b);
    for (unsigned i = 0; i < 3; ++i) name_component(p,terms[i]);
    Loads loads = {0};
    /* Varyings, uniforms, the sample, then constants. */
    for (unsigned pass = 0; pass < (p->im->query ? 4u : 2u); ++pass) for (unsigned k = 0; k < 3; ++k) {
        unsigned i = constant[1] && constant[2] && k ? 3-k : k; /* the addend first */
        unsigned group = constant[i] ? 3 : is_sample(p,terms[i]) ? 2 : terms[i]->bank == PA ? 0 : 1;
        if (!p->im->query) group = constant[i] && !(constant[1] && constant[2]);
        if (group == pass && !reserve_load(p,&loads,i,terms[i],1)) return 0;
    }
    primary_word(p,NOP_NOSCHED);
    emit_loads(p,&loads);
    primary_word(p,encode_half_mad(loaded_source(&loads,0,&e->a),loaded_source(&loads,1,&e->b),
                                   loaded_source(&loads,2,&e->c)));
    return 1;
}

static int input_alu(Pairs *p, Expression *e) {
    int constant = e->b.form == 'k', moved = 0;
    place_constant(p,&e->b);
    name_component(p,&e->a);
    name_component(p,&e->b);
    if (second_lanes(term_select(&e->b)) < 0) {
        if (e->b.form == 'w' && has_immediate(e->b.select)) return 0;
        if (e->a.negative) moved = 1;
        else if (second_lanes(term_select(&e->a)) >= 0) swap_terms(&e->a,&e->b);
        else return 0;
    } else if (!e->a.negative && e->a.form == 'w' && e->b.form == 'v' &&
               second_lanes(e->a.select) >= 0) swap_terms(&e->a,&e->b);
    Loads loads = {0};
    int late = is_sample(p,&e->a) || moved;
    if (is_sample(p,&e->a) && constant) return 0;
    if (late && !reserve_load(p,&loads,1,&e->b,moved)) return 0;
    if (!reserve_load(p,&loads,0,&e->a,0)) return 0;
    if (!late && !reserve_load(p,&loads,1,&e->b,0)) return 0;
    primary_word(p,NOP_NOSCHED);
    emit_loads(p,&loads);
    Source a = {TEMP,INTERNAL+loads.slot[0],0,e->a.negative};
    primary_word(p,encode_half_alu(e->op,a,term_select(&e->a),loaded_source(&loads,1,&e->b)));
    return 1;
}

/* F16 literals are stored as a replicated pair in one SA word. */
static Source half_constant(Pairs *p, const Term *t) {
    uint32_t half = half_bits(t->bits);
    if (t->bits == 0x3f800000u) return (Source){CONSTANT,15,LANES_YYYY,t->negative};
    if (half == ~0u) p->failed = 1;
    unsigned word = pool_literal(p,(half&0xffffu) | half<<16);
    return (Source){SA,word/2,2*(word&1),t->negative};
}

static Source half_sample(const Term *t) {
    int lanes = second_lanes(term_select(t));
    return (Source){PA,0,lanes < 0 ? 0u : (unsigned)lanes,t->negative};
}

static int half_alu(Pairs *p, const Expression *e) {
    Source a = half_sample(&e->a), b = e->b.form == 'k' ? half_constant(p,&e->b) : half_sample(&e->b);
    unsigned select = term_select(&e->a);
    if (e->b.form != 'k' && second_lanes(term_select(&e->b)) < 0) return 0;
    if (e->b.form == 'k' && !a.negative && second_lanes(select) >= 0) {
        Source t = a;
        a = b;
        b = t;
        select = SELECT(a.lanes,a.lanes,a.lanes,a.lanes);
    }
    primary_word(p,encode_half_alu(e->op,a,select,b));
    return 1;
}

static int half_copy(Pairs *p, const Term *t) {
    unsigned select = term_select(t);
    int lanes = second_lanes(select);
    if (t->negative || has_immediate(select)) {
        Expression e = {'*',*t,{0},{0}};
        e.b.form = 'k';
        e.b.bits = 0x3f800000u;
        return half_alu(p,&e);
    }
    p->arithmetic = 0;
    if (select == IDENTITY) return 1; /* the query wrote PA0 */
    primary_word(p,lanes >= 0 ? encode_half_move((Source){PA,0,(unsigned)lanes,0}) : encode_half_pack(select));
    return 1;
}

/* A product of the sample with a constant or itself stays F16. */
static int half_operands(const Pairs *p, const Expression *e) {
    if (!is_sample(p,&e->a)) return 0;
    return e->op == '=' || e->b.form == 'k' || is_sample(p,&e->b);
}

static int half_mad(Pairs *p, Expression *e) {
    if (term_select(&e->a) != IDENTITY || (e->b.form != 'k' && term_select(&e->b) != IDENTITY)) return 0;
    Source a = half_sample(&e->a), b, c;
    if (e->c.form == 'k') c = half_constant(p,&e->c);
    else if (is_sample(p,&e->c)) {
        c = half_sample(&e->c);
        if (term_select(&e->c) != IDENTITY) return 0;
    } else {
        Loads loads = {0};
        if (e->c.form == 'w' || !reserve_load(p,&loads,0,&e->c,0)) return 0;
        primary_word(p,NOP_NOSCHED);
        emit_loads(p,&loads);
        c = loaded_source(&loads,0,&e->c);
    }
    b = e->b.form == 'k' ? half_constant(p,&e->b) : half_sample(&e->b);
    primary_word(p,encode_half_mad(a,b,c));
    return 1;
}

/* A product or sum of uniforms runs once in the secondary program. */
static int fold_uniforms(Pairs *p, Channels v, Expression *e) {
    Channels left,right,inner[2];
    Expression u;
    Term input;
    char kind = read_node(p,v,&left,&right), below;
    if (kind != '*') return 0;
    int first = 0; /* the folded operand precedes the input */
    if ((below = read_node(p,left,inner,inner+1)) == '*' && read_term(p,inner[0],&input) && input.bank == PA &&
        is_vector(&input)) {
        /* (input * a) * b is evaluated as (b * a) * input. */
        u = (Expression){'*',{0},{0},{0}};
        if (!read_term(p,right,&u.a) || !read_term(p,inner[1],&u.b)) return 0;
        first = 1;
    } else {
        if (!read_term(p,left,&input)) {
            Channels t = left;
            left = right;
            right = t;
            if (!read_term(p,left,&input)) return 0;
        }
        if (input.form == 'k' || input.bank != PA || !read_expression(p,right,&u) || (u.op != '+' && u.op != '*')) return 0;
    }
    const Term *terms[] = {&u.a,&u.b};
    for (unsigned i = 0; i < 2; ++i)
        if (terms[i]->form == 'w' || (terms[i]->form != 'k' && terms[i]->bank != SA)) return 0;
    if (u.a.form != 'v' && u.b.form != 'v') return 0;
    if (u.a.form == 'k') { if (u.b.form == 'k') return 0; place_constant(p,&u.a); }
    place_constant(p,&u.b);
    unsigned pair = 0;
    while (reads_uniform(&u,1,pair)) ++pair;
    secondary_alu(p,&u,(unsigned[2]){pair,pair+1});
    *e = (Expression){'*',input,{0},{0}};
    e->b.form = 'v';
    e->b.bank = SA;
    e->b.pair[0] = pair;
    e->b.pair[1] = pair+1;
    if (first) swap_terms(&e->a,&e->b);
    return !p->failed;
}

static int schedule_inputs(Pairs *p, Channels v) {
    static const unsigned identity[4] = {0,1,2,3};
    static const Source zero = {IMMEDIATE,0,0,0}, one = {CONSTANT,1,LANES_YYYY,0};
    Expression e;
    int folded = 0;
    if (!read_expression(p,v,&e)) {
        if (!fold_uniforms(p,v,&e)) return 0;
        folded = 1;
    }
    p->arithmetic = 1;
    /* The sample comes first unless a negated or folded operand does. */
    if (!e.a.negative && !e.b.negative && e.op != '=' && !is_sample(p,&e.a) && is_sample(p,&e.b) && is_vector(&e.b) &&
        !folded) swap_terms(&e.a,&e.b);
    if (half_operands(p,&e)) {
        p->im->packed = 1;
        return e.op == '=' ? half_copy(p,&e.a) : e.op == 'm' ? half_mad(p,&e) : half_alu(p,&e);
    }
    if (e.op == 'm') return input_mad(p,&e);
    if (e.op != '=') return input_alu(p,&e);
    p->arithmetic = 0;
    if (e.a.bank != PA || e.a.form == 'k') return 0;
    if (!e.a.negative && swizzled_color(p,v,PA)) return !p->im->query;
    Source a = pair_of(PA,e.a.pair[0]);
    a.negative = e.a.negative;
    if (e.a.form == 's' || p->im->query) return 0;
    primary_word(p,NOP_NOSCHED);
    primary_word(p,encode_alu('*',(Source){TEMP,INTERNAL,0,0},15,a,term_select(&e.a),one));
    primary_word(p,encode_pack(1,(Source){PA,0,0,0},15,pair_of(TEMP,INTERNAL),zero,identity));
    return 1;
}

/* Keep the used prefix of each varying, as in the SDK's descriptors. */
static int trim_inputs(Image *im, uint64_t live) {
    unsigned word = 0;
    for (unsigned i = 0; i < im->input_count; ++i) {
        Varying *in = im->inputs+i;
        unsigned used = (unsigned)(live>>in->word)&(in->width > 2 ? 15u : 3u), width = used > 3 ? 4 : used > 1 ? 2 : used;
        if (width && in->semantic == SEMANTIC_COLOR) width = 4;
        if (!width || in->word != word) return 0;
        in->width = width;
        word += width;
        if ((im->query || i+1 < im->input_count) && (word&1)) return 0;
    }
    im->pa = word;
    return 1;
}

/* Fragment color from varyings, uniforms and at most one sample. */
static int schedule_varying_color(Pairs *p, Image *im, Channels v, uint64_t live) {
    if (im->query) {
        if (!(live>>im->sample_word&15)) return 0;
        if (im->input_count) im->input_count = (live&((1u<<im->sample_word)-1)) != 0;
        /* A single coordinate lane has its own iterator, see channels.h. */
        else if ((live>>4&3) != 0 && (live>>4&3) != 3) return 0;
        im->iterator = im->input_count || live>>4 != 0;
    } else if (!im->input_count && (live&3) != 3) return 0;
    if (im->input_count && !trim_inputs(im,live)) return 0;
    p->swizzles = 1;
    if (!schedule_inputs(p,v) || p->failed) return 0;
    if (!im->input_count) im->pa = im->iterator || !im->query ? 2 : 0;
    if (!im->query) im->flags = 0x181001;
    else {
        im->flags = im->pa ? 0x181801 : 0x180801;
        if (im->packed && im->pa) return 0;
        im->pa += im->packed ? 2 : 4;
        /* The parameter records whether the query returns halves. */
        if (im->packed) for (unsigned k = 0; k < im->num; ++k)
            if (im->params[k].flags == 0x10402u) im->params[k].flags = 0x20402u;
    }
    return 1;
}
