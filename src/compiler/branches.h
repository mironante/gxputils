/* Traces of the naive code, and schedules for programs with one or two
 * comparisons: predicated colors, secondary selects, loops over a vector or
 * scalar, and vertex positions that depend on a condition.
 *
 * tests/pairs.py records the covered families. Any other control flow keeps
 * the portable scalar code. */

typedef struct { Reg temp[120], output[52]; } Lanes;

typedef struct {
    ScalarOp ops[MAX_TRACE];
    unsigned count;
} Trace;

enum { STOP_FAILED = 0 };

static int is_test(uint64_t w) {
    return (w&~COMPARE_MASK) == SCALAR_TEST;
}

static int is_jump(uint64_t w) {
    return w>>32 == 0xf8000040u;
}

static unsigned jump_target(uint64_t w, unsigned pc) {
    unsigned offset = (unsigned)w&0xfffffu;
    return offset&0x80000u ? pc-(0x100000u-offset) : pc+offset;
}

/* Number the result of one instruction. A TEMP register then names the node
 * that produced its value, which hides moves and register reuse. */
static int trace_one(const Image *im, unsigned pc, Trace *t, Lanes *lanes) {
    ScalarOp q = {0};
    if (im->code[pc] == NOP_NOSCHED) return 1;
    if (t->count == MAX_TRACE || !scalar_op(&q,im->code[pc],pc,im->count) || !q.kind || !strchr("m+-*c",q.kind)) return 0;
    if (q.kind == 'c') q.a.word = (im->code[pc]>>15)&1 ? 0x3f800000u : 0;
    Reg *src[] = {&q.a,&q.b};
    for (unsigned k = 0; k < (q.kind == 'm' ? 1u : q.kind == 'c' ? 0u : 2u); ++k) {
        if (src[k]->bank != TEMP) continue;
        *src[k] = lanes->temp[src[k]->word];
        if (src[k]->bank == TEMP && !src[k]->word) return 0; /* undefined */
    }
    Reg result = q.a;
    if (q.kind != 'm') {
        t->ops[t->count] = q;
        result = (Reg){TEMP,t->count++};
    }
    if (((im->code[pc]>>32)&3) == OUTPUT) {
        if (q.dst >= 52) return 0;
        lanes->output[q.dst] = result;
    } else lanes->temp[q.dst] = result;
    return 1;
}

/* Follow forward jumps up to the end, a comparison or a loop's back edge. */
static unsigned trace_run(const Image *im, unsigned pc, Trace *t, Lanes *lanes, unsigned char *visited) {
    while (pc+1 < im->count) {
        uint64_t w = im->code[pc];
        if (is_test(w)) return pc;
        if (visited) visited[pc] = 1;
        if (is_jump(w)) {
            unsigned target = jump_target(w,pc);
            if (target <= pc) return pc;
            pc = target;
        } else if (!trace_one(im,pc++,t,lanes)) return STOP_FAILED;
    }
    return pc+1 == im->count ? pc : STOP_FAILED;
}

typedef struct {
    Reg a, b;
    uint64_t compare;
} Condition;

static Condition condition_at(const Image *im, unsigned pc, const Lanes *lanes) {
    return (Condition){lanes->temp[4],lanes->temp[6],im->code[pc]&COMPARE_MASK};
}

/* A comparison is evaluated as a difference. Its first source selects one
 * lane and its second is limited to that lane or X. */
typedef struct {
    Source a, b;
    unsigned lane;
    int add;
    uint64_t compare;
} Test;

static int test_operand(Pairs *p, Reg r, Source *s, unsigned *lane, unsigned *component) {
    uint32_t bits;
    *component = 0;
    if (constant_lane(p,r,&bits)) {
        GxpOperand slot = {0};
        slot.bank = GXP_BANK_CONSTANT;
        slot.format = GXP_FMT_F32;
        for (unsigned i = 0; i < 50; ++i) {
            float value;
            slot.value = i;
            if (!gxp_constant(&slot,0,&value) || bits_of(value) != bits) continue;
            *s = (Source){CONSTANT,i,0,0};
            *lane = 0;
            return 1;
        }
        unsigned word = pool_literal(p,bits);
        *s = (Source){SA,word/2,0,0};
        *lane = word&1;
        return !p->failed;
    }
    if (r.bank == TEMP) {
        /* The loop state lives in r0..r3. */
        if (p->ops[r.word].kind != 'p') return 0;
        r.word = p->ops[r.word].dst;
    }
    *component = r.word&3;
    *lane = r.word&1;
    *s = (Source){r.bank,r.word/2,0,0};
    return 1;
}

/* The operand in component X, or a constant, becomes the second source. */
static int plan_test(Pairs *p, Condition c, Test *t) {
    Source a, b;
    unsigned x, y, ca, cb;
    if (!test_operand(p,c.a,&a,&x,&ca) || !test_operand(p,c.b,&b,&y,&cb)) return 0;
    t->compare = c.compare;
    t->add = !ca && cb;
    t->a = t->add ? b : a;
    t->b = t->add ? a : b;
    t->lane = t->add ? y : x;
    t->a.negative = t->add;
    return t->a.bank != CONSTANT && !(t->add ? x : y);
}

/* VTST to p0. The program stays valid for whole quads if it branches. */
static uint64_t encode_test(const Test *t, int branch) {
    return UINT64_C(0x4888800100008000) | t->compare |
           (t->add ? UINT64_C(1)<<50 : 0x30000u) | (branch ? UINT64_C(1)<<53 : 0) |
           (t->lane ? UINT64_C(1)<<46 | UINT64_C(1)<<36 : 0) |
           first_bank(t->a.bank) | (t->a.pair<<7) | second_bank(t->b.bank) | t->b.pair;
}

/* VTSTMSK in the secondary program, all lanes of a pair. Its register fields
 * count i0..i2 from 124, as in VPCK. */
static uint64_t encode_mask(unsigned dst, Source a, Source b, int splat, int add, uint64_t compare, int protect) {
    if (a.bank == TEMP && a.pair >= INTERNAL) a.pair += 64;
    if (b.bank == TEMP && b.pair >= INTERNAL) b.pair += 64;
    return UINT64_C(0x7880800200108000) | compare |
           (add ? UINT64_C(1)<<50 : 0x30000u) | (splat ? UINT64_C(1)<<46 : 0) |
           (protect ? UINT64_C(1)<<54 : 0) | (dst<<21) |
           first_bank(a.bank) | (a.pair<<7) | second_bank(b.bank) | b.pair;
}

/* VMOVCU8: dst = mask != 0 ? a : b. */
static uint64_t encode_select(Source dst, unsigned mask, unsigned test, Source a, Source b) {
    return encode_move(dst,mask,a,0) | UINT64_C(0x8084)<<32 |
           (test<<12) | second_bank(b.bank) | b.pair;
}

static const uint64_t BRANCH_P0 = UINT64_C(0xf900004000000000);
static const uint64_t BRANCH_NOT_P0 = UINT64_C(0xfd00004000000000);
static const uint64_t BRANCH = UINT64_C(0xf800004000000000);
static const uint64_t PACK_OPEN = UINT64_C(0x40800d7e00198002); /* r0..r3, no end flag */

/* The SDK copies a pair in a branch as two selected lanes. */
static uint64_t split_copy(unsigned bank, unsigned dst, Source src) {
    static const unsigned lanes[4] = {0,3,0,0};
    return encode_pack(0,(Source){bank,dst,0,0},MASK_XY,src,src,lanes);
}

static void secondary_word(Pairs *p, uint64_t word) {
    if (p->secondary_count == sizeof p->secondary/sizeof *p->secondary) p->failed = 1;
    else p->secondary[p->secondary_count++] = word;
}

typedef struct { unsigned char used[64]; } Occupied;

static void occupy(Occupied *o, unsigned bank, unsigned pair) {
    if (bank == SA && pair < 60) o->used[pair] = 1;
}

/* First dead pair of SA. A literal may be replaced after its last read. */
static unsigned free_pair(Pairs *p, const Occupied *o) {
    unsigned i = 0;
    while (i < 60 && o->used[i]) ++i;
    if (i == 60) p->failed = 1;
    if (p->top <= i) p->top = i+1;
    return i;
}

static Source renamed(Source s) {
    if (s.bank == SA) s.bank = PA;
    return s;
}

/* A uniform row in any lane order, without immediates or replication. */
static int uniform_lanes(const Pairs *p, Channels v, Term *t) {
    if (!read_term(p,v,t) || !is_vector(t) || t->bank != SA) return 0;
    for (unsigned i = 0; i < 4; ++i) if ((term_select(t)>>(3*i)&7) > SEL_W) return 0;
    return 1;
}

static uint64_t uniform_pack(int half, Source dst, const Term *t, unsigned bank) {
    unsigned lanes[4], select = term_select(t);
    for (unsigned i = 0; i < 4; ++i) lanes[i] = select>>(3*i)&7;
    return encode_pack(half,dst,15,pair_of(bank,t->pair[0]),pair_of(bank,t->pair[1]),lanes);
}

/* if (a > b) return yes; return no; */
static int early_color(Pairs *p, Condition c, Channels yes, Channels no) {
    Term t, f;
    Test test;
    Occupied live = {{0}};
    if (!uniform_lanes(p,yes,&t) || !uniform_lanes(p,no,&f) || !plan_test(p,c,&test)) return 0;
    occupy(&live,test.a.bank,test.a.pair);
    occupy(&live,test.b.bank,test.b.pair);
    occupy(&live,SA,f.pair[0]);
    occupy(&live,SA,f.pair[1]);
    unsigned result = free_pair(p,&live);
    secondary_word(p,uniform_pack(1,(Source){PA,result,0,0},&t,PA) | END_MOVE);
    p->secondary_end = 1;
    primary_word(p,encode_test(&test,0));
    primary_word(p,encode_half_move(pair_of(SA,result)));
    primary_word(p,uniform_pack(1,(Source){PA,0,0,0},&f,SA) | UINT64_C(5)<<56); /* !p0 */
    return 1;
}

/* value = no; if (a > b) value = yes; with a uniform row around value. */
static int selected_scalar(Pairs *p, Condition c, Channels yes, Channels no) {
    static const unsigned identity[4] = {0,1,2,3};
    Test test;
    Reg y = yes.lane[0], n = no.lane[0];
    unsigned base = yes.lane[1].word-1;
    if (y.bank != SA || n.bank != SA || yes.lane[1].bank != SA || (base&3) ||
        y.word >= p->im->uniforms || n.word >= p->im->uniforms || base >= p->im->uniforms) return 0;
    for (unsigned i = 1; i < 4; ++i)
        if (!same_source(yes.lane[i],no.lane[i]) || !same_source(yes.lane[i],(Reg){SA,base+i})) return 0;
    if (!(y.word&1) || (!(n.word&1) && n.word != base)) return 0;
    if (same_source(y,c.a) || same_source(y,c.b)) return 0;
    Reg moved = c.a;
    if (moved.bank != SA || moved.word >= p->im->uniforms) return 0;
    c.a.word &= ~1u;
    if (!plan_test(p,c,&test)) return 0;
    if (test.add) { /* always a difference here */
        Source t = test.a;
        test.a = test.b;
        test.b = t;
    }
    if (test.lane) return 0;
    Occupied live = {{0}};
    for (unsigned i = 0; i < 2; ++i) occupy(&live,SA,base/2+i);
    occupy(&live,SA,y.word/2);
    occupy(&live,SA,n.word/2);
    if (moved.word&1) occupy(&live,test.b.bank,test.b.pair);
    unsigned mask = free_pair(p,&live);
    int split = !(n.word&1);
    if (moved.word&1) {
        secondary_word(p,encode_move((Source){PA,mask,0,0},1,(Source){PA,moved.word/2,LANES_YYYY,0},0));
        test.a.pair = mask;
    }
    secondary_word(p,encode_mask(mask,renamed(test.a),renamed(test.b),0,0,c.compare,split));
    Source source = {PA,y.word/2,LANES_YYYY,0};
    if (split) {
        secondary_word(p,encode_move((Source){TEMP,INTERNAL,0,0},1,source,0));
        source = (Source){TEMP,INTERNAL,LANES_XXXX,0};
    }
    secondary_word(p,encode_select((Source){PA,base/2,0,0},1,mask,source,(Source){PA,n.word/2,0,0}) | END_MOVE);
    p->secondary_end = 1;
    primary_word(p,color_pack(SA,base/2,base/2+1,identity));
    return 1;
}

/* Copy i0 to two SA pairs. The second copy ends the program. */
static void store_selected(Pairs *p, unsigned xy, unsigned zw) {
    secondary_word(p,encode_move((Source){PA,xy,0,0},MASK_XY,pair_of(TEMP,INTERNAL),0));
    secondary_word(p,encode_move((Source){PA,zw,0,0},MASK_XY,(Source){TEMP,INTERNAL,LANES_ZWZW,0},0) | END_MOVE);
    p->secondary_end = 1;
}

/* value = row; if (row.x > row.n) value = other; the row stays in i0. */
static int selected_vector(Pairs *p, Condition c, Channels yes, Channels no) {
    static const unsigned identity[4] = {0,1,2,3};
    static const uint64_t protect_pack = UINT64_C(1)<<54, protect_move = UINT64_C(1)<<43;
    Term t, f;
    if (!uniform_lanes(p,yes,&t) || !uniform_lanes(p,no,&f) || c.a.bank != SA || c.b.bank != SA) return 0;
    int kept = f.form == 'v' && f.pair[0] == c.a.word/2 && !(c.a.word&3);
    if (!kept && !(t.form == 'v' && t.pair[0] == c.a.word/2 && !(c.a.word&3))) return 0;
    const Term *row = kept ? &f : &t, *other = kept ? &t : &f;
    unsigned lane = c.b.word-c.a.word;
    if (c.b.word >= p->im->uniforms || lane-1 > 2) return 0;
    if (same_term(row,other)) return 0;
    Source i0 = pair_of(TEMP,INTERNAL), i1 = pair_of(TEMP,INTERNAL+1);
    int shared = other->pair[0] == row->pair[0];
    Occupied live = {{0}};
    if (!shared) for (unsigned i = 0; i < 2; ++i) occupy(&live,SA,other->pair[i]);
    unsigned mask = free_pair(p,&live);
    secondary_word(p,NOP_NOSCHED);
    secondary_word(p,uniform_pack(0,i0,row,PA) | protect_pack);
    secondary_word(p,encode_move(i1,15,(Source){TEMP,INTERNAL,lane,0},0) | protect_move);
    secondary_word(p,encode_mask(mask,i1,i0,1,1,c.compare,1));
    if (shared) {
        /* Select lanes from i0, whose upper pair has no own encoding. */
        unsigned lanes[4], select = term_select(other);
        for (unsigned i = 0; i < 4; ++i) lanes[i] = select>>(3*i)&7;
        secondary_word(p,encode_pack(0,i1,15,i0,(Source){IMMEDIATE,0,0,0},lanes) | protect_pack);
    } else secondary_word(p,uniform_pack(0,i1,other,PA) | protect_pack);
    secondary_word(p,encode_select(i0,15,mask,kept ? i1 : i0,kept ? i0 : i1) | protect_move);
    store_selected(p,0,1);
    primary_word(p,color_pack(SA,0,1,identity));
    return 1;
}

/* value = row; if (outer) value = inner ? yes : no; all from one row. */
static int nested_color(Pairs *p, Condition outer, Condition inner, Channels yes, Channels no, Channels other) {
    static const uint64_t protect_pack = UINT64_C(1)<<54, protect_move = UINT64_C(1)<<43;
    Term t, f, row;
    Test test;
    if (!uniform_lanes(p,yes,&t) || !uniform_lanes(p,no,&f) || !uniform_lanes(p,other,&row) || row.form != 'v' ||
        t.form != 'w' || f.form != 'w' || t.pair[0] != row.pair[0] || f.pair[0] != row.pair[0]) return 0;
    if (inner.a.bank != SA || inner.b.bank != SA || (inner.a.word&1) || inner.b.word != inner.a.word+1 ||
        inner.b.word >= p->im->uniforms || !plan_test(p,outer,&test)) return 0;
    Source i0 = pair_of(TEMP,INTERNAL), i1 = pair_of(TEMP,INTERNAL+1);
    Occupied live = {{0}};
    occupy(&live,test.a.bank,test.a.pair);
    occupy(&live,test.b.bank,test.b.pair);
    for (unsigned i = 0; i < 2; ++i) occupy(&live,SA,row.pair[i]);
    unsigned zw = free_pair(p,&live);
    occupy(&live,SA,zw);
    unsigned xy = free_pair(p,&live);
    secondary_word(p,NOP_NOSCHED);
    secondary_word(p,encode_move(i1,15,(Source){PA,inner.b.word/2,LANES_YYYY,0},0));
    secondary_word(p,encode_mask(zw,i1,(Source){PA,inner.a.word/2,0,0},1,1,inner.compare,1));
    secondary_word(p,uniform_pack(0,i0,&t,PA) | protect_pack);
    secondary_word(p,uniform_pack(0,i1,&f,PA) | protect_pack);
    secondary_word(p,encode_select(i0,15,zw,i0,i1) | protect_move);
    store_selected(p,xy,zw);
    primary_word(p,encode_test(&test,1));
    primary_word(p,BRANCH_P0 | 4);
    for (unsigned i = 0; i < 2; ++i) primary_word(p,split_copy(TEMP,i,pair_of(SA,row.pair[i])));
    primary_word(p,BRANCH | 3);
    primary_word(p,split_copy(TEMP,0,pair_of(SA,xy)));
    primary_word(p,split_copy(TEMP,1,pair_of(SA,zw)));
    primary_word(p,PACK_OPEN);
    p->temps = 4;
    return 1;
}

/* One arm of a conditional position: a transform or an input copy. */
static int position_arm(Pairs *p, Channels v) {
    Transform m;
    if (read_transform(p,v,&m)) {
        if (m.width == 2 || !emit_transform(p,&m,1)) return 0;
        return 1;
    }
    Term t;
    if (!read_term(p,v,&t) || t.form != 'v' || t.bank != PA || !whole_vector(&t)) return 0;
    for (unsigned i = 0; i < 2; ++i) primary_word(p,split_copy(OUTPUT,i,pair_of(PA,t.pair[i])));
    return 1;
}

static int conditional_position(Pairs *p, Condition c, Channels yes, Channels no) {
    Test test;
    Transform t;
    /* Two copies use predication without a branch. */
    if (!read_transform(p,yes,&t) && !read_transform(p,no,&t)) return 0;
    if (c.a.bank == PA && c.b.bank == PA && (c.a.word&3) && (c.b.word&1)) {
        /* The second source cannot select Y, so move it through o0.x. */
        primary_word(p,encode_word_move((Reg){OUTPUT,0},c.b));
        test = (Test){{PA,c.a.word/2,0,0},{OUTPUT,0,0,0},c.a.word&1,0,c.compare};
    } else if (!plan_test(p,c,&test)) return 0;
    primary_word(p,encode_test(&test,0));
    unsigned branch = p->primary_count;
    primary_word(p,BRANCH_P0);
    if (!position_arm(p,no)) return 0;
    unsigned skip = p->primary_count;
    primary_word(p,BRANCH);
    if (!position_arm(p,yes) || p->failed) return 0;
    p->primary[branch] |= skip+1-branch;
    p->primary[skip] |= p->primary_count-skip;
    p->arithmetic = 1;
    return 1;
}

/* state.lane op= uniform. The free first source depends on both lanes. */
static uint64_t loop_update(char op, unsigned lane, Source u, unsigned u_lane, unsigned component, int first) {
    static const unsigned first_x[4] = {
        SELECT(0,0,0,0),SELECT(0,0,0,0),SELECT(SEL_X,SEL_W,SEL_X,SEL_X),SELECT(SEL_Z,SEL_X,SEL_X,SEL_X)
    };
    static const unsigned state[4] = {
        SELECT(0,0,0,0),SELECT(1,1,1,1),SELECT(SEL_X,SEL_0,SEL_0,SEL_0),SELECT(SEL_0,SEL_Y,SEL_0,SEL_0)
    };
    unsigned l = u_lane;
    Source d = {TEMP,lane/2,0,0}, s = {TEMP,lane/2,lane&1,0};
    if (op == '-') {
        unsigned select = component ? (lane == 1 ? SELECT(l,l,SEL_0,SEL_0) :
                                                   lane == 3 ? SELECT(SEL_0,l,SEL_0,SEL_0) : SELECT(l,SEL_0,SEL_0,SEL_0)) :
                                      lane == 0 ? IDENTITY : lane == 1 ? SELECT(SEL_X,SEL_X,SEL_Z,SEL_W) : first_x[lane];
        u.negative = 1;
        return encode_alu('+',d,1u<<(lane&1),u,select,s);
    }
    if (!component) return encode_alu(op,d,1u<<(lane&1),u,first_x[lane],s);
    if (first) return encode_alu(op,d,1u<<(lane&1),u,
        lane == 2 ? SELECT(l,SEL_0,SEL_0,SEL_0) : lane == 3 ? SELECT(SEL_0,l,SEL_0,SEL_0) : SELECT(l,l,l,l),s);
    u.lanes = u_lane;
    return encode_alu(op,d,1u<<(lane&1),s,state[lane],u);
}

/* Read "state op uniform" for one lane of the loop body. */
static int read_update(Pairs *p, Reg value, unsigned node, char *op, Reg *u) {
    if (value.bank != TEMP) return 0;
    const ScalarOp *q = p->ops+value.word;
    if (!q->kind || !strchr("+-*",q->kind)) return 0;
    /* '-' stores its operands reversed, as b-a. */
    int left = q->kind != '-' && q->a.bank == TEMP && q->a.word == node;
    if (!left && (q->b.bank != TEMP || q->b.word != node)) return 0;
    *op = q->kind;
    *u = left ? q->b : q->a;
    uint32_t bits;
    return u->bank == SA || constant_lane(p,*u,&bits);
}

static int loop_body(Pairs *p, const Reg next[4], const unsigned node[4], const Condition *c) {
    char op[4] = {0};
    Reg u[4] = {{0}};
    for (unsigned i = 0; i < 4; ++i)
        if (node[i] && (next[i].bank != TEMP || next[i].word != node[i]) &&
            !read_update(p,next[i],node[i],op+i,u+i)) return 0;
    if (op[0] && op[0] == op[1] && op[0] == op[2] && op[0] == op[3]) {
        /* The whole state changes, as two register pairs. */
        Channels v;
        memcpy(v.lane,u,sizeof v.lane);
        Expression e = {op[0] == '*' ? '*' : '+',{0},{0},{0}};
        if (!read_term(p,v,&e.a) || e.a.form != 'v' || !whole_vector(&e.a)) return 0;
        e.a.negative = op[0] == '-';
        e.b.form = 'v';
        e.b.bank = TEMP;
        e.b.pair[1] = 1;
        for (unsigned half = 0; half < 2; ++half)
            primary_word(p,alu_half(e.op,(Source){TEMP,half,0,0},&e,half,0));
        return 1;
    }
    if ((op[0] && op[1]) || (op[2] && op[3])) return 0;
    for (unsigned i = 0; i < 4; ++i) {
        if (!op[i]) continue;
        uint32_t bits;
        Source s = {SA,u[i].word/2,0,0};
        unsigned lane = u[i].word&1, component = u[i].word&3;
        if (constant_lane(p,u[i],&bits)) {
            /* A constant subtrahend is negated and treated as a later lane. */
            Term t = {0};
            t.form = 'k';
            t.bits = op[i] == '-' ? bits^0x80000000u : bits;
            if (op[i] == '-') op[i] = '+';
            place_constant(p,&t);
            s = (Source){t.bank,t.pair[0],0,0};
            lane = t.lane;
            component = 4;
        }
        /* An addend goes first after a subtraction from X, or when the
         * comparison reads the same component. */
        int first = op[i] == '+' && i && component < 4 && (op[0] == '-' || (c->b.bank == SA && c->b.word%4 == component));
        primary_word(p,loop_update(op[i],i,s,lane,component,first));
    }
    return !p->failed;
}

/* A loop over one scalar or a float4, ending in a pack of the state. */
static int schedule_loop(Pairs *p, Trace *t) {
    const Image *im = p->im;
    unsigned back = 1;
    while (back+1 < im->count && !(is_jump(im->code[back]) && jump_target(im->code[back],back) <= back)) ++back;
    if (back+1 >= im->count) return 0;
    unsigned header = jump_target(im->code[back],back), states = header-1;
    if (header == 0 || (states != 1 && states != 4)) return 0;
    Lanes lanes = {{{0}},{{0}}};
    Reg start[4], next[4];
    unsigned node[4] = {0}, base = 0;
    for (unsigned i = 0; i < states; ++i) {
        ScalarOp q = {0};
        if (!scalar_op(&q,im->code[1+i],1+i,im->count) || q.kind != 'm' || !trace_one(im,1+i,t,&lanes)) return 0;
        if (!i) base = q.dst;
        if (q.dst != base+i || base < 8) return 0;
        start[i] = lanes.temp[q.dst];
        t->ops[t->count] = (ScalarOp){0};
        t->ops[t->count].kind = 'p';
        t->ops[t->count].dst = i;
        node[i] = t->count++;
        lanes.temp[q.dst] = (Reg){TEMP,node[i]};
    }
    unsigned test_pc = trace_run(im,header,t,&lanes,NULL);
    if (!test_pc || test_pc >= back || !is_test(im->code[test_pc]) ||
        (im->code[test_pc+1]>>32) != BRANCH_NOT_P0>>32 || jump_target(im->code[test_pc+1],test_pc+1) != back+1) return 0;
    Condition c = condition_at(im,test_pc,&lanes);
    Lanes after = lanes;
    if (trace_run(im,test_pc+2,t,&lanes,NULL) != back) return 0;
    for (unsigned i = 0; i < states; ++i) next[i] = lanes.temp[base+i];
    if (trace_run(im,back+1,t,&after,NULL)+1 != im->count) return 0;
    for (unsigned i = 0; i < states; ++i)
        if (!same_source(after.temp[i],(Reg){TEMP,node[i]})) return 0;
    /* Uniform rows on entry, and around a scalar state. */
    Channels row;
    Term entry, rest = {0};
    memcpy(row.lane,states == 4 ? start : after.temp,sizeof row.lane);
    if (states == 1) {
        if (row.lane[1].bank != SA || !row.lane[1].word) return 0;
        row.lane[0] = (Reg){SA,row.lane[1].word-1};
        if (start[0].bank != SA || (start[0].word&1) || start[0].word >= im->uniforms) return 0;
    }
    if (!read_term(p,row,&entry) || entry.form != 'v' || entry.bank != SA || !whole_vector(&entry)) return 0;
    rest = entry;
    Test test;
    if (!plan_test(p,c,&test)) return 0;
    if (states == 1) primary_word(p,encode_word_move((Reg){TEMP,0},start[0]));
    else for (unsigned i = 0; i < 2; ++i) primary_word(p,split_copy(TEMP,i,pair_of(SA,entry.pair[i])));
    unsigned top = p->primary_count;
    primary_word(p,encode_test(&test,1));
    unsigned skip = p->primary_count;
    primary_word(p,BRANCH_NOT_P0);
    if (!loop_body(p,next,node,&c)) return 0;
    unsigned end = p->primary_count;
    primary_word(p,BRANCH | ((top-end)&0xfffffu));
    p->primary[skip] |= p->primary_count-skip;
    if (states == 1) {
        primary_word(p,encode_move((Source){TEMP,0,0,0},2,(Source){SA,rest.pair[0],LANES_YYYY,0},0));
        primary_word(p,encode_move((Source){TEMP,1,0,0},MASK_XY,pair_of(SA,rest.pair[1]),0));
    }
    primary_word(p,PACK_OPEN);
    p->temps = 4;
    return 1;
}

/* Programs whose forward branches form one comparison, or two nested ones. */
static int schedule_branches(Pairs *p, Trace *t, unsigned pc, const Lanes *entry) {
    const Image *im = p->im;
    unsigned char seen[2][MAX_CODE] = {{0}};
    Lanes arm[2];
    Channels value[2], inner[2];
    Condition c = condition_at(im,pc,entry), second = {{0},{0},0};
    int nested = 0;
    if ((im->code[pc+1]>>32) != BRANCH_NOT_P0>>32) return 0;
    unsigned target = jump_target(im->code[pc+1],pc+1), end = im->count-1;
    if (target <= pc+1) return 0;
    for (unsigned i = 0; i < 2; ++i) {
        arm[i] = *entry;
        unsigned stop = trace_run(im,i ? target : pc+2,t,arm+i,seen[i]);
        if (stop && stop != end && !i && is_test(im->code[stop])) {
            second = condition_at(im,stop,arm);
            unsigned other = jump_target(im->code[stop+1],stop+1);
            if ((im->code[stop+1]>>32) != BRANCH_NOT_P0>>32 || other <= stop+1) return 0;
            for (unsigned k = 0; k < 2; ++k) {
                Lanes leaf = arm[0];
                if (trace_run(im,k ? other : stop+2,t,&leaf,seen[0]) != end) return 0;
                memcpy(inner[k].lane,leaf.temp,sizeof inner[k].lane);
            }
            nested = 1;
        } else if (stop != end) return 0;
        memcpy(value[i].lane,im->fp ? arm[i].temp : arm[i].output,sizeof value[i].lane);
    }
    int merged = 0; /* both arms run common code before the end */
    for (unsigned i = 0; i < end; ++i) merged |= seen[0][i] && seen[1][i];
    if (nested) return im->fp && merged && nested_color(p,c,second,inner[0],inner[1],value[1]);
    if (!im->fp) return conditional_position(p,c,value[0],value[1]);
    if (!merged) return early_color(p,c,value[0],value[1]);
    return selected_scalar(p,c,value[0],value[1]) || selected_vector(p,c,value[0],value[1]);
}

/* The parts of an image that a schedule may change before it succeeds. */
typedef struct {
    unsigned pa, iterator, packed, flags, input_count;
    Varying inputs[MAX_VARYINGS];
} Interface;

static Interface save_interface(const Image *im) {
    Interface s = {im->pa,im->iterator,im->packed,im->flags,im->input_count,{{{0},0,0,0,0}}};
    memcpy(s.inputs,im->inputs,sizeof s.inputs);
    return s;
}

static void restore_interface(Image *im, const Interface *s) {
    im->pa = s->pa;
    im->iterator = s->iterator;
    im->packed = s->packed;
    im->flags = s->flags;
    im->input_count = s->input_count;
    memcpy(im->inputs,s->inputs,sizeof im->inputs);
}

static unsigned collect_outputs(const Image *im, const Lanes *lanes, Output outputs[MAX_VARYINGS+1]) {
    unsigned count = 1;
    memcpy(outputs[0].value.lane,im->fp ? lanes->temp : lanes->output,sizeof outputs[0].value.lane);
    outputs[0].word = 0;
    outputs[0].width = 4;
    if (im->fp) return count;
    for (unsigned word = 4, slot = 0; slot < 12; ++slot) {
        unsigned width = slot < 2 ? 4*(im->color_outputs>>slot&1) : im->texcoord_outputs>>(3*(slot-2))&7;
        if (slot >= 2 && width) width = width == 7 ? 4 : width == 3 ? 3 : 2;
        if (!width) continue;
        outputs[count].word = word;
        outputs[count].width = slot >= 2 && (im->scalar_outputs>>(slot-2)&1) ? 1 : width;
        memcpy(outputs[count].value.lane,lanes->output+word,outputs[count].width*sizeof *lanes->output);
        ++count;
        word += width;
    }
    return count;
}

static void commit_schedule(Pairs *p, Image *im) {
    im->literal_count = p->literal_count;
    memcpy(im->literals,p->literals,sizeof p->literals);
    unsigned words = im->uniforms+p->literal_count;
    im->mask_words = 2*p->top > words ? 2*p->top-words : 0;
    memcpy(im->predicates,p->secondary,p->secondary_count*sizeof *p->secondary);
    im->predicate_count = p->secondary_count;
    im->secondary_has_end = p->secondary_end;
    memcpy(im->code+1,p->primary,p->primary_count*sizeof *p->primary);
    im->count = p->primary_count+1;
    if (!im->fp) im->code[im->count++] = EMIT_VERTEX;
    im->temps = p->temps;
    im->exact_temps = im->extended = 1;
}

/* Replace naive code when all of its outputs have a known SDK schedule. The
 * image is unchanged otherwise. */
static int schedule_general(Image *im) {
    if (im->dependent || im->uniform_base || im->uv || im->count < 5 || im->count > MAX_CODE ||
        im->code[0] != PHASE || im->code[im->count-1] != (im->fp ? PACK_RESULT : EMIT_VERTEX)) return 0;
    Trace trace = {.count = 1};
    Lanes lanes = {{{0}},{{0}}};
    Pairs p = {0};
    p.im = im;
    p.ops = trace.ops;
    p.top = im->uniforms/2;
    Interface saved = save_interface(im);
    int uniform_only = im->fp && !im->input_count && !im->iterator && !im->query;
    unsigned stop = trace_run(im,1,&trace,&lanes,NULL);
    if (!stop) return 0;
    if (stop+1 != im->count) {
        if (im->fp ? !uniform_only : im->color_outputs || im->texcoord_outputs || im->input_count != 1) return 0;
        p.swizzles = 1;
        int found = is_test(im->code[stop]) && schedule_branches(&p,&trace,stop,&lanes);
        if (!found && im->fp) {
            /* Start again, as a rejected schedule may have left code. */
            p = (Pairs){0};
            trace.count = 1;
            p.im = im;
            p.ops = trace.ops;
            p.top = im->uniforms/2;
            p.swizzles = 1;
            found = schedule_loop(&p,&trace);
        }
        if (!found || p.failed) return 0;
        Condition c = condition_at(im,stop,&lanes);
        int varying = c.a.bank == PA || c.b.bank == PA;
        im->flags = im->fp ? 0x180001 : 0x190000 | 2u*(unsigned)varying;
    } else {
        Output outputs[MAX_VARYINGS+1];
        unsigned count = collect_outputs(im,&lanes,outputs);
        uint64_t live = live_inputs(&p,outputs,count);
        if (im->fp && live) {
            if (!schedule_varying_color(&p,im,outputs[0].value,live) || p.failed) {
                restore_interface(im,&saved);
                return 0;
            }
        } else {
            if (im->fp ? im->query || !schedule_uniform_color(&p,outputs[0].value) : !schedule_vertex(&p,outputs,count)) return 0;
            if (p.failed) return 0;
            if (im->fp) {
                im->flags = 0x180001;
                uniform_only = 1;
            }
        }
        if (!im->fp) {
            im->input_mask = live;
            im->live_inputs = 1;
        }
    }
    commit_schedule(&p,im);
    if (uniform_only) {
        im->uniform_output = 1;
        im->iterator = im->input_count = 0;
        im->pa = 2;
    }
    if (p.arithmetic) im->flags |= 4;
    return 1;
}
