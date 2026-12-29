#include "terms.h"
#include <string.h>

/* Chooses the order of evaluation, the home of every value and the forms of
 * the instructions. Every value starts in an internal register of four lanes.
 * It moves to the unified registers when all of its readers can encode that,
 * and has to when more than three values are alive. An instruction writes two
 * lanes of the unified registers at most, so such values are computed by
 * halves. */

/* Swizzles of the operands, one row for each. A mad of four lanes reads any
 * operand of the first table, the second source of other operations the next. */
static const char ANY[] =
    "xxxx yyyy zzzz wwww xyzw yzww xyzz xxyz xyxy xywz zxyw zwzw yzxz xxyy xzww "
    "yzxw zwxy xzwy yyww wyzw wzwz xyzx zzww xwzx yyyx yyyz xzyw xxxy zyxw yyzz zzzy";
/* A mad by halves has fixed swizzles for each of its sources. */
static const char *const HALF_MAD[3] = {
    "xxxx yyyy zzzz wwww xyzw yzxw xyww zwxy", "xxxx yyyy zzzz wwww xyzw xyyz yyww wyzw", "xxxx yyyy zzzz wwww xyzw xzww xxyz xyzz"};
/* Pairs that one 64-bit register holds, or one lane twice. */
static const char NATURAL[] = "xx yy zz ww xy zw";
/* Operands with these swizzles go second beside a plain one. */
static const char SWAPPED[] = "xxxx yyyy zzzz wwww xxyy xyxy zwzw xx yy zz ww xxx yyy zzz www xxy xyx";
/* Misaligned pairs that a mad reads through a copy, by width and source. */
static const char *const COPIED[3][3] = {
    {"yx yz yw wx wy","xz xw yx yz yw zx zy wx wy wz","xz xw yx yz yw zx zy wx wy wz"},
    {"yzx wyz","xzy xzw xwz yzx yzw zxy zyx wyz wzw","xzy xzw xwz yzx yzw zxy zyx wyz wzw"},
    {"xyyz wyzw","yzww xxyz yyyz xyyz wyzw","yzww xzww wyzw"}};
/* Swizzles with which a mad of three leaves may give up its internal copies. */
static const char *const SPLIT_MAD[2][3] = {
    {"xxx xxy xyx xyz xyw yyy yyz yyw zwx xyy yxw zzz zwy www","xxx xxy xyx xyz xyw yyy yyz yyw zwx xyy","xxx xxy xyx xyz xyw yyy yyz yyw zwx"},
    {"xxxx xxyy xyzz xyzw yyyy yyzz yyww xxxy xyxy xyww zzzz zwxy wwww","xxxx xxyy xyzz xyzw yyyy yyzz yyww xyww zwxy",
     "xxxx xxyy xyzz xyzw yyyy yyzz yyww"}};

enum { FAR = 0x7fffffff, VISITED = -2 };

/* A uniform operand whose pairs of lanes the secondary program puts into one register each. */
typedef struct { const Term *of; uint8_t lane[4], width, mask; Web *web; } Settled;
typedef struct { Term *term; uint32_t at; const Term *by; } Hold; /* a leaf whose copy gives up its register at a position */

typedef struct {
    Program *p;
    Cg *cg;
    int early;              /* the secondary program */
    LIST(Root) roots;
    LIST(Term *) tops;
    int samples;            /* the program reads textures on its own */
    int finished;           /* the internal registers are assigned */
    LIST(Term *) phantoms;  /* variables that would have been loaded */
    LIST(Term *) widened;   /* constants of halves that are also read as floats */      /* the terms of the roots without repetition */
    LIST(Term *) trees;     /* terms that are evaluated on their own */
    LIST(Term *) apart;     /* selections that are blocks of their own, in the order of the program */
    LIST(Term *) singles;   /* values of one lane, if there are such selections */
    LIST(Term *) order, leaves;
    LIST(Term *) levels;    /* copies of texture levels and biases */
    LIST(Term *) found;     /* by the walks in progress */
    LIST(Term *) packs;
    LIST(Hold) holds;
    unsigned bounded;       /* selections that end a block */
    unsigned near;          /* selections of a lane whose variable is compared in a later lane */
    unsigned blocks;        /* and those of vectors by one lane */
    uint32_t edge;          /* the place of the last one */
    LIST(Term *) moved;     /* lanes that conditions read in front of a register */
    LIST(Settled) settled;
    Steps *out;
    Web *color;             /* the result of a fragment program */
    const Term *tail;       /* the texel of the last lane of a color, when that one is numbered first */
    int failed;
} Select;

typedef struct { uint8_t lane[4]; unsigned count; } Piece;
typedef struct { Piece item[4]; unsigned count; } Pieces;

static int in_table(const char *table, const uint8_t *lane, unsigned mask, int whole) {
    static const char names[] = "xyzw01";
    for (const char *row = table; *row;) {
        unsigned n = 0, k = 0;
        while (row[n] && row[n] != ' ') ++n;
        for (; k < 4 && mask>>k; ++k) if (mask>>k & 1 && (k >= n || lane[k] > LANE_1 || row[k] != names[lane[k]])) break;
        if ((k == 4 || !(mask>>k)) && (!whole || mask>>(n-1) == 1)) return 1;
        row += row[n] ? n+1 : n;
    }
    return 0;
}
static int fits(const char *table, const Use *u, unsigned mask) { return in_table(table,u->lane,mask,0); }
static int listed(const char *table, const Use *u, unsigned width) { return in_table(table,u->lane,(1u<<width)-1,1); }
static int fits_pair(const char *table, const Use *u, const uint8_t *at, unsigned count) {
    uint8_t lane[4] = {0};
    for (unsigned i = 0; i < count; ++i) lane[i] = u->lane[at[i]];
    return in_table(table,lane,(1u<<count)-1,0);
}

/* Nothing is evaluated for a register that is there from the start. */
static int is_register(const Select *s, const Term *t) { return term_is_leaf(t) || (t->secondary && !s->early); }
/* What is read from a register, of which there may be internal copies. */
/* A value of a guarded operation, or the one that it may replace. */
static int is_guarded(const Term *t) { return t->target && t->target->kind == TERM_GUARD; }
static int is_leaf(const Select *s, const Term *t) { return is_register(s,t) || t->stored; }
static int is_texel(const Term *t) { return t->kind == TERM_QUERY || t->kind == TERM_SAMPLE; }
static int is_uniform(const Term *t) { return t->kind == TERM_UNIFORM || t->kind == TERM_LITERAL || t->secondary; }
static int same_lanes(const Use *u, unsigned width) {
    for (unsigned i = 1; i < width; ++i) if (u->lane[i] != u->lane[0]) return 0;
    return 1;
}
static int is_plain(const Use *u, unsigned width) {
    for (unsigned i = 0; i < width; ++i) if (u->lane[i] != i) return 0;
    return !u->negative && !u->absolute;
}
static int has_constant(const Use *u, unsigned width) {
    for (unsigned i = 0; i < width; ++i) if (u->lane[i] >= LANE_0) return 1;
    return 0;
}

static Web *new_web(Select *s, unsigned bank, unsigned words, const Term *t) {
    Web *w = NEW(s->cg,Web);
    w->bank = (uint8_t)bank;
    w->words = (uint8_t)words;
    w->term = t;
    *PUSH(s->cg,s->p->webs) = w;
    return w;
}
static Web *leaf_web(Select *s, Term *t) {
    if (t->web) return t->web;
    int half = t->base == BASE_HALF;
    if (t->kind == TERM_SAMPLE) {
        t->web = new_web(s,BANK_NONE,half ? 2 : 4,t);
        t->web->half = (uint8_t)half;
        return t->web;
    }
    t->web = new_web(s,t->kind == TERM_INPUT || t->kind == TERM_QUERY ? BANK_PA : BANK_SA,half ? (t->width+1u)/2 : t->width,t);
    t->web->half = (uint8_t)half;
    if (t->kind == TERM_LITERAL) t->web->literal = 1;
    else if (t->kind > TERM_QUERY) cg_fail(s->cg,NULL,"a value has no register");
    return t->web;
}

/* Roots -------------------------------------------------------------------- */

static int only_uniforms(const Term *t);
static int is_even(const Use *u, unsigned width);
static unsigned lane_total(unsigned mask);
static Term *copy_of(Select *s, const Use *u, unsigned width);
static Use plain_use(Term *t);
/* The constant lanes of an operation: those of a uniform are put into its register by the secondary program when the
 * other operand has some as well, or else the operation is internal. */
static void settle_row(Select *s, Term *t) {
    int filled[2];
    if ((t->kind != TERM_MUL && t->kind != TERM_ADD) || t->width < 3 || t->rooted) return;
    for (unsigned k = 0; k < 2; ++k) filled[k] = has_constant(t->in+k,t->width);
    for (unsigned n = 0; n < 2; ++n) {
        unsigned k = 1-n;
        const Use *u = t->in+k, *o = t->in+1-k;
        unsigned open = 0, lanes = (1u<<t->width)-1;
        if ((!filled[0] && !filled[1]) || !only_uniforms(u->of) || only_uniforms(o->of) || u->negative || u->absolute) continue;
        if (fits(cg_second_swizzles,u,lanes) && u->lane[0] != u->lane[1]) continue;
        if (filled[1-k]) { /* both have their constants in the same lanes */
            for (unsigned l = 0; l < t->width; ++l) open |= (unsigned)(o->lane[l] <= LANE_W && u->lane[l] <= LANE_W)<<l;
            if (open & (open+1) || open < 3) continue;
            for (unsigned l = 0; l < t->width; ++l) if (o->lane[l] <= LANE_W && (!(open>>l & 1) || (u->of->kind == TERM_LITERAL && u->lane[l] != u->lane[0]))) lanes = 0;
            unsigned equal = u->of->kind == TERM_LITERAL; /* one literal in all lanes is read as it is */
            for (unsigned l = 0; l < t->width; ++l) equal = equal && u->lane[l] <= LANE_W && u->of->bits[u->lane[l]] == u->of->bits[u->lane[0]];
            if (equal) continue;
            for (unsigned l = 0; l < t->width; ++l) if (u->of->kind == TERM_LITERAL && u->lane[l] <= LANE_W && !(open>>l & 1) && cg_constant_lane(u->of->bits[u->lane[l]]) < 0) lanes = 0; /* it needs selectors behind */
            if (!lanes || (k == 0 && !is_even(u,lane_total(open)))) continue;
        } else if (fits(cg_second_swizzles,o,lanes)) continue;
        Use x = *u;
        if (u->of->kind == TERM_LITERAL && filled[1-k]) { /* the constants are selectors beside one literal */
            x.of = term_literal(s->p,BASE_FLOAT,u->of->bits[u->lane[0]]).of;
            for (unsigned l = 0; l < t->width; ++l) x.lane[l] = (uint8_t)(open>>l & 1 ? LANE_X : u->lane[l] > LANE_W ? u->lane[l] : cg_constant_lane(u->of->bits[u->lane[l]]));
        }
        Term *v = copy_of(s,&x,t->width);
        v->kind = TERM_ONE;
        if (u->of->kind == TERM_LITERAL) v->secondary = 1;
        t->kept = 1;
        if (!k) t->in[0] = t->in[1];
        t->in[1] = plain_use(v);
        return;
    }
    if (filled[0] && filled[1]) t->whole = 1;
}
/* A vector of a product or sum of three lanes and a constant is one operation of four lanes. */
static Term *widen_operation(Select *s, const Use *u) {
    const Term *t = u->of;
    unsigned c = u->lane[3];
    if ((t->kind != TERM_MUL && t->kind != TERM_ADD) || t->width != 3 || t->users.count || u->negative || u->absolute || c <= LANE_W ||
        u->lane[0] != LANE_X || u->lane[1] != LANE_Y || u->lane[2] != LANE_Z) return NULL;
    for (unsigned k = 0; k < 2; ++k) {
        const Use *x = t->in+k;
        if (x->negative || x->absolute || (x->of->kind != TERM_INPUT && x->of->kind != TERM_UNIFORM)) return NULL;
        for (unsigned l = 0; l < 3; ++l) if (x->lane[l] != l) return NULL;
    }
    if (t->kind == TERM_ADD && c == LANE_0 && only_uniforms(t)) return NULL;
    if (t->kind == TERM_ADD && c != LANE_1 && (c != LANE_0 || !only_uniforms(t->in[1].of))) return NULL;
    Term *n = NEW(s->cg,Term);
    *n = *t;
    n->width = 4;
    n->live = 15;
    n->in[0].lane[3] = (uint8_t)(t->kind == TERM_MUL ? c : LANE_0);
    n->in[1].lane[3] = (uint8_t)(t->kind == TERM_MUL ? LANE_1 : c);
    settle_row(s,n);
    return n;
}
static void add_root(Select *s, Term *t, unsigned output, unsigned first) {
    *PUSH(s->cg,s->roots) = (Root){t,(uint16_t)first,(uint16_t)output};
    if (t->rooted) return;
    t->rooted = 1;
    t->first = (uint16_t)first;
    *PUSH(s->cg,s->tops) = t;
}

static Term *copy_of(Select *s, const Use *u, unsigned width) {
    int modified = u->negative || u->absolute || has_constant(u,width);
    Term *t = NEW(s->cg,Term);
    t->kind = modified ? TERM_ONE : TERM_COPY;
    t->base = u->of->base;
    t->width = (uint8_t)width;
    t->live = (uint8_t)((1u<<width)-1);
    t->count = 1;
    t->place = u->of->place;
    t->in[0] = *u;
    t->in[0].unified = !modified && term_is_leaf(u->of);
    return t;
}

static int follows(const Select *s, const Ref *a, const Ref *b) {
    return a->of == b->of && a->negative == b->negative && a->absolute == b->absolute && (is_leaf(s,a->of) || b->lane == a->lane+1);
}

/* Lanes that are put together from several values are written one value after the other. */
/* Whether two operands read the same lanes. */
static int equal_uses(const Use *a, const Use *b, unsigned width) {
    if (a->of != b->of || a->negative != b->negative || a->absolute != b->absolute) return 0;
    for (unsigned l = 0; l < width; ++l) if (a->lane[l] != b->lane[l]) return 0;
    return 1;
}
/* An earlier output that has the same lanes of a variable. */
static Term *copied_before(const Select *s, const Use *u, unsigned width, unsigned odd) {
    for (uint32_t i = 0; i < s->roots.count; ++i) {
        Term *t = s->roots.items[i].term;
        if (t->kind == TERM_COPY && !t->edge && t->width == width && s->roots.items[i].first%2 == (unsigned)odd && equal_uses(t->in,u,width)) return t;
    }
    return NULL;
}
static int is_hardware_constant(uint32_t bits) {
    GxpOperand o = {0};
    o.bank = GXP_BANK_CONSTANT;
    o.format = GXP_FMT_F32;
    for (o.value = 0; o.value < 50; ++o.value) {
        float value;
        uint32_t x;
        if (!gxp_constant(&o,0,&value)) continue;
        memcpy(&x,&value,sizeof x);
        if (x == bits) return 1;
    }
    return 0;
}
/* Whether the lanes are those of successive slots of the constant bank, or one value in all places. */
static int is_float_slot(const uint32_t *bits, unsigned count, unsigned begin) { /* one more than the slot, whose lane begin holds the first value */
    GxpOperand o = {0};
    unsigned equal = 1, good;
    for (unsigned l = 1; l < count; ++l) equal &= bits[l] == bits[0];
    o.bank = GXP_BANK_CONSTANT;
    o.format = GXP_FMT_F32;
    for (unsigned slot = 0; slot < 50; ++slot) for (unsigned at = 0; at <= equal; ++at) {
        for (good = 0; good < count; ++good) {
            float value;
            uint32_t x;
            o.value = equal ? slot : slot+(begin+good)/2;
            if (!gxp_constant(&o,equal ? at : (begin+good) & 1,&value)) break;
            memcpy(&x,&value,sizeof x);
            if (x != bits[good]) break;
        }
        if (good == count) return (int)slot+1;
    }
    return 0;
}
static int is_plain_leaf(const Select *s, const Ref *r) { return is_leaf(s,r->of) && !r->of->secondary && !r->negative && !r->absolute; }
static const Result *result_of(const Program *p, unsigned output) {
    for (uint32_t i = 0; i < p->results.count; ++i) if (p->results.items[i].output == output) return p->results.items+i;
    return NULL;
}
static uint32_t literal_of(const Ref *r) {
    uint32_t bits = r->of->bits[r->lane] & (r->absolute ? 0x7fffffffu : ~0u);
    return r->negative ? bits^0x80000000u : bits;
}
static unsigned literal_run(const Ref *lanes, unsigned count) {
    unsigned n = 0;
    while (n < count && lanes[n].of->kind == TERM_LITERAL) ++n;
    return n;
}
/* An output that repeats an earlier one is a copy of it. */
static int repeats_literals(Select *s, const Ref *lanes, unsigned width, unsigned output, unsigned first) {
    for (unsigned k = 0; k < output && width > 1; ++k) {
        const Result *r = result_of(s->p,k);
        unsigned l = 0, begin = s->p->output_register[k];
        if (!r || r->width != width || literal_run(r->lane,width) < width) continue;
        while (l < width && literal_of(r->lane+l) == literal_of(lanes+l)) ++l;
        if (l < width) continue;
        for (uint32_t i = 0, n = s->roots.count; i < n; ++i) if (s->roots.items[i].output == k) add_root(s,s->roots.items[i].term,output,first+s->roots.items[i].first-begin);
        return 1;
    }
    return 0;
}
/* Literals of an output, which are copied pair by pair. */
static void add_literals(Select *s, const Ref *lanes, unsigned width, unsigned output, unsigned first, int whole) {
    uint32_t bits[4];
    int equal = 1;
    if (whole && repeats_literals(s,lanes,width,output,first)) return;
    for (unsigned l = 0; l < width; ++l) { bits[l] = literal_of(lanes+l); equal = equal && bits[l] == bits[0]; }
    int bank = whole ? is_float_slot(bits,width,first & 1) : 0;
    equal = equal && whole;
    if (whole && !equal && first & 1) { /* the lane behind the first one is copied before it unless two lanes are copied together */
        int pair = width > 2 && (bank || bits[1] == bits[2]);
        static const uint8_t turns[2][4] = {{1,0,3,2},{0,3,1,2}};
        for (unsigned k = 0; k < 4; ++k) {
            unsigned l = turns[pair][k], n = pair && l == 1 ? 2 : 1;
            if (l >= width || (pair && l == 2)) continue;
            int same = n == 1 || bits[1] == bits[2];
            Use u = {0};
            u.of = term_constants(s->p,BASE_FLOAT,bits+l,same ? 1 : 2);
            if (!same) u.lane[1] = LANE_Y;
            Term *t = copy_of(s,&u,n);
            t->constant = bank ? CONSTANT_BANK : !bits[l] && same ? CONSTANT_ZERO : CONSTANT_POOL;
            if (bank) t->slot = (uint8_t)(bank+(int)(l+1)/2);
            add_root(s,t,output,first+l);
        }
        return;
    }
    for (unsigned l = 0, n; l < width; l += n) {
        n = equal ? width : (first+l) & 1 || l+1 == width ? 1 : 2;
        int same = n == 1 || equal || bits[l] == bits[l+1];
        Use u = {0};
        u.of = term_constants(s->p,BASE_FLOAT,bits+l,same ? 1 : 2);
        if (!same) u.lane[1] = LANE_Y;
        if (whole && l == 2 && n == 1 && !equal && bits[0] == bits[2] && bits[0] != bits[1]) u.of = term_constants(s->p,BASE_FLOAT,bits,2); /* the first pair begins with it */
        Term *t = copy_of(s,&u,n);
        t->constant = bank ? CONSTANT_BANK : !bits[l] && same && whole ? CONSTANT_ZERO : equal && n > 1 ? CONSTANT_ANY : CONSTANT_POOL;
        t->lone = width == 1 && whole;
        if (bank && !equal) t->slot = (uint8_t)(bank+(int)l/2);
        add_root(s,t,output,first+l);
    }
}
static int is_selector(const Ref *r) { return r->of->kind == TERM_LITERAL && !r->negative && !r->absolute && cg_constant_lane(r->of->bits[r->lane]) >= 0; }
static void add_result(Select *s, const Ref *lanes, unsigned width, unsigned output, unsigned first) {
    if (literal_run(lanes,width) == width) { add_literals(s,lanes,width,output,first,result_of(s->p,output)->width == width); return; }
    Use u = term_use(s->p,lanes,width);
    if (u.of->kind == TERM_JOIN && u.of->width == width && !only_uniforms(u.of)) {
        /* The sign of all lanes is taken when they are together. */
        int same = lanes[0].negative || lanes[0].absolute;
        for (unsigned i = 0; i < width; ++i) same = same && term_is_scalar(lanes[i].of) && lanes[i].negative == lanes[0].negative && lanes[i].absolute == lanes[0].absolute;
        if (same) {
            Ref plain[4];
            for (unsigned i = 0; i < width; ++i) plain[i] = (Ref){lanes[i].of,lanes[i].lane,0,0,0};
            u = term_use(s->p,plain,width);
            u.negative = lanes[0].negative;
            u.absolute = lanes[0].absolute;
        }
    }
    if (u.of->kind == TERM_JOIN && !s->p->cg->fragment && u.of->width == width && is_plain(&u,width) && !u.negative && !u.absolute && !(first & 1)) {
        /* Lanes with a hardware constant behind them are put together and multiplied by one. */
        unsigned n = width, front;
        while (n > 0 && !is_selector(lanes+n-1)) --n;
        for (front = n; front > 0 && is_selector(lanes+front-1);) --front;
        int plain = front > 1, uniform = 1;
        for (unsigned i = 0; i < front; ++i) {
            plain = plain && !is_selector(lanes+i);
            uniform = uniform && is_uniform(lanes[i].of);
        }
        if (front == 3 && is_uniform(lanes[2].of)) plain = 0;
        int cleared = 1; /* only zeros, which have no sign, follow */
        for (unsigned i = front; i < n; ++i) cleared = cleared && lanes[i].of->bits[lanes[i].lane] == 0;
        if (front == 1 && lanes->negative && !cleared && is_leaf(s,lanes->of) && !is_uniform(lanes->of)) plain = 1;
        if (plain && !uniform) {
            Use v = term_use(s->p,lanes,front);
            if (v.negative && !cleared) { /* the sign would also apply to the constants */
                Term *t = copy_of(s,&v,front);
                v = (Use){0};
                v.of = t;
                for (unsigned i = 0; i < 4; ++i) v.lane[i] = (uint8_t)i;
            }
            v.of->capped = v.of->kind == TERM_JOIN;
            for (unsigned i = front; i < n; ++i) v.lane[i] = (uint8_t)cg_constant_lane(lanes[i].of->bits[lanes[i].lane]);
            add_root(s,copy_of(s,&v,n),output,first);
            if (n < width) add_result(s,lanes+n,width-n,output,first+n);
            return;
        }
    }
    if (u.of->kind == TERM_JOIN && !u.negative && !u.absolute && !u.of->rooted && u.of->width == width && is_plain(&u,width) && !only_uniforms(u.of)) {
        for (unsigned i = 0, n; i < width; i += n) {
            const Ref *r = lanes+i;
            if (is_plain_leaf(s,r)) { /* registers are copied pair by pair */
                n = (first+i) & 1 || i+1 == width || !is_plain_leaf(s,r+1) ? 1 : 2;
                Use two = term_use(s->p,r,n);
                if (two.of->kind == TERM_JOIN) add_root(s,two.of,output,first+i);
                else add_result(s,r,n,output,first+i);
                continue;
            }
            for (n = 1; i+n < width && follows(s,lanes+i+n-1,lanes+i+n);) ++n;
            add_result(s,lanes+i,n,output,first+i);
        }
        return;
    }
    if (!is_leaf(s,u.of) && u.of->width == width && is_plain(&u,width)) {
        settle_row(s,u.of);
        add_root(s,u.of,output,first);
        return;
    }
    Term *wide = width == 4 ? widen_operation(s,&u) : NULL;
    if (wide) { add_root(s,wide,output,first); return; }
    int variable = (u.of->kind == TERM_INPUT || u.of->kind == TERM_UNIFORM) && !u.negative && !u.absolute && width > 1 && !(first & 1);
    int begin = first == s->p->output_register[output];
    int edge = variable && is_plain(&u,width), begins = variable && begin && !edge && width > 2 && !has_constant(&u,width) && is_plain(&u,2);
    for (unsigned i = 0; i < width;) {
        uint8_t lane[4] = {(uint8_t)i,(uint8_t)(i+1),0,0};
        unsigned n = (edge && width > 2) || begins ? (width-i < 2 ? 1 : 2) : width;
        Use half = n == width ? u : term_pick(&u,lane,n);
        Term *t = variable && !edge && !(begins && !i) ? copied_before(s,&half,n,(first+i) & 1) : NULL;
        if (t) { add_root(s,t,output,first+i); i += n; continue; }
        t = copy_of(s,&half,n);
        t->edge = (uint8_t)(edge || (begins && !i));
        if (!begin && t->edge) for (uint32_t k = 0; k < s->roots.count; ++k) { /* stays behind a swizzled copy that begins the output */
            const Term *x = s->roots.items[k].term;
            if (s->roots.items[k].output == output && s->roots.items[k].first == s->p->output_register[output] && x->kind == TERM_COPY && !x->edge && x->width == 2 && x->in[0].of->kind == TERM_INPUT) t->edge = 0;
        }
        t->inner = (uint8_t)!begin;
        add_root(s,t,output,first+i);
        i += n;
    }
}

/* Operations that deliver halves. */
static int is_half(const Term *t) { return t->half; }
static void make_color(Term *t) { t->color = t->half = 1; }
static int is_function(const Term *t) { return t->kind >= TERM_RCP && t->kind <= TERM_EXP; }
static int has_half_form(const Term *t) { return term_is_pair(t) || term_is_choice(t) || t->kind == TERM_TEST || term_is_mask(t) || t->kind == TERM_MAD || t->kind == TERM_FRACTION || (t->kind == TERM_DOT && (t->lanes > 2 || (t->base == BASE_HALF && t->in[0].of->base == BASE_HALF && t->in[1].of->base == BASE_HALF))); }

/* A value with two lanes in every unified register. */
static int holds_half(const Select *s, const Term *t) {
    if (is_leaf(s,t)) return t->base == BASE_HALF;
    return !t->color && t->base == BASE_HALF && (t->half || is_function(t));
}
/* Operations on halves are done in that format unless a float has to be loaded for it. */
static int is_even(const Use *u, unsigned width);
static int is_mapped(const Term *join);
static int takes_halves(const Term *t) {
    if (t->base != BASE_HALF || !(has_half_form(t) || is_function(t) || t->kind == TERM_ONE)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (t->in[k].of->base != BASE_HALF) return 0;
    return 1;
}
static void choose_format(Select *s, Term *t) {
    unsigned halves = 0, floats = 0, n = t->kind == TERM_MAD ? 2 : t->count;
    if (t->formed || is_register(s,t)) return;
    t->formed = 1;
    for (unsigned k = 0; k < t->count; ++k) choose_format(s,t->in[k].of);
    if (t->color) return;
    for (unsigned k = term_is_choice(t); k < n; ++k) {
        const Term *x = t->in[k].of;
        if (x->kind == TERM_LITERAL) continue;
        halves += (unsigned)holds_half(s,x);
        if (is_texel(x) && x->base == BASE_FLOAT && t->base == BASE_HALF) ++halves; /* it is in an internal register anyway */
        else floats += is_leaf(s,x) && x->base == BASE_FLOAT;
    }
    if (term_is_choice(t) && t->base == BASE_HALF && t->in[1].of->kind == TERM_LITERAL && t->in[2].of->kind == TERM_LITERAL) halves = 1;
    if (t->kind == TERM_JOIN && t->base == BASE_HALF && s->p->cg->fragment && is_mapped(t)) { /* a function of every lane of halves */
        t->half = 1;
        for (uint32_t i = 0; i < t->users.count && t->half; ++i) t->half = (uint8_t)takes_halves(t->users.items[i]);
        for (unsigned k = 0; k < t->count && t->half; ++k) t->half = (uint8_t)holds_half(s,t->in[k].of->in[0].of);
        return;
    }
    t->half = halves && !floats && (has_half_form(t) || t->kind == TERM_ONE);
    if (!t->half) for (unsigned k = 0; k < t->count; ++k) { /* the literals are floats then */
        Use *u = t->in+k;
        if (u->of->kind != TERM_LITERAL || u->of->base != BASE_HALF) continue;
        Ref lane[4];
        for (unsigned l = 0; l < u->of->width; ++l) lane[l] = term_literal(s->p,BASE_FLOAT,u->of->bits[l]);
        u->of = term_use(s->p,lane,u->of->width).of;
    }
}

static Term *copy_of(Select *s, const Use *u, unsigned width);
/* A dot product of two lanes of halves has a third one, which the second operand gets from a product with one. */
static void extend_dot(Select *s, Term *t) {
    if (is_register(s,t) || t->kind != TERM_DOT || !t->half || t->lanes != 2) return;
    Use u = t->in[1];
    u.lane[2] = LANE_1;
    Term *y = copy_of(s,&u,3);
    y->base = BASE_HALF;
    y->half = y->formed = 1;
    y->in[0].unified = 0;
    if (only_uniforms(u.of)) y->secondary = 1;
    t->in[1] = (Use){y,{LANE_X,LANE_Y,LANE_Z,LANE_X},0,0,0,0,0,0,NULL,0};
    t->in[0].lane[2] = LANE_0;
    t->lanes = 3;
    t->extended = 1;
}

static int is_even(const Use *u, unsigned width);
/* A mad reads halves with few swizzles, others are moved together before it. */
static void arrange_mad(Select *s, Term *t) {
    if (is_register(s,t) || t->kind != TERM_MAD || !t->half || t->width < 2) return;
    if (t->color && t->fused && t->in[0].negative && !t->in[1].negative) { /* the sign belongs to the first factor of the converted product, but only the second source takes one */
        Use x = t->in[0];
        t->in[0] = t->in[1];
        t->in[1] = x;
    }
    for (unsigned k = 0; k < 3; ++k) {
        Use *u = t->in+k, x = *u;
        if (!holds_half(s,u->of) || u->of->kind == TERM_LITERAL || is_even(u,t->width) || fits(HALF_MAD[k],u,(1u<<t->width)-1)) continue;
        x.negative = x.absolute = 0;
        Term *y = copy_of(s,&x,t->width);
        y->base = BASE_HALF;
        y->half = y->formed = 1;
        y->in[0].unified = 0;
        *u = (Use){y,{0,1,2,3},u->negative,u->absolute,0,0,0,0,NULL,0};
    }
}

/* Two operands that lie in unified registers from the start change places. */
static void exchange_halves(Select *s, Term *t) {
    if (t->extended) return;
    if (!t->half || is_register(s,t) || !(t->kind == TERM_MUL || t->kind == TERM_ADD || t->kind == TERM_DOT || t->kind == TERM_MAD)) return;
    Use *a = t->in, *b = t->in+1, x = *a;
    if (t->kind == TERM_DOT && t->color && s->color && s->color->held && ((is_leaf(s,a->of) && a->of->web == s->color) || (is_leaf(s,b->of) && b->of->web == s->color))) return;
    if (t->kind == TERM_MAD && !is_uniform(a->of) != !is_uniform(b->of)) { /* the first source names no uniform */
        if (is_uniform(b->of)) return;
        if (holds_half(s,a->of) && holds_half(s,b->of)) { *a = *b; *b = x; return; }
    }
    if (t->kind == TERM_MAD) {
        int leaf = is_leaf(s,a->of), other = is_leaf(s,b->of);
        if (leaf && holds_half(s,a->of) && !holds_half(s,b->of) && !is_uniform(b->of) && s->p->cg->fragment) { *a = *b; *b = x; return; }
        if (t->width > 1 && other && is_even(a,t->width)) return;
        if (!leaf && !other) return;
        const Term *y = leaf ? b->of : a->of;
        if (leaf != other && (y->users.count > 1 || y == t->in[2].of)) return;
    }
    if (!holds_half(s,a->of) || !holds_half(s,b->of) || a->negative || a->absolute || (t->kind == TERM_DOT && t->lanes == 3 && t->width == 4)) return;
    if (t->kind == TERM_MAD ? a->of->kind == TERM_LITERAL || b->of->kind == TERM_LITERAL : is_leaf(s,a->of) ? !is_leaf(s,b->of) : is_uniform(b->of) || t->width < 2 || !is_even(b,t->width)) return;
    if (t->count == 2 && a->of->kind == TERM_SAMPLE && b->of->kind == TERM_SAMPLE) t->reversed ^= 1;
    *a = *b;
    *b = x;
}

/* A color of constants is a copy of halves. */
static int constant_color(Select *s, const Ref *lanes, unsigned width) {
    uint32_t bits[4];
    for (unsigned l = 0; l < width; ++l) {
        if (lanes[l].of->kind != TERM_LITERAL) return 0;
        bits[l] = lanes[l].of->bits[lanes[l].lane];
    }
    int equal = 1;
    for (unsigned l = 1; l < width; ++l) equal = equal && bits[l] == bits[0];
    for (unsigned l = width; l < 4; ++l) bits[l] = equal ? bits[0] : 0;
    int repeated = bits[0] == bits[2] && bits[1] == bits[3];
    Term *t = NEW(s->cg,Term);
    t->kind = TERM_COPY;
    t->width = (uint8_t)((width+1u) & ~1u); /* registers are written whole */
    t->live = (uint8_t)((1u<<t->width)-1);
    t->count = 1;
    t->in[0] = (Use){term_constants(s->p,BASE_HALF,bits,repeated ? 2 : 4),{LANE_X,LANE_Y,repeated ? LANE_X : LANE_Z,repeated ? LANE_Y : LANE_W},0,0,1,0,0,0,NULL,0};
    make_color(t);
    t->direct = t->whole = 1;
    add_root(s,t,0,0);
    return 1;
}

static int in_order(const Use *u, unsigned width) {
    for (unsigned l = 0; l < width; ++l) if (u->lane[l] != l) return 0;
    return 1;
}
/* Lanes that one operation or register delivers with the same modifiers. */
static unsigned equal_run(const Select *s, const Ref *r, unsigned count) {
    unsigned n = 1;
    int any = is_leaf(s,r->of) || r->of->width == 1;
    while (n < count && (any || r[n].lane == r->lane+n) && r[n].of == r->of && r[n].negative == r->negative && r[n].absolute == r->absolute) ++n;
    return n;
}
static int is_mapped(const Term *join);
/* Whether the lanes of a color are single lanes of different inputs and uniforms. */
static int are_apart(const Select *s, const Ref *lanes) {
    if (only_uniforms(lanes[0].of) && only_uniforms(lanes[1].of) && only_uniforms(lanes[2].of) && only_uniforms(lanes[3].of)) return 0;
    for (unsigned l = 0; l < 4; ++l) {
        const Term *t = lanes[l].of;
        if (!is_leaf(s,t) || t->base != BASE_FLOAT || (t->kind != TERM_INPUT && t->kind != TERM_UNIFORM) || lanes[l].negative || lanes[l].absolute) return 0;
        for (unsigned k = 0; k < l; ++k) if (lanes[k].of == t) return 0;
        if (l & 1 && t->kind == TERM_UNIFORM && lanes[l-1].of->kind == TERM_UNIFORM) return 0;
    }
    return 1;
}
static Use plain_use(Term *t) { return (Use){t,{0,1,2,3},0,0,0,0,0,0,NULL,0}; }
/* A spread uniform operand of an operation that gets constant lanes is a vector with a one in these. */
static int is_even(const Use *u, unsigned width) {
    for (unsigned l = 1; l < width; ++l) if (u->lane[l] != u->lane[0]) return 0;
    return 1;
}
/* A product or sum takes the constant lanes behind its own ones. NULL when they do not fit. */
static Term *absorb(Select *s, Term *t, const uint8_t *lane, unsigned width) {
    unsigned n = t->width, spread = 2, first = 0;
    if (only_uniforms(t)) return NULL; /* the secondary program puts them together */
    if ((t->kind != TERM_MUL && t->kind != TERM_ADD) || n >= width) return NULL;
    for (unsigned k = 0; k < 2; ++k) {
        const Use *u = t->in+k;
        if (u->absolute || (u->negative && t->kind == TERM_MUL) || has_constant(u,n)) return NULL;
        if (!is_even(u,n) || (n == 1 && !only_uniforms(u->of))) continue;
        if (!only_uniforms(u->of) || spread < 2) return NULL;
        spread = k;
    }
    if (spread < 2) first = 1-spread;
    else if (n < 3) return NULL;
    else if (t->in[1].negative) first = 1;
    if (t->kind == TERM_ADD && t->in[1-first].negative) return NULL;
    for (unsigned l = n; l < width; ++l) if (t->kind == TERM_ADD && spread == 2 && lane[l] != LANE_1) return NULL;
    Term *y = NEW(s->cg,Term);
    *y = *t;
    y->width = (uint8_t)width;
    y->live = (uint8_t)((1u<<width)-1);
    Use *a = y->in+first, *b = y->in+1-first;
    if (t->kind == TERM_ADD && is_leaf(s,a->of)) a->unified = 1;
    for (unsigned l = n; l < width; ++l) {
        a->lane[l] = (uint8_t)(t->kind == TERM_ADD ? LANE_0 : lane[l]);
        b->lane[l] = (uint8_t)(t->kind == TERM_ADD ? lane[l] : LANE_1);
    }
    if (spread < 2) {
        Term *v = copy_of(s,b,width);
        if (b->of->kind == TERM_LITERAL) v->secondary = 1;
        if (t->base == BASE_HALF) v->secondary = v->half = v->formed = 1;
        *b = plain_use(v);
    }
    if (t->base == BASE_HALF) { /* the constants stay behind the first factor, ones may stand anywhere */
        int ones = t->kind == TERM_MUL;
        for (unsigned l = n; l < width; ++l) ones = ones && lane[l] == LANE_1;
        y->extended = (uint8_t)!(ones && spread == 2);
        if (first && t->kind == TERM_ADD) y->reversed = 1;
        if (first || (ones && spread < 2 && is_leaf(s,a->of))) { Use x = *a; *a = *b; *b = x; }
    }
    return y;
}
/* A color with constant lanes is a product with one, or the operation itself when the constants fit into it. NULL for other colors. */
static Term *fill_constants(Select *s, const Ref *lanes, unsigned width) { /* NULL if they stay apart */
    const Ref *first = NULL;
    Ref whole[4];
    unsigned values = 0;
    while (values < width && lanes[values].of->kind != TERM_LITERAL) ++values;
    if (values > 1 && values < width) { /* the lanes before the constants are one value */
        Use u = term_use(s->p,lanes,values);
        if (u.of->kind == TERM_JOIN && !only_uniforms(u.of)) {
            memcpy(whole,lanes,sizeof whole);
            for (unsigned l = 0; l < values; ++l) whole[l] = (Ref){u.of,u.lane[l],0,0,0};
            lanes = whole;
        }
    }
    uint8_t constant[4];
    unsigned own = 0, zeros = 0, constants = 0;
    int row = 1;
    for (unsigned l = 0; l < width; ++l) {
        const Ref *r = lanes+l;
        if (r->of->kind == TERM_LITERAL) {
            int c = cg_constant_lane(r->of->bits[0]);
            if (c < 0) return NULL;
            constant[l] = (uint8_t)c;
            zeros += !r->of->bits[0];
            ++constants;
            continue;
        }
        if (!first) first = r;
        else if (r->of != first->of || r->negative != first->negative || r->absolute != first->absolute) return NULL;
        row = row && l == own && r->lane == own;
        ++own;
    }
    if (!first || !constants || (!is_texel(first->of) && first->of->base != BASE_FLOAT && is_leaf(s,first->of))) return NULL;
    Term *of = first->of, *y;
    if (of->width == 1 && own > 1 && !lanes[0].of->bits[0] && lanes[0].of == of && (of->kind == TERM_MUL || of->kind == TERM_ADD) && !of->in[0].negative && !of->in[1].negative && !of->in[0].absolute && !of->in[1].absolute) {
        /* the lane and the constants are computed together */
        Use u = {0};
        y = NEW(s->cg,Term);
        *y = *of;
        y->width = (uint8_t)width;
        y->live = 1;
        for (unsigned l = own; l < width; ++l) {
            if (lanes[l].of->kind != TERM_LITERAL || (of->kind == TERM_ADD && constant[l] != LANE_1)) return NULL;
            y->in[0].lane[l] = (uint8_t)(of->kind == TERM_ADD ? LANE_0 : constant[l]);
            y->in[1].lane[l] = LANE_1;
            y->live |= (uint8_t)(1u<<l);
            u.lane[l] = (uint8_t)l;
        }
        for (unsigned k = 0; k < 2; ++k) y->in[k].unified = (uint8_t)is_leaf(s,y->in[k].of);
        u.of = y;
        y = copy_of(s,&u,width);
        y->in[0].unified = 0;
        make_color(y);
        return y;
    }
    if (row && !is_leaf(s,of) && of->width == own && !first->negative && !first->absolute && (y = absorb(s,of,constant,width)) != NULL) return y;
    Use u = {0};
    u.of = of;
    u.absolute = first->absolute;
    u.negative = first->negative;
    if (first->negative && zeros < constants) { /* the constants have no sign */
        Use v = u;
        for (unsigned l = 0, n = 0; l < width; ++l) if (lanes[l].of->kind != TERM_LITERAL) { v.lane[n] = lanes[l].lane; u.lane[l] = (uint8_t)n++; }
        u.of = copy_of(s,&v,own);
        u.negative = u.absolute = 0;
    } else for (unsigned l = 0; l < width; ++l) u.lane[l] = lanes[l].lane;
    for (unsigned l = 0; l < width; ++l) if (lanes[l].of->kind == TERM_LITERAL) u.lane[l] = constant[l];
    return copy_of(s,&u,width);
}
/* A value that a selection returns is a constant or one of the operands that it compares. */
static Ref origin_of(const Use *u) {
    Ref r = {u->of,u->lane[0],u->negative,u->absolute,0};
    while (r.of->kind == TERM_COPY && (r.of->moves || r.of->upper) && r.lane <= LANE_W) {
        const Use *x = r.of->in;
        r.lane = x->lane[r.lane];
        r.of = x->of;
    }
    return r;
}
static int is_compared(const Term *t, unsigned k) {
    Ref u = origin_of(t->in+k), d = origin_of(t->in);
    if (u.of->kind == TERM_ONE && u.of->count == 1 && (u.of->in[0].negative || u.of->in[0].absolute)) { /* the condition reads it with the same sign */
        const Use *x = u.of->in;
        for (unsigned i = 0; i < d.of->count && !term_is_leaf(d.of); ++i) if (d.of->in[i].of == x->of && d.of->in[i].lane[0] == x->lane[0] && d.of->in[i].negative == x->negative && d.of->in[i].absolute == x->absolute) return 1;
        return 0;
    }
    return u.of->kind == TERM_LITERAL || term_knows(d.of,d.lane,&u,0);
}
/* Whether the variable of a value is compared in a lane behind it. */
static int is_near_lane(const Term *t, unsigned k) {
    Ref u = origin_of(t->in+k), d = origin_of(t->in);
    return term_is_leaf(u.of) && term_knows(d.of,d.lane,&u,1);
}
/* A selection of values that instructions of their own provide ends a block of the program. */
static int is_masked(const Select *s, const Term *t);
static int is_block(const Select *s, const Term *t) { return term_is_choice(t) && t->base != BASE_HALF && !only_uniforms(t) && (t->masked || is_masked(s,t)); }
static int is_bounded(const Select *s, const Term *t) {
    if (is_block(s,t)) return 1;
    if (!term_is_choice(t) || t->width > 1 || t->base == BASE_HALF || only_uniforms(t)) return 0;
    if (t->place && !t->body && !term_is_block(s->p,t->place)) return 0;
    for (unsigned k = 1; k < 3; ++k) {
        const Use *u = t->in+k;
        if (u->of->kind == TERM_LITERAL) continue;
        if (u->negative || u->absolute || !(is_compared(t,k) || is_near_lane(t,k) || (is_texel(u->of) && is_leaf(s,u->of) && !u->lane[0]))) return 1;
    }
    return 0;
}
static void note_judged(const Select *s, Term *t) {
    if (is_leaf(s,t)) { t->judged = 1; return; }
    for (unsigned k = 0; k < t->count; ++k) if (t->width == 1 || is_leaf(s,t->in[k].of)) note_judged(s,t->in[k].of);
}
/* The values of a selection belong to the blocks behind its condition. */
static void note_edge(Select *s, const Term *t) {
    uint32_t place = term_opens(s->p,t->place);
    if (place > s->edge) s->edge = place;
}
static void note_bounded(Select *s, Term *t) {
    if (!is_block(s,t)) {
        s->bounded += is_bounded(s,t);
        if (is_bounded(s,t)) note_edge(s,t);
        s->near += term_is_choice(t) && t->width == 1 && (is_near_lane(t,1) || is_near_lane(t,2));
        if (term_is_choice(t) && t->width > 1 && t->base == BASE_HALF && !only_uniforms(t->in[0].of) && is_masked(s,t)) note_judged(s,t->in[0].of);
        if (term_is_choice(t) && t->width == 1 && t->base != BASE_HALF && (term_is_mask(t->in[0].of) || is_bounded(s,t)) && !only_uniforms(t->in[0].of)) note_judged(s,t->in[0].of);
        return;
    }
    ++s->blocks;
    note_edge(s,t);
    note_judged(s,t->in[0].of);
}
/* Whether t is computed in front of the last selection that ends a block. */
static int is_before(const Select *s, const Term *t) { return s->edge && t->place && t->place < s->edge; }
/* Whether t reads other lanes of the variable x than its own, which an instruction in front of the block does. */
static int turns_lanes(const Term *t, const Term *x) {
    for (unsigned k = 0; k < t->count; ++k) if (t->in[k].of == x && (t->width == 1 || !in_order(t->in+k,t->width))) return 1;
    for (uint32_t i = 0; i < t->users.count && t->width == 2; ++i) for (unsigned k = 0; k < t->users.items[i]->count; ++k) if (t->users.items[i]->in[k].of == t && t->users.items[i]->width == 4 && t->users.items[i]->kind != TERM_JOIN) return 1;
    return 0;
}
/* Whether t, which is computed in front of the last block, can move behind it with one of its variables. */
static int moves_behind(const Select *s, const Term *t);
static int is_read_late(const Select *s, const Term *x, const Term *t) {
    int before = is_before(s,t) || (t->product && t->product < s->edge && t->in[2].of != x);
    if (term_is_early(s->p,x,LANE_NONE)) return 0;
    if (is_uniform(x) || x->judged || (before && turns_lanes(t,x))) return 0;
    for (uint32_t i = 0; i < x->users.count; ++i) {
        const Term *user = x->users.items[i];
        if (user == t) continue;
        if (is_bounded(s,user)) { if (before) return 0; }
        else if (is_before(s,user) && (before ? turns_lanes(user,x) : !moves_behind(s,user))) return 0;
    }
    return 1;
}
/* An operand that other instructions compute behind the block, or that moves there. */
static int is_nested(const Select *s, const Term *x) { return !term_is_leaf(x) && !only_uniforms(x) && !is_bounded(s,x) && x->kind != TERM_GUARD && (x->width > 1 || !is_before(s,x)); }
static int moves_behind(const Select *s, const Term *t) {
    for (unsigned k = 0; k < t->count && t->width > 1; ++k) if (is_nested(s,t->in[k].of) || (term_is_leaf(t->in[k].of) && is_read_late(s,t->in[k].of,t))) return 1;
    return 0;
}
static int is_apart_kind(const Term *t) { return term_is_choice(t) || t->kind == TERM_GUARD; }
static void note_late(Select *s, Term *t) {
    if (t->kind == TERM_MUL && t->width == 4 && t->base != BASE_HALF && t->in[0].of->width == 1 && t->in[1].of->width > 1 && !term_is_leaf(t->in[0].of) && !is_apart_kind(t->in[0].of) && term_stays(s->p,t->in[0].of->place)) { /* it is spread behind the selection */
        Use x = t->in[0];
        t->in[0] = t->in[1];
        t->in[1] = x;
    }
    for (unsigned k = 0; k < t->count; ++k) if (term_is_leaf(t->in[k].of) && is_read_late(s,t->in[k].of,t)) t->reread |= 1u<<k;
}
/* Whether the value t that reader takes is new behind a discard or behind the selections. */
static int is_fresh(const Select *s, const Term *reader, unsigned k) {
    const Term *t = reader->in[k].of;
    if (t->tested || t->judged || is_uniform(t) || t->kind == TERM_QUERY || t->kind == TERM_GUARD || is_bounded(s,t)) return 0;
    if (term_is_leaf(t)) return !s->edge || reader->reread>>k & 1;
    if (t->kind == TERM_JOIN) for (unsigned k = 0; k < t->count; ++k) if (is_function(t->in[k].of)) return 1;
    if (s->blocks && t->width == 1 && is_before(s,t)) return 0;
    if (is_function(t) || t->kind == TERM_SAMPLE) return 1;
    for (unsigned k = 0; k < t->count; ++k) if (is_fresh(s,t,k) || (s->edge && is_nested(s,t->in[k].of))) return 1;
    return 0;
}
/* Behind a discard or a selection the result of an operation is a half only if one of its operands is new there. */
static int reads_old(const Select *s, const Term *t) {
    if ((!s->p->tests.count && s->bounded != 1 && !s->blocks) || t->base == BASE_HALF) return 0;
    if ((t->kind == TERM_MIN || t->kind == TERM_MAX) && t->in[1].of->kind == TERM_LITERAL && !t->in[1].of->bits[t->in[1].lane[0]]) return 0; /* zero is loaded */
    for (unsigned k = 0; k < t->count; ++k) if (is_fresh(s,t,k) || holds_half(s,t->in[k].of)) return 0;
    return 1;
}
/* Whether one lane decides for all lanes of a vector. */
static int is_masked(const Select *s, const Term *t) {
    const Use *u = t->in;
    return term_is_choice(t) && t->width > 1 && !u->of->moves && (u->of->width == 1 || (is_leaf(s,u->of) && is_even(u,t->width)));
}
static int ends_color(const Select *s, const Use *u, unsigned n) {
    const Term *of = u->of;
    if (is_block(s,of) && (term_is_mask(of->in[0].of) || !is_even(of->in+1,of->width) || !is_even(of->in+2,of->width))) return 0;
    if (term_is_choice(of) && of->width == 1 && of->base != BASE_HALF && (!is_compared(of,1) || !is_compared(of,2))) return 0;
    if (of->tested || reads_old(s,of)) {
        if (!of->tested && of->kind == TERM_MAD) u->of->outside = 1; /* its operands are read where they are */
        return 0;
    }
    return !is_leaf(s,of) && has_half_form(of) && !only_uniforms(of) && (of->width == n ? in_order(u,n) : of->width == 1 && of->kind != TERM_DOT) && !of->users.count && !u->absolute && (!u->negative || of->kind == TERM_MUL);
}
static void color_choice(Select *s, Term *t);
static int is_all_half(const Select *s, const Term *t);
static int is_bounded(const Select *s, const Term *t);
/* A selection for lane l of a color of halves. It is computed in that lane of other registers. */
static void settle_mask(Select *s, Term *t, const Term *y);
static Term *lane_choice(Select *s, const Term *of, unsigned l) {
    Term *t = NEW(s->cg,Term), *y;
    unsigned constants = of->in[1].of->kind == TERM_LITERAL && of->in[2].of->kind == TERM_LITERAL;
    *t = *of;
    t->width = 4;
    t->live = (uint8_t)(1u<<l);
    t->alone_at = (uint8_t)(l+1);
    for (unsigned k = 0; k < 3; ++k) memset(t->in[k].lane,of->in[k].lane[0],4);
    if (constants || of->base == BASE_HALF) {
        t->base = BASE_HALF;
        t->half = t->formed = 1;
        t->live = (uint8_t)(3u<<(l & 2));
    }
    Use *c = t->in;
    int half = is_all_half(s,c->of), converted = 0;
    if (term_is_mask(c->of)) {
        settle_mask(s,c->of,t);
        memset(c->lane,c->of->mask_lane-1,4);
        half = is_half(c->of);
        converted = t->half && !half;
    }
    if (half && is_leaf(s,c->of) && c->lane[0] == l && !c->negative && !c->absolute) {
        for (unsigned k = 0; k < 4; ++k) c->lane[k] = (uint8_t)k;
        c->unified = 1;
    } else {
        y = copy_of(s,c,4);
        y->moves = 1;
        y->live = (uint8_t)(1u<<l);
        if (half || converted) {
            y->base = BASE_HALF;
            y->half = y->formed = 1;
            y->in[0].unified = (uint8_t)half;
        }
        if (converted) {
            y->moves = 0;
            y->live = (uint8_t)(3u<<(l & 2));
        }
        *c = plain_use(y);
    }
    if (t->half) for (unsigned k = 1; k < 3; ++k) if (t->in[k].of->kind == TERM_LITERAL) {
        Ref lane = term_literal(s->p,BASE_HALF,t->in[k].of->bits[t->in[k].lane[0]]);
        t->in[k].of = term_use(s->p,&lane,1).of;
        memset(t->in[k].lane,0,4);
    }
    return t;
}
static int is_lane_choice(const Select *s, const Ref *lanes, unsigned l);
static int takes_texel(const Ref *lanes);
/* Texels and operations on halves write their lanes of a color on their own. */
static int is_half_function(const Term *t) { return is_function(t) && t->base == BASE_HALF && t->in[0].of->base == BASE_HALF && !only_uniforms(t); }
static int is_own_lane(const Select *s, const Term *t) { return is_texel(t) || is_half_function(t) || (!is_leaf(s,t) && t->base == BASE_HALF && has_half_form(t) && !only_uniforms(t)); }
/* Whether a selection stands alone in lane l of a color, beside lanes that are halves. */
static int is_lane_choice(const Select *s, const Ref *lanes, unsigned l) {
    const Term *t = lanes[l].of;
    if (!term_is_choice(t) || t->width > 1 || is_bounded(s,t) || t->users.count || lanes[l].negative || lanes[l].absolute) return 0;
    if (only_uniforms(t) && (t->in[1].of->kind != TERM_LITERAL || t->in[2].of->kind != TERM_LITERAL)) return 0;
    for (unsigned k = 0; k < 4; ++k) if (k != l && (lanes[k].of == t || !is_own_lane(s,lanes[k].of))) return 0;
    if (l == LANE_W && takes_texel(lanes)) return 0;
    return 1;
}
/* Lanes first.. of a color from a uniform, which the secondary program turns into halves in the same places. */
static Use packed_uniform(Select *s, const Use *u, unsigned first, unsigned n) {
    Use x = *u, y = *u;
    unsigned low = first & ~1u;
    Term *t;
    x.negative = x.absolute = 0;
    for (unsigned l = first; l-- > low;) memmove(x.lane+1,x.lane,3), x.lane[0] = (uint8_t)(x.lane[1] & 1 ? x.lane[1]-1 : x.lane[1]);
    t = copy_of(s,&x,first-low+n);
    t->base = BASE_HALF;
    t->secondary = t->half = t->formed = 1;
    if (low) { /* in the upper half */
        for (unsigned l = 4; l-- > low;) t->in[0].lane[l] = t->in[0].lane[l-low];
        t->width = (uint8_t)(first+n);
        t->live = (uint8_t)(((1u<<t->width)-1) & ~((1u<<low)-1));
    }
    y.of = t;
    for (unsigned l = 0; l < n; ++l) y.lane[l] = (uint8_t)(first+l);
    return y;
}
/* The lanes of a color are computed by the operations behind them when these have no other readers.
 * Texels are converted on their own, all other lanes together. */
/* Whether a selection of vectors by one lane is computed for t. */
static int is_behind_block(const Select *s, const Term *t, unsigned depth) {
    if (is_leaf(s,t) || !depth) return 0;
    if (t->kind == TERM_GUARD || is_block(s,t) || (s->bounded == 1 && is_bounded(s,t))) return 1;
    for (unsigned k = 0; k < t->count; ++k) if (is_behind_block(s,t->in[k].of,depth-1)) return 1;
    return 0;
}
/* The first three lanes are one operation on leaves that gives halves. */
static int is_simple_color(const Select *s, const Ref *lanes) {
    Use u = term_use(s->p,lanes,3);
    const Term *t = u.of;
    if (!ends_color(s,&u,3)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (!is_leaf(s,t->in[k].of)) return 0;
    return 1;
}
static int is_all_half(const Select *s, const Term *t) {
    if (is_leaf(s,t) || t->base != BASE_HALF) return t->base == BASE_HALF;
    for (unsigned k = 0; k < t->count; ++k) if (t->in[k].of->kind != TERM_LITERAL && !is_all_half(s,t->in[k].of)) return 0;
    return 1;
}
/* A selection that ends in the color. */
static void settle_masked(Select *s, Term *t);
/* The condition of a selection of halves stays a float. */
static void restore_condition(Term *t) {
    Use *u = t->in;
    if (u->of->kind != TERM_COPY || u->of->base != BASE_HALF || u->of->moves || u->negative || u->absolute || u->of->in[0].of->base != BASE_FLOAT || !only_uniforms(u->of)) return;
    if (!is_even(u,t->width)) return;
    unsigned lane = u->of->in[0].lane[u->lane[0]];
    *u = u->of->in[0];
    memset(u->lane,(int)lane,4);
}
static void color_choice(Select *s, Term *t) {
    restore_condition(t);
    Use *u = t->in;
    int spread = is_masked(s,t), vectors = spread && (!is_even(u+1,t->width) || !is_even(u+2,t->width));
    if (spread && (term_is_mask(u->of) || vectors)) settle_masked(s,t);
    else if (spread) { /* the condition is read without a swizzle */
        Term *y = copy_of(s,u,t->width);
        y->moves = 1;
        if (is_all_half(s,u->of)) {
            y->base = BASE_HALF;
            y->half = y->formed = 1;
            y->in[0].unified = 1;
        } else if (u[1].of == u->of || u[2].of == u->of) y->in[0].unified = 0;
        else if (u->of->width > 1) y->in[0].unified = 1;
        *u = plain_use(y);
    }
    for (unsigned k = 1; k < 3; ++k) {
        const Term *other = u[3-k].of;
        Ref lane[4];
        if (!only_uniforms(u[k].of)) continue;
        if (u[k].of->kind == TERM_LITERAL && (other->kind == TERM_LITERAL || is_all_half(s,other))) { /* a constant of halves */
            for (unsigned l = 0; l < u[k].of->width; ++l) lane[l] = term_literal(s->p,BASE_HALF,u[k].of->bits[l]);
            u[k].of = term_use(s->p,lane,u[k].of->width).of;
        }
    }
}
/* Lanes first.. of the color are copies of a register with halves. */
static Term *add_lanes(Select *s, const Use *u, unsigned lanes, Term *after) {
    Term *t = copy_of(s,u,4);
    t->after = after;
    t->live = (uint8_t)lanes;
    t->sparse = 1;
    t->in[0].unified = 1;
    make_color(t);
    t->direct = t->whole = 1;
    add_root(s,t,0,0);
    return t;
}
/* Uniform lanes between those of one texel of halves: the secondary program puts them together in their places. */
static int add_mixed(Select *s, const Ref *lanes) {
    Term *texel = NULL, *t;
    Ref row[4];
    unsigned at[4], n = 0, mask = 0, held = 0, lost = 0, kept = 0;
    for (unsigned l = 0; l < 4; ++l) {
        const Ref *r = lanes+l;
        if (r->negative || r->absolute || r->of->kind == TERM_LITERAL) return 0;
        if (only_uniforms(r->of)) {
            if (r->of->base != BASE_FLOAT || !term_is_leaf(r->of)) return 0;
            at[n] = l;
            row[n++] = *r;
            mask |= 1u<<l;
        } else if (r->of->base != BASE_HALF || (r->of->kind != TERM_QUERY && r->of->kind != TERM_SAMPLE) || (texel && texel != r->of)) return 0;
        else {
            texel = r->of;
            held |= (unsigned)(r->lane == l)<<l;
            kept |= 1u<<r->lane;
        }
    }
    if (!texel || n < 2 || mask == 3 || mask == 7 || (mask == 12 && lanes->lane == LANE_X && lanes[1].lane == LANE_Y)) return 0; /* one run of lanes */
    Use u = term_use(s->p,row,n), x = u;
    memset(x.lane,LANE_X,4);
    for (unsigned k = 0; k < n; ++k) x.lane[at[k]] = u.lane[k];
    t = copy_of(s,&x,4);
    t->base = BASE_HALF;
    t->secondary = t->half = t->formed = 1;
    t->live = (uint8_t)(mask | (mask & 12 ? 12 : 0));
    x = plain_use(t);
    lost = kept & mask;
    int ready = (held | mask) == 15, turned = !(mask & 1) && !ready, place = mask != 13 && (ready || turned || (held && !lost));
    if (place) {
        s->color = leaf_web(s,texel);
        s->color->result = 1;
        if (texel->kind == TERM_QUERY) {
            s->p->color = s->color;
            s->color->used = 1;
        } else {
            s->color->bank = BANK_PA;
            texel->direct = 1;
            add_root(s,texel,0,0);
        }
        s->color->held |= (uint8_t)held;
    }
    u = plain_use(texel);
    for (unsigned l = 0; l < 4; ++l) u.lane[l] = lanes[l].of == texel ? lanes[l].lane : LANE_X;
    if (turned) {
        int all = cg_find_order(u.lane,mask);
        if (mask == 12 || mask == 14) all = 0; /* only the first word */
        t = add_lanes(s,&u,all ? 15 : mask & 12 && mask & 4 && mask & 8 ? 3 : 13,NULL);
        add_lanes(s,&x,mask,t);
        return 1;
    }
    t = add_lanes(s,&x,place ? ready || held & 12 ? mask : mask | 12 : mask == 13 ? 13 : 15,texel->kind == TERM_SAMPLE ? texel : NULL);
    if (!ready || !place) add_lanes(s,&u,15 & ~mask,t);
    return 1;
}
/* A selection for the last lane loads another lane of the texel that provides the first three, so that they are loaded, too. */
static int takes_texel(const Ref *lanes) {
    const Term *t = lanes[3].of, *x = lanes->of;
    if (!term_is_choice(t) || t->width > 1 || t->base != BASE_FLOAT || !term_is_mask(t->in[0].of) || only_uniforms(t->in[0].of) || !is_texel(x) || x->base != BASE_FLOAT) return 0;
    for (unsigned l = 0; l < 3; ++l) if (lanes[l].of != x || lanes[l].lane != l || lanes[l].negative || lanes[l].absolute) return 0;
    for (unsigned k = 1; k < 3; ++k) if (t->in[k].of->kind == x->kind && t->in[k].of->leaf == x->leaf && t->in[k].lane[0] & 1) return 1;
    return 0;
}
/* Registers that the variables behind t need at once. */
static unsigned register_need(const Term *t) {
    unsigned most = 0, equal = 0;
    if (only_uniforms(t)) return 0;
    if (term_is_leaf(t) || t->kind == TERM_SAMPLE) return 1;
    for (unsigned k = 0; k < t->count; ++k) {
        unsigned n = register_need(t->in[k].of), seen = 0;
        for (unsigned j = 0; j < k; ++j) seen |= t->in[j].of == t->in[k].of;
        if (!n || seen) continue;
        equal = n == most;
        if (n > most) most = n;
        most += equal;
    }
    return most;
}
/* The color cannot begin with a texel when an operation on floats comes before it. */
static int follows_operation(const Select *s, const Ref *lanes, unsigned width) {
    if (lanes->of->kind == TERM_SAMPLE && !lanes->lane) return 0;
    for (unsigned l = 0; l < width; ++l) {
        const Term *t = lanes[l].of;
        if (!is_leaf(s,t) && t->kind != TERM_SAMPLE && t->width > 1 && t->base != BASE_HALF && register_need(t) > 1) return 1;
        if (!is_leaf(s,t) && t->kind != TERM_SAMPLE && !l && t->base != BASE_HALF && register_need(t) > 1) return 1;
    }
    return 0;
}
/* Two lanes that are written into the first word of a register pair. */
static Term *store_word(Select *s, const Use *u, int half) {
    Term *t = copy_of(s,u,2);
    if (half) {
        t->base = BASE_HALF;
        t->half = t->formed = 1;
    }
    t->split = t->stored = 1;
    return t;
}
/* Lanes of a value for the color. The upper word beside the first lane alone is written on its own. */
static Term *add_part(Select *s, const Use *u, unsigned lanes, unsigned written, int unified, Term *after) {
    Term *t;
    if (lanes == 13) {
        Use x = *u;
        x.lane[0] = u->lane[2];
        x.lane[1] = u->lane[3];
        t = store_word(s,&x,1);
        t->in[0].unified = (uint8_t)unified;
        x = plain_use(t);
        x.lane[2] = LANE_X;
        x.lane[3] = LANE_Y;
        after = add_lanes(s,&x,12,after);
        after->moves = 2;
        written &= 3;
        if (!written) return after;
    }
    t = add_lanes(s,u,written,after);
    t->in[0].unified = (uint8_t)unified;
    return t;
}
/* Lanes of a texel of halves beside those of a float variable and constants. The floats are packed together, and the
 * halves lie in their place already or are moved there: behind the floats, or in front of them with the first lane. */
static int add_halves(Select *s, const Ref *lanes) {
    const Term *half = NULL, *value = NULL;
    unsigned mask = 0, held = 0, constants = 0;
    uint32_t first = s->tops.count;
    Use h = {0}, x = {0};
    for (unsigned l = 0; l < 4; ++l) {
        const Ref *r = lanes+l;
        if (r->negative || r->absolute) return 0;
        if (r->of->kind == TERM_LITERAL) {
            int c = cg_constant_lane(r->of->bits[r->lane]);
            if (c < 0) return 0;
            x.lane[l] = (uint8_t)c;
            ++constants;
        } else if (r->of->kind == TERM_QUERY && r->of->base == BASE_HALF && (!half || half == r->of)) {
            half = r->of;
            h.of = r->of;
            h.lane[l] = r->lane;
            mask |= 1u<<l;
            held |= (unsigned)(r->lane == l)<<l;
        } else if (r->of->kind == TERM_INPUT && r->of->base == BASE_FLOAT && (!value || value == r->of)) {
            value = r->of;
            x.of = r->of;
            x.lane[l] = r->lane;
        } else return 0;
    }
    if (!half || !value || half->tested) return 0;
    unsigned floats = 15u & ~mask, low = floats & 1 ? 0 : floats & 2 ? 1 : floats & 4 ? 2 : 3;
    int there = held == mask || (mask == 13 && held & 1), ahead = mask & 1 && !there;
    Term *t = NULL;
    if (there) {
        s->p->color = s->color = leaf_web(s,h.of);
        s->color->result = s->color->used = 1;
        s->color->held |= (uint8_t)held;
    }
    unsigned least = LANE_X; /* the first lane of the register pair that holds what is read */
    for (unsigned l = 0; l < 4; ++l) if (floats>>l & 1 && x.lane[l] <= LANE_W && x.lane[l] < LANE_Z) least = LANE_NONE;
    least = least == LANE_X ? LANE_Z : LANE_X;
    if (ahead || (there && mask == 13)) {
        unsigned written = mask | (mask & 12 ? 12 : 2);
        if (mask == 1) h.lane[1] = h.lane[0];
        else if (mask & 12 && mask != 13 && cg_find_order(h.lane,floats)) written = 15;
        t = add_part(s,&h,mask,there ? 0 : mask == 13 ? 3 : written,1,NULL);
    }
    x.unified = 1;
    if (constants && (floats == 3 || floats == 12)) { /* one word of the color */
        Use u = x;
        if (floats == 12) { u.lane[0] = x.lane[2]; u.lane[1] = x.lane[3]; }
        u.lane[2] = u.lane[3] = LANE_X;
        Term *y = store_word(s,&u,0);
        y->sparse = floats == 12 && (u.lane[0] == LANE_X || u.lane[1] == LANE_X);
        x = plain_use(y);
        for (unsigned l = 0; l < 4; ++l) x.lane[l] = (uint8_t)(l & 1);
        constants = 0;
    } else if (constants) {
        for (unsigned l = 0; l < 4; ++l) if (mask>>l & 1) x.lane[l] = (uint8_t)(floats == 7 ? l : x.lane[low]);
        Term *y = copy_of(s,&x,4);
        y->live = (uint8_t)floats;
        y->sparse = 1;
        x = plain_use(y);
        for (unsigned l = 0; l < 4; ++l) if (mask>>l & 1) x.lane[l] = (uint8_t)low;
    } else for (unsigned l = 0; l < 4; ++l) if (mask>>l & 1) x.lane[l] = (uint8_t)least;
    t = add_part(s,&x,floats,there || ahead || !(floats & 12) ? floats : floats | 12,!constants,t);
    if (!there && !ahead) {
        for (unsigned l = 0; l < 4; ++l) if (!(mask>>l & 1)) h.lane[l] = h.lane[mask & 2 ? 1 : mask & 4 ? 2 : 3];
        add_lanes(s,&h,mask,t);
    }
    for (uint32_t i = first; i < s->tops.count; ++i) s->tops.items[i]->sparse = 2;
    return 1;
}

/* A multiply-add of halves writes two lanes, so a product with ones puts its value behind three lanes of a texel. */
static int add_last_mad(Select *s, const Ref *lanes) {
    const Term *y = lanes[3].of, *half = lanes->of;
    if (y->kind != TERM_MAD || y->base != BASE_HALF || y->width != 1 || only_uniforms(y) || lanes[3].negative || lanes[3].absolute) return 0;
    if (half->kind != TERM_QUERY || half->base != BASE_HALF || half->tested || equal_run(s,lanes,3) != 3 || lanes->negative || lanes->absolute) return 0;
    Use u = term_use(s->p,lanes,3);
    u.lane[3] = LANE_1;
    if (!in_order(&u,3)) {
        Term *x = copy_of(s,&u,4);
        x->half = x->formed = 1;
        x->in[0].unified = 1;
        x->after = lanes[3].of;
        u = plain_use(x);
    }
    u.unified = 1;
    Term *t = NEW(s->cg,Term);
    for (unsigned k = 0; k < y->count; ++k) if (y->in[k].of->kind == TERM_LITERAL && y->in[k].of->width == 1) { /* the last lane reads a literal from the upper half of its word */
        uint32_t bits[2] = {0,y->in[k].of->bits[0]};
        lanes[3].of->in[k].of = term_constants(s->p,BASE_HALF,bits,2);
        lanes[3].of->in[k].lane[0] = LANE_Y;
    }
    t->kind = TERM_MUL;
    t->base = BASE_HALF;
    t->width = 4;
    t->count = 2;
    t->live = 15;
    t->in[0] = (Use){lanes[3].of,{LANE_1,LANE_1,LANE_1,LANE_X},0,0,1,0,0,0,NULL,0};
    t->in[1] = u;
    t->extended = 1;
    make_color(t);
    t->direct = t->whole = 1;
    add_root(s,t,0,0);
    return 1;
}
/* Lanes of half texels in front of the lanes of one operation, some of them not in their place: they are moved first.
 * The result is the number of these lanes. */
static unsigned moves_ahead(const Select *s, const Ref *lanes) {
    const Term *half = lanes->of;
    unsigned n = 0, moved = 0;
    if (half->kind != TERM_QUERY || half->base != BASE_HALF || half->tested) return 0;
    for (; n < 4 && lanes[n].of == half; ++n) {
        if (lanes[n].negative || lanes[n].absolute) return 0;
        moved += lanes[n].lane != n;
    }
    if (n == 4 || !moved) return 0;
    const Term *t = lanes[n].of;
    if (is_leaf(s,t) || t->kind == TERM_SAMPLE || term_is_choice(t) || t->kind == TERM_GUARD || only_uniforms(t)) return 0;
    for (unsigned l = n; l < 4; ++l) if (lanes[l].of != t) return 0;
    return n;
}
/* Copies lanes of a half texel into the register of the same or of another one, which may be the color. */
static Term *gather_part(Select *s, Term *base, const Use *u, unsigned mask, int word, Term *after) {
    Term *t = copy_of(s,u,4);
    t->live = (uint8_t)mask;
    t->sparse = 2;
    t->moves = word ? 2 : 0;
    t->in[0].unified = 1;
    t->half = t->formed = t->direct = t->whole = 1;
    if (leaf_web(s,base) == s->color) t->color = 1;
    else t->web = base->web;
    t->after = after;
    add_root(s,t,0,0);
    return t;
}
/* Lanes of two half texels are put together in the register of one of them, so that one instruction reads all of them.
 * Changes the lanes and returns the last copy, or NULL. The register is the color when that needs nothing else. */
static Term *gather_texels(Select *s, Ref *lanes) {
    Use of[2] = {{0},{0}};
    unsigned mask[2] = {0,0}, words[2] = {0,0}, there[2] = {1,1}, count = 0;
    for (unsigned l = 0; l < 4; ++l) {
        const Ref *r = lanes+l;
        if (r->negative || r->absolute) return NULL;
        if (r->of->kind == TERM_LITERAL) {
            int c = cg_constant_lane(r->of->bits[r->lane]);
            if (c < 0) return NULL;
            for (unsigned k = l+1; k < 4 && c != LANE_0; ++k) if (lanes[k].of->kind != TERM_LITERAL) return NULL; /* the SDK loses these constants */
            continue;
        }
        if (r->of->kind != TERM_QUERY || r->of->base != BASE_HALF || r->of->tested) return NULL;
        unsigned k = !of[0].of || of[0].of == r->of ? 0 : 1;
        if (of[k].of && of[k].of != r->of) return NULL;
        of[k].of = r->of;
        of[k].lane[l] = r->lane;
        mask[k] |= 1u<<l;
        words[k] |= 1u<<(r->lane>>1);
        there[k] = there[k] && r->lane == l;
        ++count;
    }
    if (!of[1].of || !(mask[0] & 1)) return NULL;
    Term *t = NULL;
    if (words[0] != 3 && words[1] != 3) { /* one word of each */
        unsigned a = words[0]>>1, b = words[1]>>1, base = a && b && !(count == 4 && there[0]);
        int natural = count == 4;
        for (unsigned l = 0; l < 4; ++l) if (lanes[l].of->kind != TERM_LITERAL) {
            lanes[l].lane = (uint8_t)((lanes[l].lane & 1)+(lanes[l].of == of[1].of ? 2 : 0));
            natural = natural && lanes[l].lane == l;
        }
        s->tail = of[1].of;
        if (natural) {
            s->p->color = s->color = leaf_web(s,of[base].of);
            s->color->result = s->color->used = 1;
        }
        for (unsigned l = 0; l < 4; ++l) {
            of[0].lane[l] = (uint8_t)(2*a+(l & 1));
            of[1].lane[l] = (uint8_t)(2*b+(l & 1));
            if (lanes[l].of->kind != TERM_LITERAL) lanes[l].of = of[base].of;
        }
        if (a) t = gather_part(s,of[base].of,of,3,1,NULL);
        return base ? t : gather_part(s,of[0].of,of+1,12,1,t);
    }
    if ((count == 3 && lanes[3].of->kind != TERM_LITERAL) || count < 3 || (count == 4 && ((there[0] && !there[1]) || mask[0] == 13))) return NULL;
    unsigned base = !there[0], filled;
    for (unsigned l = 0; l < 4 && !there[1]; ++l) if (mask[1]>>l & 1 && mask[0]>>of[1].lane[l] & 1) base = 0; /* a lane that is needed later */
    s->tail = of[1].of;
    if (count == 4) {
        s->p->color = s->color = leaf_web(s,of[base].of);
        s->color->result = s->color->used = 1;
        if (there[base]) s->color->held |= (uint8_t)mask[base];
    }
    if (!there[0]) {
        filled = mask[0];
        if (base) filled |= there[1] && count == 3 && filled == 5 ? 8 : 0;
        else if (filled == 1) { filled = 3; of[0].lane[1] = of[0].lane[0]; }
        else if (filled != 3) filled = cg_find_order(of[0].lane,15u & ~filled) || filled != 5 ? 15 : 13;
        t = gather_part(s,of[base].of,of,filled,0,NULL);
    }
    if (!base || !there[1]) {
        filled = mask[1];
        if (count == 3 && filled & 4) filled |= 8;
        if (filled == 12 && count == 3) of[1].lane[3] = of[1].lane[2];
        t = gather_part(s,of[base].of,of+1,filled,0,t);
    }
    for (unsigned l = 0; l < count; ++l) lanes[l] = (Ref){of[base].of,(uint8_t)l,0,0,0};
    return t;
}
static void add_color(Select *s, const Ref *lanes, unsigned width) {
    unsigned n = 1, whole = 0;
    Ref together[4];
    if (width == 4) {
        memcpy(together,lanes,sizeof together);
        Term *last = gather_texels(s,together);
        if (last) {
            if (s->color) return;
            Use u = {0};
            int constants = 0;
            for (unsigned l = 0; l < 4; ++l) {
                int literal = together[l].of->kind == TERM_LITERAL;
                if (!literal) u.of = together[l].of;
                u.lane[l] = literal ? (uint8_t)cg_constant_lane(together[l].of->bits[together[l].lane]) : together[l].lane;
                constants |= literal;
            }
            Term *t = copy_of(s,&u,4);
            t->in[0].unified = 1;
            t->after = last;
            t->kept = constants && last->moves != 2; /* ones come first only when whole words were put together */
            make_color(t);
            t->direct = t->whole = 1;
            add_root(s,t,0,0);
            return;
        }
    }
    if (width == 4 && lanes->of->kind == TERM_GUARD && lanes->of->base == BASE_HALF && equal_run(s,lanes,4) == 4 && !lanes->lane && lanes[3].lane == LANE_W && !lanes->negative && !lanes->absolute) {
        Term *t = lanes->of; /* both parts write the color */
        if (t->web) {
            s->p->color = s->color = t->web;
            s->color->result = s->color->used = 1;
        }
        for (unsigned k = 0; k < 3; ++k) {
            Term *x = k ? t->in[k].of : t;
            make_color(x);
            x->direct = x->whole = 1;
        }
        add_root(s,t,0,0);
        return;
    }
    if (width == 4 && (add_mixed(s,lanes) || add_halves(s,lanes) || add_last_mad(s,lanes))) return;
    unsigned ahead = width == 4 ? moves_ahead(s,lanes) : 0;
    if (width == 4 && equal_run(s,lanes,3) == 3 && lanes->of->kind == TERM_MAD) { /* a multiply-add of halves writes the fourth lane as well */
        Use u = term_use(s->p,lanes,3);
        whole = (unsigned)ends_color(s,&u,3);
    }
    for (unsigned i = 0; i < width && !s->color && !whole && !ahead; ++i) { /* halves that are in their place already */
        Term *of = lanes[i].of;
        if (of->kind == TERM_SAMPLE && of->base == BASE_HALF && lanes[i].lane == i) break;
        int there = 1; /* all its lanes */
        for (unsigned l = 0; l < width; ++l) {
            const Use *u = is_half_function(lanes[l].of) ? lanes[l].of->in : NULL; /* it reads the texel while the color is written */
            there = there && (lanes[l].of != of || lanes[l].lane == l) && !(u && u->of == of && u->lane[0] != l);
        }
        if (there && (of->kind == TERM_QUERY || of->kind == TERM_INPUT) && of->base == BASE_HALF && !lanes[i].negative && !lanes[i].absolute) {
            s->p->color = s->color = leaf_web(s,of);
            s->color->result = s->color->used = 1;
        }
    }
    if (whole && is_texel(lanes[3].of) && lanes[3].of->base == BASE_HALF && lanes->of->base == BASE_HALF && lanes[3].lane == LANE_W && !lanes[3].negative && !lanes[3].absolute) {
        Term *t = NEW(s->cg,Term); /* the multiply-add writes all lanes, so a product puts both together */
        t->kind = TERM_MUL;
        t->base = BASE_HALF;
        t->width = 4;
        t->count = 2;
        t->live = 15;
        t->in[0] = (Use){lanes[3].of,{LANE_1,LANE_1,LANE_1,LANE_W},0,0,1,0,0,0,NULL,0};
        t->in[1] = (Use){lanes[0].of,{lanes[0].lane,lanes[1].lane,lanes[2].lane,LANE_1},lanes->negative,lanes->absolute,1,0,0,0,NULL,0};
        t->extended = 1;
        make_color(t);
        t->direct = t->whole = 1;
        add_root(s,t,0,0);
        return;
    }
    if (width == 4 && lanes[3].of->kind == TERM_QUERY && lanes[3].of != lanes->of) { /* the last lane counts first unless one operation is all that lies below it */
        const Term *t = lanes->of;
        int simple = !is_leaf(s,t) && term_is_pair(t) && equal_run(s,lanes,3) == 3 && lanes[3].lane == LANE_W;
        for (unsigned k = 0; k < t->count && simple; ++k) simple = is_leaf(s,t->in[k].of);
        if (!simple) s->tail = lanes[3].of;
    }
    Term *filled = fill_constants(s,lanes,width);
    if (filled) {
        if (filled->base != BASE_HALF && !filled->color) {
            Use u = plain_use(filled);
            filled = copy_of(s,&u,width);
            filled->in[0].unified = 0;
        } else if (filled->kind == TERM_ONE) filled->in[0].unified = 1;
        make_color(filled);
        filled->direct = filled->whole = 1;
        add_root(s,filled,0,0);
        return;
    }
    if (width == 4 && are_apart(s,lanes)) { /* two halves of two lanes each */
        for (unsigned h = 0; h < 4; h += 2) {
            Term *t = NEW(s->cg,Term);
            t->kind = TERM_COPY;
            make_color(t);
            t->width = t->count = 2;
            t->live = 3;
            t->direct = t->whole = 1;
            for (unsigned k = 0; k < 2; ++k) t->in[k] = (Use){lanes[h+k].of,{lanes[h+k].lane,lanes[h+k].lane,0,0},0,0,1,0,0,0,NULL,0};
            add_root(s,t,0,h);
        }
        return;
    }
    if (constant_color(s,lanes,width)) return;
    int covered = width == 4 && term_is_choice(lanes[0].of) && lanes[0].of->base == BASE_HALF && lanes[0].of->width == 3 && !only_uniforms(lanes[0].of) && (lanes[0].of->masked || is_masked(s,lanes[0].of)); /* it writes the last lane as well */
    Term *texel = NULL;
    covered = covered || follows_operation(s,lanes,width);
    for (unsigned i = 0; i < width && !s->color && !whole && !covered; ++i) { /* a texel that the program reads into the register of the color */
        Term *of = lanes[i].of;
        if (of->kind != TERM_SAMPLE || of->base != BASE_HALF || only_uniforms(of) || lanes[i].lane != i || lanes[i].negative || lanes[i].absolute) continue;
        s->color = leaf_web(s,of);
        s->color->bank = BANK_PA;
        s->color->result = 1;
        of->direct = 1;
        for (unsigned l = 0; l < width && !of->after; ++l) if (lanes[l].of != of && lanes[l].of->kind == TERM_SAMPLE) of->after = lanes[l].of; /* it is the last one */
        texel = of;
        add_root(s,of,0,0);
    }
    int halves = 0; /* the other lanes are halves, so uniforms become halves as well */
    for (unsigned l = 0; l < width; ++l) {
        const Term *x = lanes[l].of;
        if (x->kind != TERM_LITERAL && x->base == BASE_FLOAT && only_uniforms(x)) continue;
        if ((x->base != BASE_HALF && !(is_texel(x) && x->tested)) || x->kind == TERM_LITERAL) { halves = 0; break; }
        halves = 1;
    }
    Term *part = NULL;
    int besides = 0; /* halves of a texel that lie or are moved beside an operation */
    for (unsigned l = 0; l < width && width == 4; ++l) besides = besides || lanes[l].of->kind == TERM_QUERY;
    if (ahead) {
        Use u = term_use(s->p,lanes,ahead);
        const Term *t = lanes[ahead].of;
        for (unsigned l = ahead; l < 4; ++l) u.lane[l] = u.lane[0];
        if (ahead == 3 && !cg_find_order(u.lane,8)) u.lane[3] = LANE_X;
        part = add_part(s,&u,(1u<<ahead)-1,ahead == 1 ? 3 : ahead == 2 ? 3 : t->base == BASE_HALF ? 7 : 15,1,NULL);
        part->sparse = 2;
        for (unsigned k = 0; k < t->count; ++k) if (!is_leaf(s,t->in[k].of) && !only_uniforms(t->in[k].of)) part->after = t->in[k].of; /* behind what the operation reads */
    }
    int joined = width == 4 && takes_texel(lanes), mixed = 0; /* other lanes than those of half texels */
    for (unsigned l = 0; l < width; ++l) mixed = mixed || (!(halves && only_uniforms(lanes[l].of)) && (!is_texel(lanes[l].of) || lanes[l].of->base != BASE_HALF));
    for (unsigned i = ahead; i < width; i += n) {
        const Ref *r = lanes+i;
        Term *of = r->of, *t;
        unsigned same = equal_run(s,r,width-i);
        n = same;
        if (joined) n = 4;
        if (!is_own_lane(s,of)) while (i+n < width && !is_own_lane(s,r[n].of)) ++n;
        Use u = term_use(s->p,r,n);
        if (same == n && n == 4 && !is_leaf(s,of) && term_is_choice(of) && only_uniforms(of) && of->in[1].of->kind == TERM_LITERAL && of->in[2].of->kind == TERM_LITERAL && !u.negative && !u.absolute) { /* the secondary program computes halves */
            Term *y = NEW(s->cg,Term);
            *y = *of;
            y->base = BASE_HALF;
            y->half = y->formed = 1;
            y->width = (uint8_t)n;
            y->live = 15;
            if (of->width != n) for (unsigned k = 0; k < y->count; ++k) memset(y->in[k].lane,of->in[k].lane[0],n);
            color_choice(s,y);
            u = plain_use(y);
            of = y;
        }
        if (halves && of->base == BASE_FLOAT && !is_texel(of) && !of->alone_at) u = packed_uniform(s,&u,i,n);
        if (i == 3 && n == 1 && is_texel(of) && (of->tested || is_behind_block(s,lanes[0].of,8)) && of->base == BASE_FLOAT && !u.negative && !u.absolute && !is_leaf(s,lanes[0].of) && !only_uniforms(lanes[0].of) && !is_simple_color(s,lanes)) { /* the texel becomes a half first */
            Term *y = copy_of(s,&u,1);
            y->base = BASE_HALF;
            y->half = y->formed = 1;
            y->in[0].unified = 1;
            u = plain_use(y);
            of = y;
        }
        if (width == 4 && n == 1 && i > 1 && is_lane_choice(s,lanes,i)) {
            int secondary = only_uniforms(of);
            of = lane_choice(s,of,i);
            of->secondary = of->in[0].of->secondary = (uint8_t)secondary;
            u = plain_use(of);
            u.lane[0] = (uint8_t)i;
        }
        int there = is_leaf(s,of) && of->web && of->web == s->color;
        for (unsigned l = 0; l < n; ++l) there = there && r[l].lane == i+l && !r[l].negative && !r[l].absolute;
        if (there) { s->color->held |= (uint8_t)(((1u<<n)-1)<<i); continue; }
        if (same < n) t = copy_of(s,&u,n);
        else if (texel && texel == lanes->of && !is_leaf(s,of) && of->base == BASE_FLOAT && of->width == n && !only_uniforms(of) && !u.negative && !u.absolute && !has_constant(&u,n) && !term_is_choice(of) && of->kind != TERM_GUARD) {
            of->stored = of->split = 1; /* it lies there before the texture is read */
            if (!texel->after) texel->after = of;
            t = copy_of(s,&u,n);
        }
        else if (besides && i && n != 2 && of->kind == TERM_MAD && of->base != BASE_HALF && !u.absolute && ends_color(s,&u,n)) { /* it is computed in its lanes and packed */
            Term *y = NEW(s->cg,Term);
            unsigned mask = ((1u<<n)-1)<<i;
            *y = *of;
            y->width = 4;
            y->live = (uint8_t)mask;
            y->whole = y->sparse = 1;
            for (unsigned k = 0; k < y->count; ++k) {
                for (unsigned l = 0; l < 4; ++l) y->in[k].lane[l] = of->in[k].lane[l < i || of->width == 1 ? 0 : l-i];
                if (n == 1) y->in[k].unified = 1;
            }
            y->in[0].negative ^= u.negative;
            Use x = plain_use(y);
            if (n == 1) {
                Use v = y->in[0];
                if ((is_texel(v.of) && y->in[1].of->kind == TERM_INPUT) || (is_texel(y->in[1].of) && v.of->kind == TERM_INPUT && v.of->width > 1)) { y->in[0] = y->in[1]; y->in[1] = v; }
                for (unsigned k = 0; k < y->count; ++k) if (!is_leaf(s,y->in[k].of) && !only_uniforms(y->in[k].of)) y->in[k].unified = 1;
            }
            for (unsigned l = 0; l < 4; ++l) if (!(mask>>l & 1)) x.lane[l] = (uint8_t)i;
            t = add_part(s,&x,mask,mask,0,part);
            t->sparse = 2;
            continue;
        }
        else if (ends_color(s,&u,n)) {
            t = NEW(s->cg,Term);
            *t = *of;
            if (of->width != n) {
                t->width = (uint8_t)n;
                t->live = (uint8_t)((1u<<n)-1);
                for (unsigned k = 0; k < t->count; ++k) memset(t->in[k].lane,of->in[k].lane[0],n);
            }
            if (term_is_choice(t)) color_choice(s,t);
            t->in[0].negative ^= u.negative;
        } else if (!is_leaf(s,of) && is_function(of) && !only_uniforms(of) && same == n && !u.negative && !u.absolute && !of->users.count) {
            t = NEW(s->cg,Term);
            *t = *of;
            t->width = (uint8_t)n;
            t->live = (uint8_t)((1u<<n)-1);
            memset(t->in[0].lane,of->in[0].lane[0],n);
        } else {
            if ((u.negative || u.absolute) && u.of->base == BASE_HALF && (is_texel(u.of) || !is_leaf(s,u.of))) {
                t = copy_of(s,&u,n);
                t->in[0].unified = (uint8_t)is_leaf(s,u.of);
                make_color(t);
                t->direct = t->whole = 1;
                add_root(s,t,0,i);
                continue;
            }
            if (u.negative || u.absolute || has_constant(&u,n)) {
                Term *plain = copy_of(s,&u,n);
                u = (Use){plain,{0,1,2,3},0,0,0,0,0,0,NULL,0};
            }
            t = copy_of(s,&u,n);
            t->in[0].unified = 0;
        }
        make_color(t);
        t->direct = t->whole = 1;
        t->typed = (uint8_t)mixed;
        t->last = (i+n < width || (width == 3 && n == 3)) && !(s->color && width > 3 && lanes[3].of->web == s->color);
        if (t->last && t->kind == TERM_COPY && holds_half(s,t->in[0].of)) for (unsigned l = i+n; l < width; ++l) if (!is_leaf(s,lanes[l].of)) t->last = 0;
        if (texel) t->after = texel;
        if (part) t->after = part;
        else if (!i && n < 4 && width == 4 && t->kind == TERM_COPY && !t->after && of->kind == TERM_QUERY && of->base == BASE_FLOAT) {
            const Term *y = lanes[n].of; /* the texel is packed in front of the one operation that follows, behind what that reads */
            int one = !is_leaf(s,y) && y->base == BASE_FLOAT && y->width == 1 && term_is_lanewise(y) && !term_is_choice(y) && !only_uniforms(y) && !y->users.count;
            for (unsigned l = n; l < 4; ++l) one = one && lanes[l].of == y;
            for (unsigned k = 0; one && k < y->count; ++k) if (!is_leaf(s,y->in[k].of) && !only_uniforms(y->in[k].of)) t->after = y->in[k].of;
            if (one) part = t;
        }
        for (unsigned l = i+n; l < width && !texel && !t->after && (t->kind == TERM_COPY || register_need(t) < 2); ++l)
            if (lanes[l].of->kind == TERM_SAMPLE && !only_uniforms(lanes[l].of)) t->after = lanes[l].of; /* the last lane counts first */
        add_root(s,t,0,i);
    }
}

/* The registers of the varyings follow from the lanes that are read. */
static void note_lanes(Select *s, Term *t) {
    if (is_register(s,t)) return;
    for (unsigned k = 0; k < t->count; ++k) if (t->in[k].of->kind == TERM_INPUT || t->in[k].of->kind == TERM_QUERY) {
        Web *w = leaf_web(s,t->in[k].of);
        w->used = 1;
        for (unsigned l = 0; l < term_reads(t); ++l) if (t->in[k].lane[l] <= LANE_W) w->lanes |= (uint8_t)(1u<<t->in[k].lane[l]);
    }
}
/* The register word of a lane, negative when it does not lie in a varying. */
static int word_of(const Use *u) {
    const Term *t = u->of;
    if (t->kind == TERM_GUARD && t->in[1].of->kind == TERM_COPY && !u->negative && !u->absolute) { /* it lies over the varying if that has no other reader */
        const Use *of = t->in[1].of->in;
        return of->of->kind != TERM_INPUT || !t->owned || t->inside || t->own ? -1 : word_of(&(Use){of->of,{of->lane[u->lane[0]]},of->negative,of->absolute,0,0,0,0,NULL,0});
    }
    if ((t->kind != TERM_INPUT && t->kind != TERM_QUERY) || t->base != BASE_FLOAT || u->negative || u->absolute || u->lane[0] > LANE_W) return -1;
    return t->web->index+u->lane[0];
}
/* Two neighbouring lanes of a vector that one register pair holds. */
static int is_leaf_pair(const Select *s, const Term *join, unsigned at) {
    const Use *a = join->in+at, *b = a+1;
    return is_leaf(s,a->of) && a->of == b->of && a->of->base == BASE_FLOAT && !a->negative && !b->negative && !a->absolute && !b->absolute && !(a->lane[0] & 1) && b->lane[0] == a->lane[0]+1 && b->lane[0] <= LANE_W;
}
/* The lanes of a join that come from the term of lane l with the same signs. */
static unsigned same_source(const Term *join, unsigned l) {
    unsigned mask = 0;
    const Use *u = join->in+l;
    for (unsigned k = 0; k < join->width; ++k)
        if (join->in[k].of == u->of && join->in[k].negative == u->negative && join->in[k].absolute == u->absolute) mask |= 1u<<k;
    return mask;
}
static int crosses(unsigned mask) { return mask & 3 && mask & 12; }
static unsigned lane_total(unsigned mask) { return (mask & 1)+(mask>>1 & 1)+(mask>>2 & 1)+(mask>>3 & 1); }
/* The lanes of a varying from which the given lanes of a value are computed, all of them when that is hard to tell. */
static unsigned lanes_behind(const Select *s, const Term *t, unsigned lanes, const Web *w, unsigned depth) {
    unsigned out = 0;
    if (is_register(s,t)) return t->web == w ? lanes : 0;
    if (!depth) return 15;
    for (unsigned k = 0; k < t->count; ++k) {
        unsigned mask = 0;
        for (unsigned l = 0; l < term_reads(t); ++l) if ((t->kind == TERM_DOT || t->width == 1 || lanes>>l & 1) && t->in[k].lane[l] <= LANE_W) mask |= 1u<<t->in[k].lane[l];
        out |= lanes_behind(s,t->in[k].of,mask,w,depth-1);
    }
    return out;
}
/* Whether a lane is read behind the instruction that overwrites it. */
static int overwrites(const Select *s, const Term *join, int base, unsigned covered) {
    for (uint32_t i = 0; i < s->p->webs.count; ++i) {
        const Web *w = s->p->webs.items[i];
        int apart = base-(int)w->index;
        if (w->bank != BANK_PA || w->half || !w->term || !is_leaf(s,w->term) || apart >= (int)w->words || -apart >= (int)join->width) continue;
        for (unsigned l = 0; l < join->width; ++l) if (!(covered>>l & 1)) {
            const Use *u = join->in+l;
            unsigned behind = lanes_behind(s,u->of,1u<<u->lane[0],w,5), before = 0;
            for (unsigned k = 0; k < l; ++k) if (!(covered>>k & 1) && (join->in[k].of != u->of || k/2 != l/2)) before |= 1u<<k;
            if ((apart >= 0 ? behind>>apart : behind<<-apart) & before) return 1;
        }
    }
    return 0;
}
/* Whether the first value of a predicated operation is a varying at an even register. */
static int has_place(const Term *guard) {
    const Term *base = guard->in[1].of;
    return base->kind == TERM_COPY && base->in[0].of->kind == TERM_INPUT && base->in[0].of->web && !base->in[0].negative && !base->in[0].absolute && !((base->in[0].of->web->index+base->in[0].lane[0]) & 1);
}
/* Whether another operation of a join reads a variable, which is loaded for both then. */
static int shares_leaf(const Select *s, const Term *join, const Term *x, const Term *leaf) {
    if (leaf->kind == TERM_LITERAL) return 0;
    for (unsigned l = 0; l < join->width; ++l) {
        const Term *y = join->in[l].of;
        if (y == x || is_leaf(s,y)) continue;
        for (unsigned k = 0; k < y->count; ++k) if (y->in[k].of == leaf) return 1;
    }
    return 0;
}
/* A color that is put together takes the register of a varying which has lanes in the right places. Otherwise it is internal when an instruction computes lanes of both halves. */
static void place_join(Select *s, Term *join, unsigned words) {
    unsigned n = join->width, best = 0, covered = 0, wide = 0, integer = 0, soft = 0;
    Web *over = NULL;
    int base = 0;
    for (unsigned l = 0; l < n; ++l) {
        int at = word_of(join->in+l)-(int)l;
        unsigned same = 0;
        if (word_of(join->in+l) < 0 || at < 0 || at & 1 || (unsigned)at+n > words) continue;
        for (unsigned k = 0; k < n; ++k) same |= (unsigned)(word_of(join->in+k) == at+(int)k)<<k;
        if (lane_total(same) < best || (lane_total(same) == best && over && !(covered & ~3u) && join->in[0].of->kind == TERM_GUARD)) continue;
        best = lane_total(same);
        covered = same;
        over = join->in[l].of->kind == TERM_GUARD ? join->in[l].of->in[1].of->in[0].of->web : join->in[l].of->web;
        base = at;
    }
    for (unsigned l = 0; l < n; ++l) if (join->in[l].of->kind == TERM_GUARD && !join->in[l].of->own && word_of(join->in+l) < 0 && (join->in[l].of->width > 2 || (join->in[l].of->width == 1 && has_place(join->in[l].of)))) { /* it is computed whole */
        join->inside = 1;
        return;
    }
    for (unsigned l = 0; l < n; ++l) {
        const Use *u = join->in+l;
        const Term *x = u->of;
        unsigned mask = same_source(join,l), leaves = 0;
        int copy = is_leaf(s,x), sign = u->negative || u->absolute;
        for (unsigned k = 0; !copy && x->kind == TERM_MAD && k < x->count; ++k) leaves += (unsigned)is_leaf(s,x->in[k].of) && !shares_leaf(s,join,x,x->in[k].of);
        if (crosses(mask) && leaves < 3) wide = 1;
        if (!(covered>>l & 1) && !(l & 1) && lane_total(mask) == 1 && word_of(u) >= 0 && !(word_of(u) & 1)) integer |= 1u<<l;
        if (!l) soft = copy ? !(integer & 1) : sign ? !crosses(mask) : term_is_scalar(x) || (x->kind == TERM_FRACTION && (n < 3 || crosses(mask) || lane_total(mask) == 1));
    }
    if (over && !(covered & 1) && soft && wide) over = NULL;
    if (over && covered & 1 && crosses(same_source(join,0)) && same_source(join,0) & ~covered) over = NULL;
    if (over && overwrites(s,join,base,covered)) over = NULL;
    for (unsigned l = 0; over && l < n; ++l) { /* a first value that is copied there overwrites what the operation reads */
        const Term *x = join->in[l].of;
        if (x->kind != TERM_GUARD || word_of(join->in+l) >= 0) continue;
        unsigned lanes = lanes_behind(s,x->in[2].of,(1u<<x->width)-1,over,5);
        int apart = base-(int)over->index;
        if ((apart >= 0 ? lanes>>apart : lanes<<-apart) & ((1u<<x->width)-1)<<l) over = NULL;
    }
    if (over) over->under = 1;
    if (over && s->cg->hints.hosted == 1) {
        join->rehosted = 1; /* the varying is loaded, its copy takes the color */
        join->inside = 1;
        return;
    }
    if (!over) {
        join->inside = n > 2 && wide && !integer;
        return;
    }
    Web *w = join->web = new_web(s,BANK_PA,n,join);
    w->over = over;
    w->apart = (int8_t)(base-(int)over->index);
    w->covered = (uint8_t)covered;
    for (unsigned l = 0; l < n; ++l) { /* the varying itself is the second operand */
        Term *x = join->in[l].of;
        if (is_leaf(s,x) || x->width < 2 || (l && join->in[l-1].of == x) || !(term_is_pair(x) || x->kind == TERM_MAD)) continue;
        Use *a = x->in, *b = a+1, v = *a;
        if (!is_leaf(s,a->of) || a->of->web != over || b->of->web == over || b->negative || a->negative || (x->kind == TERM_MAD && is_uniform(b->of)) || (is_leaf(s,b->of) && b->lane[0] == b->lane[1]) || !is_leaf(s,b->of)) continue;
        *a = *b;
        *b = v;
    }
}
/* Lanes that come from a single one are computed together, and so are lanes with a sign. */
static void join_lanes(Select *s, Term *join) {
    int inside = join->inside;
    for (unsigned l = 0; l < join->width; ++l) {
        Use *u = join->in+l;
        Term *x = u->of, *y;
        unsigned mask = same_source(join,l), n = 0;
        if (!inside) mask &= l < 2 ? 3u : 12u;
        while (l+n < join->width && mask>>(l+n) & 1) ++n;
        if (is_leaf(s,x) && !u->negative && !u->absolute) continue;
        if (u->negative || u->absolute) {
            Use v = *u;
            unsigned all = same_source(join,l), run = 0;
            while (l+run < join->width && all>>(l+run) & 1) ++run;
            if (!is_leaf(s,x) && !inside && crosses(all)) n = run;
            else if (!inside) continue;
            for (unsigned k = 0; k < n; ++k) v.lane[k] = join->in[l+k].lane[0];
            y = copy_of(s,&v,n);
            y->own = !inside;
        } else {
            if (x->width > 1 || n < 2 || !(term_is_pair(x) || term_is_scalar(x) || x->kind == TERM_DOT)) continue;
            y = NEW(s->cg,Term);
            *y = *x;
            y->width = (uint8_t)n;
            y->live = (uint8_t)((1u<<n)-1);
            if (x->kind != TERM_DOT) for (unsigned k = 0; k < y->count; ++k) memset(y->in[k].lane,x->in[k].lane[0],n);
        }
        for (unsigned k = 0; k < n; ++k) { join->in[l+k] = (Use){0}; join->in[l+k].of = y; join->in[l+k].lane[0] = (uint8_t)k; }
        l += n-1;
    }
}
static int is_below(const Select *s, const Term *t, const Term *x, unsigned depth);
static int is_moved(const Term *t);
/* A selection of uniforms for the last lane of a color is computed in that lane, too. */
static void choose_early(Select *s, Term *join, unsigned l) {
    Term *x = join->in[l].of, *y, *z;
    for (unsigned k = 0; k < l; ++k) if (join->in[k].of == x || is_below(s,join->in[k].of,x,16)) return;
    if (join->in[l].negative || join->in[l].absolute || x->base != BASE_FLOAT || x->in[0].negative || x->in[0].absolute) return;
    z = NEW(s->cg,Term);
    *z = *x;
    y = copy_of(s,x->in,4);
    y->moves = y->secondary = y->formed = 1;
    y->live = (uint8_t)(1u<<l);
    y->in[0].of->bytes = 0;
    memset(y->in[0].lane,x->in[0].lane[0],4);
    z->in[0] = plain_use(y);
    for (unsigned k = 1; k < 3; ++k) memset(z->in[k].lane,x->in[k].lane[0],4);
    z->width = 4;
    z->live = (uint8_t)(1u<<l);
    z->alone_at = (uint8_t)(l+1);
    z->resolved = z->secondary = 1;
    Use u = plain_use(z);
    memset(u.lane,(int)l,4);
    y = copy_of(s,&u,2);
    y->live = 2;
    y->secondary = 1;
    join->in[l] = plain_use(y);
    join->in[l].lane[0] = LANE_Y;
}
/* The value t and what it is computed from read the loaded copy of the variable x. */
static int lend(const Select *s, Term *t, const Term *x, int change, unsigned depth) {
    int found = 0;
    if (term_is_leaf(t) || is_leaf(s,t) || !depth) return 0;
    for (unsigned k = 0; k < t->count; ++k) {
        if (t->in[k].of == x) { found = 1; if (change) t->in[k].unified = 0; }
        else found |= lend(s,t->in[k].of,x,change,depth-1);
    }
    return found;
}
/* The conditions of selections lie in the lane that gets the value. */
static int has_choice(Select *s, Term *join) {
    int found = 0;
    for (unsigned l = 0; l < join->width; ++l) {
        Term *x = join->in[l].of;
        if (l == LANE_W && term_is_choice(x) && x->width == 1 && only_uniforms(x)) { choose_early(s,join,l); continue; }
        if (is_leaf(s,x) || !term_is_choice(x) || only_uniforms(x)) continue;
        if (x->width > 1) continue;
        if (join->in[l].negative || join->in[l].absolute || is_half(x)) cg_fail(s->cg,NULL,"this selection is not supported");
        found = 1;
        if (!l) continue;
        Term *c = x->in[0].of, *v = join->in[0].of, *y, *z = NEW(s->cg,Term);
        int early = only_uniforms(c), base = 1, lent = 0;
        *z = *x;
        for (unsigned k = 0; k < l; ++k) base = base && is_leaf(s,join->in[k].of) && !join->in[k].negative && !join->in[k].absolute && join->in[k].of->kind != TERM_LITERAL && !is_uniform(join->in[k].of);
        for (unsigned k = 0; k < l && base; ++k) lent += join->in[k].of == v && join->in[k].lane[0] == k;
        c->bytes = 0; /* it is copied as a word */
        if (early && l == LANE_W && base) {
            Use u = c->kind == TERM_COPY && c->moves == 2 && !c->secondary ? c->in[0] : x->in[0];
            memset(u.lane,u.lane[0],4);
            if (!(u.of->kind == TERM_UNIFORM && u.of->width > 1 && u.lane[0] & 1)) {
                Term *r = copy_of(s,&u,2);
                r->live = 2;
                r->secondary = r->upper = 1;
                u = plain_use(r);
                memset(u.lane,LANE_Y,4);
            }
            y = copy_of(s,&u,4);
            y->in[0].unified = 1;
        } else y = copy_of(s,x->in,4);
        y->moves = 1;
        y->live = (uint8_t)(1u<<l);
        if (!early) memset(y->in[0].lane,x->in[0].lane[0],4);
        if (!term_is_mask(c) || c->mask_lane != l+1) {
            z->in[0] = (Use){0};
            z->in[0].of = y;
            z->in[0].lane[0] = (uint8_t)l;
        }
        join->in[l].of = z;
        Term *texel = NULL;
        int same = 0;
        for (unsigned k = 1; k < 3 && base; ++k) {
            Term *a = z->in[k].of;
            if (is_leaf(s,a) || a->secondary) continue;
            a->shadow = a->width == 1 && a->moves != 2;
            if (a->kind != TERM_COPY) continue;
            if (a->moves == 2 && is_texel(a->in[0].of)) { if (!texel) texel = a; same = same || leaf_web(s,a->in[0].of) == leaf_web(s,v); }
        }
        if (lent == (int)l && v->kind == TERM_INPUT) {
            int read = lend(s,z->in[0].of,v,0,8);
            for (unsigned k = 1; k < 3; ++k) read = read || (z->in[k].of->moves == 1 && lend(s,z->in[k].of,v,0,2));
            if (read) {
                for (unsigned k = 0; k < 3; ++k) if (!k || z->in[k].of->moves == 1) (void)lend(s,z->in[k].of,v,1,8);
                for (unsigned k = 0; k < l; ++k) join->in[k].unified = 0;
                join->rehosted = 2;
                continue;
            }
        }
        if (base && (early || same) && z->in[0].of == y) y->leads = join;
        else if (base && texel) texel->leads = join;
    }
    return found;
}
/* Only the first lanes of a register pair are computed in their place. */
static void join_guards(Term *join, unsigned words) {
    for (unsigned l = 0; l < join->width; ++l) {
        Term *x = join->in[l].of;
        if (x->kind != TERM_GUARD || (l && join->in[l-1].of == x)) continue;
        int at = word_of(join->in+l);
        if (l & 1 || (x->width == 2 && (l || (at >= 0 && (unsigned)at+join->width > words)))) x->own = 1;
    }
}
static void arrange_color(Select *s, Term *t, unsigned words) {
    Term *join = t->in[0].of;
    if (t->color && !is_leaf(s,join) && join->kind == TERM_ONE && !is_leaf(s,join->in[0].of) && join->in[0].of->kind == TERM_JOIN) {
        join = join->in[0].of;
        join_guards(join,words);
        place_join(s,join,words);
        join_lanes(s,join);
        join->outside = !join->inside;
        return;
    }
    if (!t->color || t->kind != TERM_COPY || is_leaf(s,join) || join->kind != TERM_JOIN || t->in[0].negative || t->in[0].absolute || !in_order(t->in,t->width) || join->width != t->width) return;
    unsigned n = join->width, most = 0;
    int block = 0;
    join_guards(join,words);
    for (unsigned l = 0; l < n; ++l) block = block || is_block(s,join->in[l].of);
    if (has_choice(s,join) || block) {
        join_lanes(s,join);
        join->inside = 1;
        return;
    }
    for (unsigned l = 0; l < n; ++l) {
        unsigned same = 0;
        for (unsigned k = 0; k < n; ++k) same += join->in[k].of == join->in[l].of && word_of(join->in+l) >= 0 && word_of(join->in+k)-(int)k == word_of(join->in+l)-(int)l;
        if (same > most) most = same;
    }
    int low = is_leaf_pair(s,join,0), high = n == 4 && is_leaf_pair(s,join,2) && join->in[0].of->kind != TERM_GUARD;
    if (n == 4 && ((low && high) || (most < 3 && ((low && !join->in[0].lane[0]) || (high && join->in[2].lane[0] == LANE_Z))))) {
        Use half[2];
        for (unsigned h = 0; h < 2; ++h) {
            Ref r[2];
            for (unsigned l = 0; l < 2; ++l) r[l] = (Ref){join->in[2*h+l].of,join->in[2*h+l].lane[0],join->in[2*h+l].negative,join->in[2*h+l].absolute,0};
            half[h] = term_use(s->p,r,2);
            if (h ? high : low) { half[h].lane[2] = half[h].lane[0]; half[h].lane[3] = half[h].lane[1]; continue; }
            if (has_constant(half+h,2)) return;
            if (half[h].negative || half[h].absolute || is_leaf(s,half[h].of) || (half[h].of->kind != TERM_JOIN && !in_order(half+h,2))) {
                Term *c = copy_of(s,half+h,2);
                c->in[0].unified = (uint8_t)is_leaf(s,c->in[0].of);
                half[h] = (Use){0};
                half[h].of = c;
            } else if (half[h].of->kind == TERM_JOIN) {
                place_join(s,half[h].of,words);
                join_lanes(s,half[h].of);
            }
            for (unsigned l = 0; l < 4; ++l) half[h].lane[l] = (uint8_t)(l & 1);
        }
        t->in[0] = half[0];
        t->in[1] = half[1];
        t->count = 2;
        return;
    }
    place_join(s,join,words);
    join_lanes(s,join);
}

/* A single lane of a texel is loaded apart from the others. */
static void view_lanes(Select *s, Term *t) {
    if (is_register(s,t) || t->kind == TERM_SAMPLE) return;
    for (unsigned k = 0; k < t->count; ++k) {
        Use *u = t->in+k;
        Term *x = u->of;
        unsigned lane = LANE_NONE, reads = term_reads(t), l = 0;
        if (!is_texel(x) || x->base != BASE_FLOAT || x->viewed) continue;
        for (; l < reads; ++l) if (u->lane[l] <= LANE_W) {
            if (lane != LANE_NONE && lane != u->lane[l]) break;
            lane = u->lane[l];
        }
        if (l < reads || lane == LANE_NONE) continue;
        if (t->kind == TERM_JOIN && t->width == 4 && k < 3 && term_is_choice(t->in[3].of) && t->in[0].of == x && t->in[1].of == x && t->in[2].of == x) continue; /* they are loaded together */
        if (!x->view[lane]) {
            Term *y = x->view[lane] = NEW(s->cg,Term);
            y->kind = TERM_QUERY;
            y->base = x->base;
            y->width = x->width;
            y->live = 15;
            y->place = x->place;
            y->leaf = x->leaf;
            y->web = leaf_web(s,x);
            if (x->kind == TERM_SAMPLE) y->viewed = x;
        }
        u->of = x->view[lane];
    }
}

/* Swizzles of a result go into the operation that computes it when nothing else reads it. */
static int equal_operand(const Use *u, unsigned a, unsigned b) {
    uint32_t x, y;
    if (u->lane[a] == u->lane[b]) return 1;
    return term_constant(u,a,&x) && term_constant(u,b,&y) && x == y;
}
static void push_swizzle(Select *s, Result *r) {
    Term *t = r->lane[0].of;
    int plain = 1;
    if (s->p->cg->fragment && t->width == 1 && t->base != BASE_HALF && !term_is_leaf(t) && only_uniforms(t) &&
        !(term_is_choice(t) && t->in[1].of->kind == TERM_LITERAL && t->in[2].of->kind == TERM_LITERAL)) { /* the color repeats it */
        t->placed = 1;
        return;
    }
    if (term_is_choice(t) && t->base != BASE_HALF && !only_uniforms(t) && t->width > 1 && is_masked(s,t)) { /* repeated lanes are computed once */
        uint8_t first[4], map[4];
        unsigned n = 0;
        for (unsigned i = 0; i < r->width; ++i) {
            const Ref *x = r->lane+i;
            unsigned j = 0;
            if (x->of != t || x->negative || x->absolute) return;
            while (j < n && !(equal_operand(t->in+1,first[j],x->lane) && equal_operand(t->in+2,first[j],x->lane))) ++j;
            if (j == n) first[n++] = x->lane;
            map[i] = (uint8_t)j;
        }
        if (n < r->width && !t->users.count && t->in[1].of->kind != TERM_LITERAL && t->in[2].of->kind != TERM_LITERAL) {
            Term *y = NEW(s->cg,Term);
            *y = *t;
            y->width = (uint8_t)n;
            y->live = (uint8_t)((1u<<n)-1);
            for (unsigned k = 0; k < t->count; ++k) y->in[k] = term_pick(t->in+k,first,n);
            for (unsigned i = 0; i < r->width; ++i) r->lane[i] = (Ref){y,map[i],0,0,0};
            return;
        }
    }
    if (term_is_leaf(t) || t->kind == TERM_SAMPLE || t->kind == TERM_JOIN || t->kind == TERM_GUARD || term_is_scalar(t)) return;
    if (term_is_choice(t) && t->width == 1 && t->base != BASE_HALF && (!is_compared(t,1) || !is_compared(t,2))) return;
    if (s->p->cg->fragment && t->kind == TERM_DOT && t->lanes < 3 && r->width == 4) return;
    for (unsigned i = 0; i < r->width; ++i) {
        const Ref *x = r->lane+i;
        if (x->of != t || x->negative || x->absolute) return;
        plain = plain && x->lane == i;
    }
    if (plain && t->width == r->width) return;
    for (uint32_t i = 0; i < s->p->results.count; ++i) for (unsigned k = 0; k < s->p->results.items[i].width; ++k)
        if (s->p->results.items+i != r && s->p->results.items[i].lane[k].of == t) return;
    if (t->users.count) return;
    Term *n = NEW(s->cg,Term);
    *n = *t;
    n->width = r->width;
    n->live = (uint8_t)((1u<<r->width)-1);
    if (t->width == 1 && r->width == 4) n->widened = 4;
    if (t->kind != TERM_DOT) {
        uint8_t lane[4];
        for (unsigned i = 0; i < r->width; ++i) lane[i] = r->lane[i].lane;
        for (unsigned k = 0; k < t->count; ++k) n->in[k] = term_pick(t->in+k,lane,r->width);
    }
    for (unsigned i = 0; i < r->width; ++i) r->lane[i] = (Ref){n,(uint8_t)i,0,0,0};
}

/* Graph -------------------------------------------------------------------- */

typedef void (*Walk)(Select *s, Term *t);

static void gather(Select *s, Term *t) {
    if (t->issued) return;
    t->issued = 1;
    *PUSH(s->cg,s->found) = t;
    if (t->viewed) gather(s,t->viewed);
    if (!is_register(s,t)) for (unsigned k = 0; k < t->count; ++k) gather(s,t->in[k].of);
}
/* Calls visit once for every term, a term before its operands. */
static void walk(Select *s, Walk visit) {
    uint32_t first = s->found.count;
    for (uint32_t i = 0; i < s->tops.count; ++i) gather(s,s->tops.items[i]);
    uint32_t end = s->found.count;
    for (uint32_t i = first; i < end; ++i) s->found.items[i]->issued = 0;
    for (uint32_t i = first; i < end; ++i) visit(s,s->found.items[i]);
    s->found.count = first;
}

static void forget_users(Select *s, Term *t) { (void)s; t->users.items = NULL; t->users.count = 0; t->label = -1; }
static void add_user(Select *s, Term *t, Term *user) {
    for (uint32_t i = 0; i < t->users.count; ++i) if (t->users.items[i] == user) return;
    *PUSH(s->cg,t->users) = user;
}
static void tell_users(Select *s, Term *t) {
    if (!is_register(s,t)) for (unsigned k = 0; k < t->count; ++k) {
        add_user(s,t->in[k].of,t);
        if (t->in[k].of->viewed) add_user(s,t->in[k].of->viewed,t);
    }
}
static void count_users(Select *s) { walk(s,forget_users); walk(s,tell_users); }

static unsigned operand_count(const Term *t, const Term *of) {
    unsigned n = 0;
    for (unsigned k = 0; k < t->count; ++k) n += t->in[k].of == of;
    return n;
}
static unsigned uses(const Term *t) {
    unsigned n = 0;
    for (uint32_t i = 0; i < t->users.count; ++i) n += operand_count(t->users.items[i],t);
    return n;
}

/* The same product is also part of a sum. */
static int is_fused(const Select *s, const Term *t) {
    for (uint32_t i = 0; i < s->found.count; ++i) {
        const Term *x = s->found.items[i];
        if (x->kind != TERM_MAD) continue;
        for (unsigned k = 0; k < 2; ++k) if (x->in[0].of == t->in[k].of && x->in[1].of == t->in[1-k].of && !memcmp(x->in[0].lane,t->in[k].lane,4) && !memcmp(x->in[1].lane,t->in[1-k].lane,4)) return 1;
    }
    return 0;
}
/* The sign of a product with one user moves into its first factor. */
static void move_sign(Select *s, Term *t) {
    if (is_register(s,t) || t->kind == TERM_SAMPLE) return;
    for (unsigned k = 0; k < t->count; ++k) {
        Use *u = t->in+k;
        if ((t->color && k == 2 && u->of->width == 1) || (term_is_mask(t) && !k)) continue;
        if (!u->negative || u->absolute || has_constant(u,term_reads(t)) || u->of->kind != TERM_MUL || uses(u->of) != 1 || u->of->rooted || is_fused(s,u->of)) continue;
        u->of->in[0].negative ^= 1;
        u->negative = 0;
    }
}

/* A sum with a product becomes a mad. Of two products the one without other uses is taken, then the second. */
static void fuse(Select *s, Term *t) {
    if (is_register(s,t)) return;
    if (t->kind == TERM_ADD && !t->unfused) {
        int best = -1, alone = 0;
        for (int k = 0; k < 2; ++k) {
            const Use *u = t->in+k;
            if (u->of->kind != TERM_MUL || is_leaf(s,u->of) || u->absolute || has_constant(u,t->width) || ((is_half(t) || is_half(u->of)) && has_constant(t->in+!k,t->width)) || (is_half(t) && !is_half(u->of) && uses(u->of) > 1) || !term_same_block(s->p,u->of->place,t->place)) continue;
            int single = uses(u->of) == 1 && !u->of->rooted;
            if (best >= 0 && single < alone) continue;
            best = k;
            alone = single;
        }
        if (best >= 0) {
            Use product = t->in[best], rest = t->in[1-best];
            Term *m = product.of;
            Use f = term_pick(m->in,product.lane,t->width), g = term_pick(m->in+1,product.lane,t->width);
            f.negative ^= product.negative;
            t->kind = TERM_MAD;
            t->count = 3;
            /* Absolute values exchange the factors. */
            int turn = f.absolute || g.absolute || rest.absolute;
            t->in[0] = turn ? g : f;
            t->in[1] = turn ? f : g;
            t->in[2] = rest;
            count_users(s);
        }
    }
}

/* The product with one that gives a sum its constant lanes reads the one that the sum adds. */
static void share_one(Select *s, Term *t) {
    Term *x = t->in[0].of;
    if (!s->p->cg->fragment || s->early || is_register(s,t) || t->kind != TERM_ONE || t->width != 4 || is_half(t) || !has_constant(t->in,4)) return;
    if (is_register(s,x) || x->kind != TERM_MAD || x->width != 3 || is_half(x) || x->users.count != 1 || x->in[2].of->kind != TERM_LITERAL || x->in[2].negative || !is_even(x->in+2,3)) return;
    x->shares = x->in[2].of->bits[x->in[2].lane[0]] == 0x3f800000u;
}

/* A product that has joined a sum is computed again for the lanes that are read elsewhere, and only for these. */
static void leave_rest(Select *s, Term *t) {
    static const uint8_t from[4][4] = {{0,1,2,3},{1,2,3,3},{2,3,3,3},{3,3,3,3}};
    unsigned read = 0, low = 0, count = 0;
    if (!s->p->cg->fragment || s->early || is_register(s,t) || t->kind != TERM_MUL || t->width < 2 || t->wide || t->rooted) return;
    for (uint32_t i = 0; i < t->users.count; ++i) for (unsigned k = 0; k < t->users.items[i]->count; ++k) {
        const Use *u = t->users.items[i]->in+k;
        for (unsigned l = 0; l < term_reads(t->users.items[i]) && u->of == t; ++l) if (u->lane[l] <= LANE_W) read |= 1u<<u->lane[l];
    }
    for (uint32_t i = 0; i < t->users.count; ++i) if (t->users.items[i]->kind == TERM_GUARD) return;
    if (!read) return;
    while (!(read>>low & 1)) ++low;
    while (read>>(low+count) & 1) ++count;
    if (read>>(low+count) || count == t->width) return;
    for (uint32_t i = 0; i < t->users.count; ++i) for (unsigned k = 0; k < t->users.items[i]->count; ++k) {
        Use *u = t->users.items[i]->in+k;
        for (unsigned l = 0; l < 4 && u->of == t; ++l) if (u->lane[l] <= LANE_W) u->lane[l] = (uint8_t)(u->lane[l] < low ? 0 : u->lane[l]-low);
    }
    for (unsigned k = 0; k < 2; ++k) t->in[k] = term_pick(t->in+k,from[low],count);
    t->width = (uint8_t)count;
    t->live = (uint8_t)((1u<<count)-1);
    if (count == 1) view_lanes(s,t);
    count_users(s);
}

static int is_repeated(const Use *u) { return u->lane[0] <= LANE_W && u->lane[1] == u->lane[0] && u->lane[2] == u->lane[0] && u->lane[3] == u->lane[0]; }
/* A color that is the sum of a product of uniforms and something else multiplies itself. */
static void fuse_color(Select *s, Term *t) {
    if (!t->color || t->width != 4 || t->secondary || t->base == BASE_HALF) return;
    if (t->kind == TERM_MAD && is_repeated(t->in) && is_repeated(t->in+1) && !t->in[0].absolute && !t->in[1].absolute && t->in[2].of->secondary && t->in[2].of->kind == TERM_MUL && t->in[2].of->base != BASE_HALF) {
        Term *m = copy_of(s,t->in,1); /* the varying product needs one lane */
        m->kind = TERM_MUL;
        m->count = 2;
        for (unsigned k = 0; k < 2; ++k) m->in[k] = term_pick(t->in+k,(uint8_t[4]){LANE_X},1);
        t->kind = TERM_ADD;
        t->count = 2;
        t->in[0] = (Use){m,{LANE_X,LANE_X,LANE_X,LANE_X},0,0,0,0,0,0,NULL,0};
        if (m->in[0].negative != m->in[1].negative) t->in[0].negative = 1;
        m->in[0].negative = m->in[1].negative = 0;
        t->in[1] = t->in[2];
        count_users(s);
    }
    if (t->kind != TERM_ADD) return;
    for (unsigned k = 0; k < 2; ++k) {
        Term *m = t->in[k].of, *other = t->in[1-k].of;
        if (!m->secondary || m->base == BASE_HALF || m->kind != TERM_MUL || m->rooted || uses(m) != 1 || t->in[k].absolute || has_constant(t->in+k,4)) continue;
        if (other->secondary || (other->kind == TERM_MUL && other->width > 1 && uses(other) == 1)) continue;
        m->secondary = 0;
        Use product = t->in[k], rest = t->in[1-k];
        t->in[0] = term_pick(m->in,product.lane,4);
        t->in[1] = term_pick(m->in+1,product.lane,4);
        t->in[0].negative ^= product.negative;
        t->in[2] = rest;
        t->kind = TERM_MAD;
        t->count = 3;
        count_users(s);
        return;
    }
}

/* Single lanes: a product goes behind another term, a lane x before other lanes. Signs do not count yet. */
static int is_other_lane(const Use *u) { return (u->of->width > 1) && u->lane[0] != LANE_X; }
static unsigned spread_width(const Term *t);
static void order_single(Term *t) {
    Use *a = t->in, *b = t->in+1, x;
    int first = a->of->kind == TERM_MUL, second = b->of->kind == TERM_MUL, turn = t->kind == TERM_ADD && a->negative && !b->negative;
    if (turn) { x = *a; *a = *b; *b = x; t->reversed ^= 1; }
    if (t->half && (!term_is_leaf(a->of) || !term_is_leaf(b->of) || a->of->kind == TERM_LITERAL || b->of->kind == TERM_LITERAL)) return;
    turn = t->kind == TERM_ADD && first != second ? a->of->kind == TERM_MUL : (t->half || t->sampled || t->placed || is_guarded(t) || spread_width(t) == 1) && is_other_lane(a) && !is_other_lane(b);
    if (turn) { x = *a; *a = *b; *b = x; }
}
/* The operand that is printed first. */
static unsigned first_operand(const Term *t) { return t->width == 1 && term_is_pair(t) && t->in[1].negative && !t->in[0].negative; }

static int depends_on(const Term *t, const Term *on) {
    if (t == on || t->viewed == on) return 1;
    if (t->viewed) return depends_on(t->viewed,on);
    if (term_is_leaf(t)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (depends_on(t->in[k].of,on)) return 1;
    return 0;
}
/* An operation on one or two lanes reads the variables in the same places as an earlier one of its kind that it does not depend on. */
static void align_operands(Select *s) {
    Term **order = cg_alloc(s->cg,(s->order.count+1)*sizeof *order);
    for (uint32_t i = 0; i < s->order.count; ++i) {
        order[i] = s->order.items[i];
        if (i && order[i-1]->beside == order[i]) { Term *x = order[i-1]; order[i-1] = order[i]; order[i] = x; }
    }
    for (uint32_t i = 0; i < s->order.count; ++i) {
        Term *t = order[i];
        t->mirrored = t->width == 2 && t->reversed && t->in[0].negative && !t->in[1].negative;
        if (t->width > 2 || (t->width == 2 && (is_half(t) || s->early || !s->p->cg->fragment)) || !term_is_pair(t) || (is_guarded(t) && is_other_lane(t->in+1))) continue;
        for (uint32_t k = i; k-- > 0;) {
            const Term *y = order[k];
            if (y->kind != t->kind || y->width != t->width || depends_on(t,y)) continue;
            int match = (t->in[0].of == y->in[0].of)+(t->in[1].of == y->in[1].of)-(t->in[0].of == y->in[1].of)-(t->in[1].of == y->in[0].of);
            if (!match) continue;
            if (y->mirrored != t->mirrored) match = -match;
            if (match < 0 && t->width == 2 && t->in[0].negative) t->mirrored ^= 1;
            else if (match < 0 && (t->width == 1 || fits(cg_second_swizzles,t->in,3))) { Use x = t->in[0]; t->in[0] = t->in[1]; t->in[1] = x; }
            break;
        }
    }
    for (uint32_t i = 0; i < s->order.count; ++i) {
        Term *t = s->order.items[i];
        if (first_operand(t)) { Use x = t->in[0]; t->in[0] = t->in[1]; t->in[1] = x; }
    }
}

/* A permutation that the second operand cannot have moves from it to the readers. */
static int is_permutation(const Use *u, unsigned width) {
    unsigned seen = 0;
    for (unsigned i = 0; i < width; ++i) if (u->lane[i] <= LANE_W) seen |= 1u<<u->lane[i];
    return seen == (1u<<width)-1 && !fits(width == 2 ? NATURAL : cg_second_swizzles,u,seen);
}
static int is_coordinate(const Term *t) {
    for (uint32_t i = 0; i < t->users.count; ++i) if (t->users.items[i]->kind == TERM_SAMPLE) return 1;
    return 0;
}
/* The operand of t with exchanged lanes whose place cannot exchange them, or the count of its operands. */
static unsigned find_exchanged(const Term *t) {
    unsigned found = t->count;
    if (t->width != 2 || t->base != BASE_FLOAT || t->half) return t->count;
    if (t->kind == TERM_FRACTION) return t->in[0].lane[0] == LANE_Y && t->in[0].lane[1] == LANE_X && !t->in[0].negative && !t->in[0].absolute ? 0 : t->count;
    if (t->kind != TERM_MAD) return t->count;
    for (unsigned k = 0; k < t->count; ++k) {
        const Use *u = t->in+k;
        if (u->of->kind == TERM_LITERAL && u->of->bits[u->lane[0]] == u->of->bits[u->lane[1]]) continue;
        if (u->lane[0] == u->lane[1]) continue;
        if (found < t->count || u->lane[0] != LANE_Y || u->lane[1] != LANE_X || u->negative || u->absolute) return t->count;
        found = k;
    }
    return found;
}
static void move_swizzle(Select *s, Term *t) {
    unsigned at = is_leaf(s,t) || t->rooted || t->secondary ? t->count : find_exchanged(t);
    if (at < t->count && s->samples && is_leaf(s,t->in[at].of) && !is_coordinate(t)) { /* the readers exchange the lanes */
        for (unsigned k = 0; k < t->count; ++k) if (k == at || t->kind == TERM_FRACTION) { t->in[k].lane[0] = LANE_X; t->in[k].lane[1] = LANE_Y; t->in[k].moved = 1; }
        for (uint32_t i = 0; i < t->users.count; ++i) {
            Term *y = t->users.items[i];
            for (unsigned j = 0; j < y->count; ++j) if (y->in[j].of == t) for (unsigned l = 0; l < 4; ++l) if (y->in[j].lane[l] < 2) y->in[j].lane[l] ^= 1;
        }
        return;
    }
    if (t->width == 2 && s->samples && term_is_pair(t) && !is_leaf(s,t) && !t->rooted && !t->in[1].negative && !t->in[1].absolute && t->in[0].negative && is_permutation(t->in+1,2)) {
        if (is_coordinate(t) || !is_leaf(s,t->in[0].of) || !is_leaf(s,t->in[1].of)) return;
        for (unsigned k = 0; k < 2; ++k) { Use *u = t->in+k; uint8_t first = u->lane[0]; u->lane[0] = u->lane[1]; u->lane[1] = first; }
        t->in[0].moved = 1;
        for (uint32_t i = 0; i < t->users.count; ++i) {
            Term *y = t->users.items[i];
            for (unsigned j = 0; j < y->count; ++j) if (y->in[j].of == t) for (unsigned l = 0; l < 4; ++l) if (y->in[j].lane[l] < 2) y->in[j].lane[l] ^= 1;
        }
        return;
    }
    if (is_leaf(s,t) || !term_is_pair(t) || t->rooted || t->width == 3 || t->width == 1 || t->in[0].negative || t->in[1].negative || t->in[0].absolute || t->in[1].absolute) return;
    unsigned k = is_permutation(t->in+1,t->width) ? 1 : t->width == 2 && is_permutation(t->in,2) ? 0 : 2;
    if (k == 2 || !is_leaf(s,t->in[0].of) || !is_leaf(s,t->in[1].of)) return;
    if (!k && s->samples && t->in[1].lane[0] == t->in[1].lane[1]) return;
    if (!k && s->samples && t->in[1].of->kind == TERM_LITERAL) return;
    uint8_t to[4], lane[4];
    memcpy(to,t->in[k].lane,4);
    for (unsigned i = 0; i < t->width; ++i) lane[to[i]] = t->in[1-k].lane[i];
    t->in[1-k].moved = 1;
    for (unsigned i = 0; i < t->width; ++i) { t->in[1-k].lane[i] = lane[i]; t->in[k].lane[i] = (uint8_t)i; }
    for (uint32_t i = 0; i < t->users.count; ++i) {
        Term *y = t->users.items[i];
        for (unsigned j = 0; j < y->count; ++j) if (y->in[j].of == t && (y->in[j].moved = 1))
            for (unsigned l = 0; l < 4; ++l) if (y->in[j].lane[l] < t->width) y->in[j].lane[l] = to[y->in[j].lane[l]];
    }
    if (k) return;
    Use x = t->in[0];
    t->in[0] = t->in[1];
    t->in[1] = x;
}

/* A single lane of such an operation counts as a whole vector. */
static int was_mad(const Term *t);
static int is_spread(const Use *u) { return u->of->width == 1 && !u->of->single && !u->absolute && term_is_pair(u->of) && !was_mad(u->of); }
/* A sum was a mad before its product moved to the secondary program. */
static int was_mad(const Term *t) {
    for (unsigned k = 0; k < 2 && t->kind == TERM_ADD; ++k) if (t->in[k].of->kind == TERM_MUL && t->in[k].of->secondary) return 1;
    return 0;
}
/* The number of lanes that the readers make of the single lane t. */
static unsigned spread_width(const Term *t) {
    unsigned width = 0;
    if (t->placed || was_mad(t)) return 1;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if (y->sparse && y->kind == TERM_MAD) return 1;
        if (y->kind == TERM_COPY && y->secondary && y->spread) return 1;
        for (unsigned k = 0; k < y->count; ++k) if (y->in[k].of == t) {
            unsigned n = y->width;
            while (n > 1 && y->in[k].lane[n-1] > LANE_W) --n; /* constants behind the lanes */
            if (y->kind == TERM_DOT || y->widened || (y->moves && y->moves != 3) || (width && n != width) || (i && y->width == 4)) return 1;
            width = n;
        }
    }
    return width ? width : 1;
}
/* Two uniforms that are scalars, side by side. */
static int is_scalar_pair(const Term *t) {
    if (t->kind != TERM_JOIN || t->width != 2 || !t->secondary) return 0;
    for (unsigned k = 0; k < 2; ++k) {
        const Term *x = t->in[k].of;
        while (term_is_scalar(x)) x = x->in[0].of;
        if (term_is_leaf(x) && x->width > 1) return 0;
    }
    return 1;
}
/* The second operand of a dot product of two lanes has no swizzle. One is copied for it, best one that repeats a lane. */
static void settle_dot(Select *s, Term *t) {
    if (is_register(s,t) || t->kind != TERM_DOT || t->lanes != 2 || t->half) return;
    Use *a = t->in, *b = t->in+1, x;
    int natural = in_order(a,2) || in_order(b,2);
    if (!natural && a->lane[0] == a->lane[1] && b->lane[0] != b->lane[1]) { x = *a; *a = *b; *b = x; }
    int square = is_leaf(s,b->of) && a->of == b->of;
    if (!natural && !only_uniforms(t) && (only_uniforms(b->of) || b->negative || b->absolute || square)) {
        Term *n = copy_of(s,b,2);
        x = *b;
        if (n->kind == TERM_COPY) n->moves = 3;
        n->place = t->place;
        n->secondary = (uint8_t)only_uniforms(b->of);
        *b = (Use){n,{LANE_X,LANE_Y,LANE_X,LANE_X},0,0,0,0,0,0,NULL,0};
        if (square && is_texel(a->of) && equal_uses(a,&x,2)) *a = *b;
    }
    for (unsigned k = 0; k < 2; ++k) if (t->in[k].of->width == 1 && !is_leaf(s,t->in[k].of) && !only_uniforms(t->in[k].of)) t->in[k].of->doubled = 1;
}
/* A single operation whose result goes into one lane of a color. */
static void note_placed(Select *s, Term *t) {
    int good = t->width == 1 && t->base == BASE_FLOAT && term_is_pair(t) && !t->secondary && !t->alike && !t->narrow && t->users.count == 1 && t->users.items[0]->kind == TERM_JOIN;
    unsigned reads = 0;
    (void)s;
    for (unsigned k = 0; k < (good ? t->users.items[0]->count : 0u); ++k) reads += t->users.items[0]->in[k].of == t;
    if (good && reads == 1) t->placed = 1;
}
static void order_operands(Select *s, Term *t) {
    if (is_register(s,t)) return;
    choose_format(s,t);
    Use *a = t->in, *b = t->in+1, x;
    if (t->kind == TERM_MAD && t->width > 2 && !is_half(t)) {
        const char *const *split = SPLIT_MAD[t->width-3];
        if (!listed(split[1],b,t->width) && listed(split[0],b,t->width) && fits(HALF_MAD[0],b,(1u<<t->width)-1) && !fits(ANY,b,(1u<<t->width)-1)) {
            x = *a; *a = *b; *b = x;
        }
    }
    if (t->kind == TERM_DOT) { /* the internal operand comes second, best without a swizzle */
        int first = 1, second = 1;
        for (unsigned i = 0; i < t->lanes; ++i) { first = first && a->lane[i] == i; second = second && b->lane[i] == i; }
        if (first && !second && (!has_constant(b,t->lanes) || (t->lanes == 4 && !fits(cg_second_swizzles,b,15)))) { x = *a; *a = *b; *b = x; }
        if (t->narrow) t->reversed = 1; /* the half of the sine comes first */
        return;
    }
    if (t->kind == TERM_FRACTION && b->negative) { /* the second operand has no sign */
        Term *n = copy_of(s,b,t->width);
        n->place = t->place;
        *b = (Use){n,{0,1,2,3},0,0,0,0,0,0,NULL,0};
    }
    if (!term_is_pair(t)) return;
    if (s->p->cg->fragment && t->width > 1 && is_leaf(s,a->of) && is_leaf(s,b->of) && a->of->web && b->of->web && a->of->web->under && !b->of->web->under &&
        in_order(a,t->width) && in_order(b,t->width) && !a->negative && !b->negative && !a->absolute && !b->absolute && !is_uniform(b->of) && !holds_half(s,b->of)) { /* the one that gives the color its last lane is loaded */
        x = *a;
        *a = *b;
        *b = x;
        return;
    }
    int turn = 0;
    if (t->width == 1 && !(a->negative && b->negative)) { order_single(t); return; }
    if (b->negative) {
        if (!a->negative) { turn = 1; t->reversed ^= 1; } /* the second operand has no sign */
        else {
            Term *n = copy_of(s,b,t->width);
            n->place = t->place;
            *b = (Use){n,{0,1,2,3},0,0,0,0,0,0,NULL,0};
        }
    } else if (a->absolute && (b->absolute || (t->width > 1 && a->lane[0] == a->lane[1]))) turn = 1;
    else if (!a->negative && !a->absolute && t->width > 1) {
        unsigned mask = (1u<<t->width)-1;
        turn = !fits(cg_second_swizzles,b,mask) ? fits(cg_second_swizzles,a,mask) || (t->width == 2 && a->lane[0] == LANE_Y && a->lane[1] == LANE_X && has_constant(b,2)) :
            t->unfused && is_scalar_pair(a->of) ? is_leaf(s,b->of) && !b->of->secondary && fits(cg_second_swizzles,a,mask) :
            t->unfused && is_scalar_pair(b->of) ? 0 :
            is_scalar_pair(b->of) && !a->of->secondary && !t->nested ? 1 :
            (t->kind == TERM_MIN || t->kind == TERM_MAX) && b->of->kind == TERM_SAMPLE && b->of->base == BASE_HALF && !is_texel(a->of) ? 1 :
            t->half && t->kind == TERM_MUL && a->of->kind == TERM_JOIN && a->of->half && is_uniform(b->of) && b->of->kind != TERM_LITERAL ? 1 : /* the exponent of a power of halves */
            !t->kept && !(t->nested && is_leaf(s,b->of)) && listed(SWAPPED,a,t->width) && !listed(SWAPPED,b,t->width) && (!is_spread(a) || (a->of->half && is_leaf(s,b->of))) && !(a->of->kind == TERM_MAD && a->of->fused && !a->of->half) && (is_even(a,t->width) || is_leaf(s,a->of) || !holds_half(s,a->of));
    }
    if (turn) { x = *a; *a = *b; *b = x; }
}

/* The number of leading lanes that repeat the single lane t when the others are constants, otherwise 0. */
static unsigned repeated_lanes(const Term *t, const Use *u, unsigned width) {
    unsigned n = 0;
    if (u->of != t || u->absolute) return 0;
    while (n < width && u->lane[n] == LANE_X) ++n;
    for (unsigned l = n; l < width; ++l) if (u->lane[l] <= LANE_W) return 0;
    return n;
}
static void find_single(Select *s, Term *t) {
    (void)s;
    if (t->width == 1 && term_is_pair(t)) for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        for (unsigned k = 0; k < y->count; ++k) if (y->in[k].of == t && y->width == 1) t->single = 1;
    }
}
/* A dot product or an operation on uniforms that is only read as a vector writes all lanes of it. */
static void widen(Select *s, Term *t) {
    unsigned width = 0;
    int added = t->kind == TERM_MAD && s->p->cg->fragment && only_uniforms(t); /* to a product of varyings */
    for (uint32_t i = 0; i < t->users.count && added; ++i) added = t->users.items[i]->kind == TERM_MAD && t->users.items[i]->in[2].of == t && t->users.items[i]->in[0].of != t && t->users.items[i]->in[1].of != t;
    for (uint32_t i = 0; i < s->p->results.count && s->p->cg->fragment && t->width == 1; ++i) /* the color repeats a lane of the secondary program */
        for (unsigned l = 0; l < s->p->results.items[i].width; ++l) if (s->p->results.items[i].lane[l].of == t && only_uniforms(t)) return;
    for (uint32_t i = 0; i < t->users.count && s->p->cg->fragment && t->kind == TERM_DOT; ++i) if (term_stays(s->p,t->place)) return;
    if (t->width != 1 || t->narrow || (t->single && t->kind != TERM_DOT) || !(t->kind == TERM_DOT || (term_is_pair(t) && only_uniforms(t)) || added)) return;
    for (int change = 0; change < 2; ++change) {
        for (uint32_t i = 0; i < t->users.count; ++i) {
            Term *y = t->users.items[i];
            for (unsigned k = 0; k < y->count; ++k) if (y->in[k].of == t) {
                unsigned n = y->kind == TERM_JOIN || y->kind == TERM_DOT || y->widened || y->base != t->base || (t->kind != TERM_DOT && !added && !term_is_spread(y,k)) ? 0 : repeated_lanes(t,y->in+k,y->width);
                if (n < 2 || (width && n != width)) return;
                width = n;
                for (unsigned l = 0; change && l < n; ++l) y->in[k].lane[l] = (uint8_t)l;
            }
        }
        for (uint32_t i = 0; i < s->p->results.count; ++i) {
            Result *r = s->p->results.items+i;
            unsigned n = 0, any = 0;
            for (unsigned l = 0; l < r->width; ++l) {
                any += r->lane[l].of == t;
                n += r->lane[l].of == t && n == l && !r->lane[l].negative && !r->lane[l].absolute;
            }
            if (!any) continue;
            if (n != any || n < 2 || (width && n != width) || (s->p->cg->fragment ? t->lanes < 3 && n == 4 : n != r->width)) return;
            width = n;
            for (unsigned l = 0; change && l < n; ++l) r->lane[l].lane = (uint8_t)l;
        }
        if (!width) return;
    }
    t->width = (uint8_t)width;
    t->live = (uint8_t)((1u<<width)-1);
    if (t->kind == TERM_DOT) return;
    t->widened = (uint8_t)width;
    for (unsigned k = 0; k < t->count; ++k) memset(t->in[k].lane,t->in[k].lane[0],width);
}

static int only_uniforms(const Term *t) {
    if (is_uniform(t)) return 1;
    if (term_is_leaf(t)) return 0;
    /* The lanes of a value are not moved for their own sake. */
    if (t->kind == TERM_JOIN) for (unsigned k = 0; k < t->count; ++k) if (term_is_leaf(t->in[k].of) || t->in[k].of->width > 1) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (!only_uniforms(t->in[k].of)) return 0;
    return 1;
}
/* A function of all lanes of a vector. */
static int is_mapped(const Term *join) {
    for (unsigned k = 0; k < join->count; ++k) if (!term_is_scalar(join->in[k].of) || join->in[k].of->kind != join->in[0].of->kind || join->in[k].negative || join->in[k].absolute) return 0;
    return join->count > 1;
}
static int is_wide_map(const Term *t) { return t->kind == TERM_JOIN && t->width > 2 && is_mapped(t); }
/* A single lane of a value that is put together is read where it comes from. */
static void open_join(Select *s, Term *t) {
    (void)s;
    if (term_is_leaf(t) || t->kind == TERM_JOIN || term_reads(t) != 1) return;
    for (unsigned k = 0; k < t->count; ++k) while (t->in[k].of->kind == TERM_JOIN && t->in[k].lane[0] <= LANE_W && !(term_is_scalar(t) && is_mapped(t->in[k].of))) {
        Use u = t->in[k], v = u.of->in[u.lane[0]];
        t->in[k].of = v.of;
        t->in[k].lane[0] = v.lane[0];
        t->in[k].negative = (uint8_t)(u.negative ^ (u.absolute ? 0 : v.negative));
        t->in[k].absolute = u.absolute | v.absolute;
    }
}
/* Operations on uniforms move to the secondary program. */
/* Two uniform lanes are put side by side for an operation of a fragment program. */
static void hoist_pair(Select *s, Term *t) {

    if (!s->p->cg->fragment || t->kind != TERM_JOIN || t->width != 2 || t->base != BASE_FLOAT || t->secondary) return;
    for (uint32_t i = 0; i < s->tops.count; ++i) if (s->tops.items[i] == t) return;
    for (unsigned k = 0; k < 2; ++k) {
        if (t->in[k].of->width > 1 && !term_is_leaf(t->in[k].of)) return;
        if (!only_uniforms(t->in[k].of) || t->in[k].of->kind == TERM_LITERAL) return;

    }
    t->secondary = 1;
}
static void hoist(Select *s, Term *t) {
    int literals = 1;
    (void)s;
    if (term_is_leaf(t) || t->secondary || is_guarded(t) || t->kind == TERM_TEST || t->kind == TERM_GUARD) return;
    if (term_is_choice(t)) { /* a float decides as it is */
        Use *u = t->in, *x = u->of->in;
        if (u->of->kind == TERM_COPY && u->of->base == BASE_HALF && x->of->base == BASE_FLOAT && only_uniforms(x->of)) {
            Use plain = *x;
            for (unsigned l = 0; l < t->width; ++l) plain.lane[l] = u->lane[l] > LANE_W ? u->lane[l] : x->lane[u->lane[l]];
            plain.negative = (uint8_t)(u->negative ^ (u->absolute ? 0 : x->negative));
            plain.absolute = u->absolute | x->absolute;
            *u = plain;
        }
    }
    if (t->kind == TERM_COPY && t->base == BASE_HALF && t->in[0].of->base != BASE_HALF && only_uniforms(t)) { t->secondary = t->half = t->formed = 1; return; }
    if (t->kind == TERM_COPY || !only_uniforms(t)) return;
    for (unsigned k = 0; k < t->count; ++k) literals = literals && t->in[k].of->kind == TERM_LITERAL;
    if (!literals) t->secondary = 1;
}

static int reaches(const Term *t, const Term *of) {
    if (t == of) return 1;
    for (unsigned k = 0; k < t->count && !term_is_leaf(t); ++k) if (reaches(t->in[k].of,of)) return 1;
    return 0;
}
/* A vector of a fragment program that is put together from uniforms takes the registers of the one that has most of its lanes. */
static void gather_row(Select *s, Term *t) {
    unsigned best = 0, computed = 0, numbers = 0;
    int color = 0;
    if (t->kind != TERM_JOIN || t->base != BASE_FLOAT || t->secondary || t->width == 3) return;
    for (unsigned l = 0; l < t->width; ++l) {
        const Use *u = t->in+l;
        if ((u->of->kind == TERM_LITERAL && t->width > 2) || !only_uniforms(u->of) || u->negative || u->absolute) return;
        numbers += u->of->kind == TERM_LITERAL;
        computed += !term_is_leaf(u->of);
    }
    for (uint32_t i = 0; i < t->users.count; ++i) color = color || t->users.items[i]->color;
    if (t->width == 2) { t->secondary = numbers < 2 || t->gathered; return; }
    Term *base = NULL;
    for (unsigned l = 0; l < 4; ++l) {
        Term *x = t->in[l].of;
        unsigned same = 0;
        if (x->kind != TERM_UNIFORM || x->width != 4 || t->in[l].lane[0] != l) continue;
        for (unsigned k = 0; k < 4; ++k) same |= (unsigned)(t->in[k].of == x && t->in[k].lane[0] == k)<<k;
        if (lane_total(same) <= lane_total(best)) continue;
        best = same;
        base = x;
    }
    if (!color && !computed && (best & 3) == 3) { /* both pairs are read where they are */
        const Term *x = t->in[2].of;
        if (x->kind == TERM_UNIFORM && x == t->in[3].of && !(t->in[2].lane[0] & 1) && t->in[3].lane[0] == t->in[2].lane[0]+1u) return;
    }
    if (base && lane_total(best) < 2 && computed > 1) base = NULL;
    for (uint32_t i = 0; base && i < base->users.count; ++i) if (!reaches(t,base->users.items[i])) return;
    t->secondary = 1;
    for (unsigned l = 0; l < 4; ++l) if (t->in[l].of->width == 1 && term_is_pair(t->in[l].of)) t->in[l].of->placed = 1;
    if (!base) return;
    t->web = new_web(s,BANK_SA,4,t);
    t->web->over = leaf_web(s,base);
    t->web->covered = (uint8_t)best;
}

/* Order -------------------------------------------------------------------- */

static int is_matrix_row(const Select *s, const Term *t) {
    if (t->kind != TERM_UNIFORM) return 0;
    const Type *type = s->p->graph->uniforms.items[t->leaf].type;
    while (type->base == BASE_ARRAY) type = type->element;
    return type->rows != 0;
}

static int is_tree_root(const Select *s, const Term *t) { return (!is_guarded(t) && t->rooted && (!t->packed || t->alone)) || (!is_register(s,t) && t->users.count != 1); }

/* The value that has to be evaluated for an operand. */
static Term *seen(Term *t) { return t->viewed ? t->viewed : t; }
static int is_apart(const Select *s, const Term *t);
/* The operations that read a texel itself and not one of its lanes. */
static unsigned reads_whole(const Term *x) {
    unsigned n = 0;
    for (uint32_t i = 0; i < x->users.count; ++i) for (unsigned k = 0; k < x->users.items[i]->count; ++k) if (x->users.items[i]->in[k].of == x) { ++n; break; }
    return n;
}
/* Registers needed for the operands (Sethi and Ullman). Leaves with several users and shared values do not count. */
static int label(Select *s, Term *t) {
    if (t->label >= 0) return t->label;
    if (t->kind == TERM_SAMPLE) return t->label = 1;
    int low = 0, high = 0;
    unsigned n = 0;
    for (unsigned k = 0; k < t->count; ++k) {
        Term *x = seen(t->in[k].of);
        int value;
        unsigned j = 0;
        while (j < k && seen(t->in[j].of) != x) ++j;
        if (j < k) continue;
        if (x->kind == TERM_LITERAL || is_apart(s,x)) value = 0;
        else if (is_register(s,x) && !x->secondary && !x->viewed) {
            if (x->users.count != 1 && !is_matrix_row(s,x)) continue;
            value = x->kind == TERM_INPUT || x->kind == TERM_QUERY;
        } else if (!is_tree_root(s,x)) value = x->secondary && !s->early ? 0 : label(s,x);
        else if (x->kind == TERM_SAMPLE && x == t->in[k].of && x->base == BASE_FLOAT && !x->secondary && reads_whole(x) == 1) value = 1;
        else continue;
        if (!n || value < low) low = value;
        if (!n || value > high) high = value;
        ++n;
    }
    if (s->p->cg->fragment && t->kind == TERM_JOIN && is_mapped(t)) t->label = 1; /* written lane by lane into one register */
    else t->label = !n || (s->early && !high) ? 1 : n == 1 ? high : high+(high == low);
    return t->label;
}

static void append(Select *s, Term *t) {
    if (t->issued) return;
    t->issued = 1;
    t->at = s->order.count;
    *PUSH(s->cg,s->order) = t;
}

/* A color of three lanes that is written with all four, which the other lanes have to follow. */
static int fills_color(const Term *t) { return t->color && !t->first && t->width == 3 && t->last && (t->kind == TERM_COPY || t->kind == TERM_MAD || (t->masked && t->base == BASE_HALF)); }

/* The single lanes of a vertex output and the copies of registers come in their order. */
static int kid_label(Select *s, Term *t, int part) { return part && (t->width == 1 || (t->kind == TERM_COPY && term_is_leaf(t->in[0].of))) ? 1 : label(s,t); }
/* No internal register survives the reading of a texture. So texels and the operations on halves come first, then the
 * operations on texels that need internal registers. */
static int has_sample(const Select *s, const Term *t) {
    if (t->kind == TERM_SAMPLE) return 1;
    if (is_register(s,t)) return 0;
    for (unsigned k = 0; k < t->count; ++k) {
        const Term *x = seen(t->in[k].of);
        if (!is_register(s,x) && !x->issued && has_sample(s,x)) return 1;
    }
    return 0;
}
static int sample_rank(const Select *s, const Term *t) {
    int half = is_half(t) || t->fused || (!t->formed && t->base == BASE_HALF && has_half_form(t));
    return half || t->kind == TERM_SAMPLE ? 0 : has_sample(s,t) ? 1 : 2;
}
/* The operands that have to be computed, the first one first. */
static unsigned ordered_kids(Select *s, const Term *t, Term **kids) {
    unsigned n = 0;
    for (unsigned k = 0; k < t->count; ++k) {
        Term *x = seen(t->in[t->fused == 2 ? (k+2)%3 : t->reversed ? t->count-1-k : k].of);
        unsigned j = 0;
        if (is_register(s,x) || (is_tree_root(s,x) && t->kind != TERM_PACK)) continue;
        while (j < n && kids[j] != x) ++j;
        if (j == n) kids[n++] = x;
    }
    int samples = 0;
    for (unsigned i = 0; i < n; ++i) samples = samples || has_sample(s,kids[i]);
    for (unsigned i = 1; i < n && samples; ++i) for (unsigned j = i; j > 0 && sample_rank(s,kids[j]) < sample_rank(s,kids[j-1]); --j) {
        Term *x = kids[j]; kids[j] = kids[j-1]; kids[j-1] = x;
    }
    return n;
}
static int halves_read(const Select *s, const Term *t, const Term *of, unsigned lane) {
    if (is_register(s,t)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if ((t->half && t->in[k].of == of && t->in[k].lane[0] == lane) || halves_read(s,t->in[k].of,of,lane)) return 1;
    return 0;
}
/* A sum of floats is computed as such from halves, whose constants become floats in the secondary program. */
static void keep_floats(Select *s, Term *x) {
    x->half = 0;
    for (unsigned k = 0; k < x->count; ++k) {
        Use *u = x->in+k;
        if (!is_uniform(u->of) || u->of->base != BASE_HALF) continue;
        Use whole = *u;
        Term *y = NULL;
        whole.negative = whole.absolute = 0;
        for (unsigned l = 1; l < x->width; ++l) if (u->lane[l] != u->lane[0]) s->failed = 1;
        for (uint32_t j = 0; j < s->widened.count && !y; ++j) {
            Term *w = s->widened.items[j];
            if (w->in[0].of == u->of && w->in[0].lane[0] == u->lane[0]) y = w;
        }
        if (!y) {
            y = copy_of(s,&whole,1);
            y->base = BASE_FLOAT;
            y->secondary = y->formed = 1;
            *PUSH(s->cg,s->widened) = y;
        }
        for (unsigned j = 0; j < x->count; ++j) if (j != k && halves_read(s,x->in[j].of,whole.of,whole.lane[0])) y->late = 1;
        u->of = y;
        memset(u->lane,0,4);
        u->unified = 1;
    }
}
/* One or two lanes are floats when the addend is one. */
static void note_float_sum(Select *s, Term *t) {
    if (is_register(s,t) || t->kind != TERM_MAD || t->width > 2 || t->base != BASE_FLOAT || t->color || t->in[2].of->base != BASE_FLOAT || only_uniforms(t)) return;
    choose_format(s,t);
    if (!t->half) return;
    uint32_t before = s->widened.count;
    keep_floats(s,t);
    for (uint32_t i = before; i < s->widened.count; ++i) for (uint32_t k = i; k > i-before; --k) { /* they are converted in their order, the last one of the list first */
        Term *x = s->widened.items[k]; s->widened.items[k] = s->widened.items[k-1]; s->widened.items[k-1] = x;
    }
}
/* So is a sum that is kept while a texture is read. */
static void note_crossing(Select *s, Term *t) {
    Term *kids[4];
    if (is_register(s,t)) return;
    unsigned n = ordered_kids(s,t,kids);
    for (unsigned i = 0; i < n; ++i) {
        Term *x = kids[i];
        int later = 0;
        for (unsigned j = i+1; j < n; ++j) later = later || has_sample(s,kids[j]);
        if (!later || !x->fused) continue;
        choose_format(s,x);
        if (x->half) keep_floats(s,x);
    }
    if (s->failed) cg_fail(s->cg,NULL,"this conversion of a uniform is not supported");
}
/* The computed value that a selection for a single lane of a color tests. */
static Term *tested_apart(Select *s, const Term *t) {
    if (t->color && t->kind == TERM_COPY) t = t->in[0].of;
    if (is_leaf(s,t) || !term_is_choice(t) || t->secondary || t->in[0].of->kind != TERM_COPY || t->in[0].of->moves != 1) return NULL;
    Term *x = t->in[0].of->in[0].of;
    return is_register(s,x) || x->issued || is_tree_root(s,x) ? NULL : x;
}
static int holds_mask(const Select *s, const Term *t, unsigned depth) {
    if (is_leaf(s,t) || !depth) return 0;
    if (t->masked) return 1;
    for (unsigned k = 0; k < t->count; ++k) if (holds_mask(s,t->in[k].of,depth-1)) return 1;
    return 0;
}
/* Whether a selection by one lane is below t. */
static int holds_single(const Select *s, const Term *t, unsigned depth) {
    if (is_leaf(s,t) || !depth || t->issued) return 0;
    if (t->masked || (term_is_choice(t) && t->width == 1 && !t->alone_at && t->base == BASE_FLOAT && !only_uniforms(t))) return 1;
    for (unsigned k = 0; k < t->count; ++k) if (holds_single(s,t->in[k].of,depth-1)) return 1;
    return 0;
}
static void issue_tree(Select *s, Term *t);
/* The masks below t come before everything else. */
static void issue_masks(Select *s, Term *t, unsigned depth) {
    if (is_leaf(s,t) || t->issued || !depth) return;
    if (term_is_mask(t)) { issue_tree(s,t); return; }
    for (unsigned k = 0; k < t->count; ++k) issue_masks(s,t->in[k].of,depth-1);
}
static int readers_allow(const Select *s, const Term *x, uint32_t from);
/* The test reads the variable itself when its copy is in a register of its own. */
static void leave_base(Select *s, Term *t) {
    if (t->kind != TERM_GUARD || t->width > 1 || t->in[1].of->kind != TERM_COPY || !readers_allow(s,t,0)) return;
    for (unsigned k = 0; k < 2; ++k) {
        Use *u = t->in[0].of->in+k;
        if (u->of != t->in[1].of) continue;
        *u = t->in[1].of->in[0];
        u->unified = 1;
    }
}
/* The operation for the last lane of a color comes behind the one for the others, its operands may come before that. */
static void issue_last(Select *s, const Term *join) {
    Term *xyz = join->in[0].of, *w = join->in[3].of, *kids[4];
    if (!s->p->cg->fragment || join->width != 4 || xyz->width != 3 || w->width != 1 || w == xyz || is_leaf(s,xyz) || is_leaf(s,w) || w->issued || xyz->issued) return;
    if (is_tree_root(s,xyz) || is_tree_root(s,w) || xyz->kind == TERM_GUARD || w->kind == TERM_GUARD || term_is_choice(xyz) || term_is_choice(w) || has_sample(s,xyz) || has_sample(s,w) || w->kind == TERM_COPY || xyz->kind == TERM_COPY) return;
    unsigned n = ordered_kids(s,w,kids);
    for (unsigned i = 1; i < n; ++i) for (unsigned j = i; j > 0 && label(s,kids[j]) > label(s,kids[j-1]); --j) { Term *x = kids[j]; kids[j] = kids[j-1]; kids[j-1] = x; }
    for (unsigned i = 0; i < n; ++i) if (!is_tree_root(s,kids[i]) && !kids[i]->issued && label(s,kids[i]) >= label(s,xyz)) issue_tree(s,kids[i]);
    issue_tree(s,xyz);
}
/* Two lanes that are only copied into one register. */
static int is_gather(const Select *s, const Term *t) {
    return t->kind == TERM_JOIN && t->width == 2 && is_leaf(s,t->in[0].of) && is_leaf(s,t->in[1].of);
}
/* The lanes of a coordinate come one after the other behind what they are computed from. */
static int issue_lanes(Select *s, Term *t) {
    if (!s->p->cg->fragment || s->early || t->kind != TERM_JOIN || t->width != 2 || t->base != BASE_FLOAT || t->color || is_mapped(t)) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) if (t->users.items[i]->color || t->users.items[i]->kind == TERM_PACK) return 0;
    for (unsigned l = 0; l < 2; ++l) if (is_leaf(s,t->in[l].of) || is_tree_root(s,t->in[l].of) || has_sample(s,t->in[l].of)) return 0;
    for (unsigned l = 0; l < 2; ++l) for (unsigned k = 0; k < t->in[l].of->count; ++k) {
        Term *x = t->in[l].of->in[k].of;
        if (!is_register(s,x) && !is_tree_root(s,x) && !x->issued) issue_tree(s,x);
    }
    if (!t->in[0].of->issued && !t->in[1].of->issued) t->in[0].of->beside = t->in[1].of;
    for (unsigned l = 0; l < 2; ++l) if (!t->in[l].of->issued) issue_tree(s,t->in[l].of);
    append(s,t);
    return 1;
}
static void issue_tree(Select *s, Term *t) {
    Term *kids[4];
    if (issue_lanes(s,t)) return;
    if (t->kind == TERM_JOIN) issue_last(s,t);
    if (t->after && !t->after->issued) issue_tree(s,t->after);
    if (t->kind == TERM_GUARD) { /* a test that reads the first value comes behind it, and so does one that needs its predicate */
        Term *first = t->in[1].of;
        if (first->kind == TERM_GUARD ? first->in[0].of != t->in[0].of : first->kind != TERM_COPY && t->body && !t->both) if (!first->issued) issue_tree(s,first);
        Term *base = t->in[1].of;
        for (unsigned k = 0; k < t->in[2].of->count && !readers_allow(s,t,0) && t->width == 1 && t->owned && base->in[0].lane[0] == LANE_X && !base->in[0].negative && !base->in[0].absolute; ++k) {
            Use *u = t->in[2].of->in+k; /* other lanes are loaded with it */
            if (u->of != base->in[0].of || t->in[2].of->kind == TERM_DOT || u->lane[0] > LANE_W) continue;
            u->of = base;
            u->unified = 0;
            if (base->width > u->lane[0]) continue;
            base->width = (uint8_t)(u->lane[0]+1);
            base->live = (uint8_t)((1u<<base->width)-1);
            for (unsigned l = 0; l < base->width; ++l) base->in[0].lane[l] = (uint8_t)l;
        }
        for (unsigned k = 0; k < 3; ++k) if (!t->in[k].of->issued) issue_tree(s,t->in[k].of);
        append(s,t);
        return;
    }
    unsigned n = ordered_kids(s,t,kids);
    for (unsigned i = 0; i < n && (t->kind == TERM_JOIN || t->kind == TERM_PACK); ++i) { /* it comes before the other lanes */
        Term *x = tested_apart(s,kids[i]);
        int first = x != NULL;
        for (unsigned j = 0; j < n && first && t->kind == TERM_PACK; ++j) first = j == i || label(s,kids[j]) <= label(s,x);
        if (first) issue_tree(s,x);
    }
    if (n == 2 && t->width == 2 && t->unfused && is_gather(s,kids[1]) && !is_gather(s,kids[0])) { /* copied lanes come first */
        issue_tree(s,kids[1]);
        n = 1;
    }
    int lanes = t->kind == TERM_PACK; /* the operations on halves of a color come in the order of its lanes */
    for (unsigned i = 0; i < n; ++i) lanes = lanes && kids[i]->color && kids[i]->base == BASE_HALF;
    int parts = t->kind == TERM_PACK && !s->p->cg->fragment;
    int samples = 0;
    for (unsigned i = 0; i < n; ++i) samples = samples || has_sample(s,kids[i]);
    for (unsigned i = 1; i < n && !lanes; ++i) for (unsigned j = i; j > 0 && (!samples || sample_rank(s,kids[j]) == sample_rank(s,kids[j-1])) && kid_label(s,kids[j],parts) > kid_label(s,kids[j-1],parts); --j) {
        Term *x = kids[j]; kids[j] = kids[j-1]; kids[j-1] = x;
    }
    for (unsigned i = 1; i < n && s->p->cg->fragment && !term_is_choice(t) && t->kind != TERM_PACK && t->kind != TERM_JOIN; ++i) /* selections by one lane are blocks of their own */
        for (unsigned j = i; j > 0 && holds_single(s,kids[j],16) && (!holds_single(s,kids[j-1],16) || (holds_mask(s,kids[j],16) && holds_mask(s,kids[j-1],16) && kids[j]->place < kids[j-1]->place)); --j) { Term *x = kids[j]; kids[j] = kids[j-1]; kids[j-1] = x; }
    for (unsigned i = 0; i < n && (t->masked || t->in[0].of->bytes); ++i) if (kids[i] == t->in[0].of) { /* the condition is copied before the values are loaded, or converted behind them */
        Term *x = kids[i];
        int widened = 0;
        for (unsigned j = 0; j < n; ++j) widened = widened || (t->returned && kids[j]->moves == 4 && !only_uniforms(x));
        if (is_half(t) && !x->bytes && !widened) {
            if (x->in[0].of && !is_leaf(s,x->in[0].of) && !x->in[0].of->issued) issue_tree(s,x->in[0].of);
            for (unsigned j = i; j+1 < n; ++j) kids[j] = kids[j+1];
            kids[n-1] = x;
        } else {
            for (unsigned j = i; j > 0; --j) kids[j] = kids[j-1];
            kids[0] = x;
            for (unsigned j = 1; j < n && !is_half(t) && t->masked; ++j) if ((kids[j]->kind != TERM_COPY && kids[j]->kind != TERM_ONE) || kids[j]->in[0].negative || kids[j]->in[0].absolute) {
                Term *of = x->kind == TERM_COPY ? x->in[0].of : x;
                if (!is_leaf(s,of) && of != x && !of->issued) issue_tree(s,of);
                Term *y = kids[j]; kids[j] = kids[j-1]; kids[j-1] = y;
            }
        }
        break;
    }
    if (term_is_choice(t) && (t->width == 1 || t->alone_at)) for (unsigned turn = 1; turn < (is_half(t) ? 3u : 2u); ++turn) for (unsigned i = 0, end = n; i < end;) { /* lanes and then words are moved behind the computed values */
        Term *x = kids[i];
        if (is_half(t) ? x->moves != turn : !x->moves || x->moves > 2) { ++i; continue; }
        for (unsigned j = i+1; j < n; ++j) kids[j-1] = kids[j];
        kids[n-1] = x;
        --end;
    }
    if (term_is_choice(t) && t->width == 4 && !t->masked && t->in[0].of->moves) for (unsigned i = 1; i < n; ++i) if (kids[i] == t->in[0].of) { /* the condition is copied before a value moves to lane x */
        for (unsigned j = i; j > 0; --j) kids[j] = kids[j-1];
        kids[0] = t->in[0].of;
        break;
    }
    if (term_is_choice(t) && t->width == 1) for (unsigned i = 0; i+1 < n; ++i) { /* lanes of varyings are moved before those of texels */
        Term *x = kids[i], *y = kids[i+1];
        if (x == t->in[0].of || y == t->in[0].of || !x->moves || !y->moves || x->secondary || y->secondary) continue;
        if (is_texel(x->in[0].of) && y->in[0].of->kind == TERM_INPUT) { kids[i] = y; kids[i+1] = x; }
    }
    for (unsigned i = 0; i+1 < n && term_is_choice(t) && t->width == 1 && t->in[0].of->moves == 2 && term_is_mask(t->in[0].of->in[0].of); ++i) if (kids[i] == t->in[0].of) { kids[i] = kids[i+1]; kids[i+1] = t->in[0].of; }
    for (unsigned i = 1; i < n && term_is_choice(t) && t->width == 1 && !is_half(t) && t->in[0].of->width == 4 && !only_uniforms(t->in[0].of); ++i) if (kids[i] == t->in[0].of && (is_moved(kids[i-1]) || (t->in[0].of->leads && kids[i-1]->moves == 2))) { kids[i] = kids[i-1]; kids[i-1] = t->in[0].of; }
    for (unsigned i = 0; i+1 < n && term_is_choice(t) && t->in[0].of->leads && only_uniforms(t->in[0].of); ++i) if (kids[i] == t->in[0].of && is_moved(kids[i+1])) { kids[i] = kids[i+1]; kids[i+1] = t->in[0].of; }
    for (unsigned i = 1; i < n && t->alone_at; ++i) if (kids[i] == t->in[0].of && kids[i-1]->moves == 1) { kids[i] = kids[i-1]; kids[i-1] = t->in[0].of; }
    for (unsigned i = n; i-- > 0;) if (t->kind == TERM_PACK && kids[i]->color && kids[i]->kind == TERM_COPY && kids[i]->in[0].of->kind == TERM_QUERY && holds_half(s,kids[i]->in[0].of)) for (unsigned j = i; j+1 < n; ++j) {
        Term *x = kids[j]; kids[j] = kids[j+1]; kids[j+1] = x;
    }
    for (unsigned i = 1; i < n; ++i) if (t->kind == TERM_PACK && fills_color(kids[i])) for (unsigned j = i; j > 0; --j) {
        Term *x = kids[j]; kids[j] = kids[j-1]; kids[j-1] = x;
    }
    for (unsigned i = 0; i < n && t->kind == TERM_PACK; ++i) { /* a texel that becomes a half does so before the other lanes */
        Term *x = kids[i]->in[0].of;
        if (!(kids[i]->color && kids[i]->kind == TERM_COPY && x->kind == TERM_COPY && x->half && !x->secondary && is_leaf(s,x->in[0].of) && !is_tree_root(s,x))) continue;
        for (unsigned k = 0; k < n; ++k) issue_masks(s,kids[k],8);
        issue_tree(s,x);
    }
    for (unsigned i = 0; i < n; ++i) {
        if (kids[i]->issued && !is_tree_root(s,kids[i])) continue;
        if (!is_tree_root(s,kids[i])) { issue_tree(s,kids[i]); continue; }
        if (kids[i]->kind == TERM_SAMPLE) continue; /* it is the color */
        Term *keep = NEW(s->cg,Term);
        keep->kind = TERM_KEEP;
        keep->in[0].of = kids[i];
        keep->first = (uint16_t)(s->p->output_register[t->leaf]+kids[i]->position);
        append(s,keep);
    }
    append(s,t);
}

static int tree_ready(const Select *s, const Term *t) {
    if (t->after && !t->after->issued && !is_register(s,t->after) && !tree_ready(s,t->after)) return 0;
    for (unsigned k = 0; k < t->count; ++k) {
        const Term *x = seen(t->in[k].of);
        if (is_register(s,x)) continue;
        if (is_tree_root(s,x) ? !x->issued : !tree_ready(s,x)) return 0;
    }
    return 1;
}

/* The number of halves of x that t occupies, from the first one on. Most operands
 * that read the upper half only name its registers and leave the lower one alone. */
static unsigned halves(const Select *s, const Term *t, const Term *x) {
    unsigned top = 0;
    int whole = 0;
    if (term_is_scalar(t)) for (uint32_t i = 0; i < x->users.count; ++i) { /* the lanes of one function */
        const Term *y = x->users.items[i];
        if (y->kind != t->kind || y->place != t->place) continue;
        for (unsigned k = 0; k < y->count; ++k) if (y->in[k].of == x) {
            if (y->in[k].lane[0]/2+1u > top) top = y->in[k].lane[0]/2+1u;
            whole = whole || y->in[k].lane[0] < 2;
        }
    } else for (unsigned k = 0; k < t->count; ++k) {
        const Use *u = t->in+k;
        if (u->of != x) continue;
        int fixed = t->kind == TERM_JOIN ? !s->p->cg->fragment && !t->rooted : t->kind != TERM_MAD && !term_is_scalar(t) && (t->kind == TERM_DOT || k == first_operand(t));
        for (unsigned l = 0; l < term_reads(t); ++l) if (u->lane[l] <= LANE_W) {
            if (u->lane[l]/2+1u > top) top = u->lane[l]/2+1u;
            whole = whole || fixed || u->lane[l] < 2;
        }
    }
    return whole ? top : 0;
}

static int is_whole_output(const Program *p, unsigned at);
/* The only lane of an output that is a uniform goes there with the other copies at the end. */
static int is_behind(const Select *s, const Term *t) {
    return !s->early && !s->p->cg->fragment && t->rooted && t->kind == TERM_COPY && !t->edge &&
           ((t->in[0].of->secondary && (t->width > 1 || is_whole_output(s->p,t->first))) || (t->width == 1 && t->in[0].of->kind == TERM_LITERAL && is_whole_output(s->p,t->first)));
}
/* A plain copy of an input goes to the front when nothing else reads its registers. Otherwise the beginning
   of an output goes to the end and other parts stay where they are. */
static int copy_place(const Select *s, const Term *t) {
    const Term *x = t->in[0].of;
    if (is_behind(s,t)) return 1;
    if (!t->edge || fills_color(t) || t->sparse) return 0;
    if (t->color && holds_half(s,x)) return 1;
    for (uint32_t i = 0; i < x->users.count; ++i) {
        const Term *user = x->users.items[i];
        if (user == t) continue;
        if (user->edge ? user->in[0].lane[0] == t->in[0].lane[0] : halves(s,user,x) > t->in[0].lane[0]/2u) return !t->inner;
    }
    return -1;
}

/* The parts of one output are evaluated together, apart from copies at the edges of the program. */
static void add_packs(Select *s) {
    for (uint32_t i = 0; i < s->roots.count; ++i) {
        if (s->roots.items[i].term->kind == TERM_TEST || s->roots.items[i].term->sparse || (i && s->roots.items[i].output == s->roots.items[i-1].output)) continue;
        Term *pack = NULL, *only = s->roots.items[i].term;
        if (only->width == 1 && (i+1 == s->roots.count || s->roots.items[i+1].output != s->roots.items[i].output)) {
            for (uint32_t k = 0; k < s->roots.count; ++k) if (s->roots.items[k].term == only && s->roots.items[k].output != s->roots.items[i].output &&
                ((k && s->roots.items[k-1].output == s->roots.items[k].output) || (k+1 < s->roots.count && s->roots.items[k+1].output == s->roots.items[k].output))) only->alone = 1;
            if (only->alone) {
                /* The output that begins with the lane holds it and the others get copies, but the second row stays among the others. */
                const Root *home = s->roots.items;
                unsigned to = s->roots.items[i].first;
                while (home->term != only || home->first != only->first) ++home;
                unsigned lane = home->first-s->p->output_register[home->output];
                if (lane == 1 && to & 1) only->alone = 0;
                else if (lane) only->first = (uint16_t)to;
                continue;
            }
        }
        for (uint32_t k = i, n = 0; k < s->roots.count && s->roots.items[k].output == s->roots.items[i].output; ++k) {
            Term *t = s->roots.items[k].term;
            if (t->packed || t->sparse || copy_place(s,t)) continue;
            if (!pack) {
                pack = NEW(s->cg,Term);
                pack->kind = TERM_PACK;
                pack->rooted = pack->direct = 1;
                pack->first = s->roots.items[k].first;
                pack->leaf = s->roots.items[k].output;
                *PUSH(s->cg,s->packs) = pack;
            }
            Use *u = pack->in+n++;
            u->of = t;
            u->unified = 1;
            t->pack = pack;
            t->position = (uint8_t)(s->roots.items[k].first-s->p->output_register[pack->leaf]);
            pack->count = (uint8_t)n;
            if (t->place > pack->place) pack->place = t->place;
        }
        for (unsigned k = 0; pack && k < pack->count; ++k) pack->in[k].of->packed = 1;
    }
    s->tops.count = 0;
    for (uint32_t i = 0; i < s->roots.count; ++i) if (!s->roots.items[i].term->packed) *PUSH(s->cg,s->tops) = s->roots.items[i].term;
    for (uint32_t i = 0; i < s->packs.count; ++i) *PUSH(s->cg,s->tops) = s->packs.items[i];
}

/* An operand that is put together from the parts of one output is that output. */
static void read_packs(Select *s, Term *t) {
    if (is_register(s,t) || t->kind == TERM_PACK) return;
    for (unsigned k = 0; k < t->count; ++k) {
        Use *u = t->in+k;
        const Term *join = u->of;
        uint8_t lane[4];
        Term *pack = NULL;
        unsigned n = term_reads(t);
        if (join->kind == TERM_DOT && join->width == 1 && join->pack && !join->alone && !(join->pack->first & 1) && (join->position == 1 || t->width > 1)) {
            /* The second row is computed behind the first one. */
            for (unsigned l = 0; l < n; ++l) if (u->lane[l] <= LANE_W) u->lane[l] = (uint8_t)(join->first-join->pack->first);
            if (join->first-join->pack->first >= join->pack->width) join->pack->width = (uint8_t)(join->first-join->pack->first+1);
            u->of = join->pack;
            u->unified = 1;
            continue;
        }
        if (join->kind != TERM_JOIN || join->rooted || is_leaf(s,join)) continue;
        for (unsigned l = 0; l < n; ++l) {
            lane[l] = u->lane[l];
            if (u->lane[l] > LANE_W) continue;
            const Use *part = join->in+u->lane[l];
            const Term *x = part->of;
            Term *of = x->alone ? NULL : x->pack;
            if (!of || (pack && of != pack) || x->kind != TERM_DOT || x->width != 1 || part->negative || part->absolute || of->first & 1) { pack = NULL; break; }
            pack = of;
            lane[l] = (uint8_t)(x->first-of->first);
        }
        if (!pack) continue;
        u->of = pack;
        memcpy(u->lane,lane,n);
        u->unified = 1;
        for (unsigned m = 0; m < pack->count; ++m) {
            const Term *x = pack->in[m].of;
            if (x->first+x->width-pack->first > pack->width) pack->width = (uint8_t)(x->first+x->width-pack->first);
        }
    }
}

/* What a discard needs is evaluated before it, the rest behind it. */
static void take_turn(Select *s, Term *t, uint32_t turn) {
    if (t->turn || is_register(s,t)) return;
    t->turn = turn;
    if (t->viewed) take_turn(s,t->viewed,turn);
    for (unsigned k = 0; k < t->count; ++k) take_turn(s,seen(t->in[k].of),turn);
}
static int comes_before(Select *s, const Term *a, const Term *b) {
    if (a->turn != b->turn) return a->turn-1u < b->turn-1u;
    int shared_a = a->users.count > 0, shared_b = b->users.count > 0;
    if (shared_a != shared_b) return shared_a;
    if (a->color && b->color && fills_color(a) != fills_color(b)) return fills_color(a);
    if (label(s,(Term *)a) != label(s,(Term *)b)) return label(s,(Term *)a) > label(s,(Term *)b);
    if (shared_a && (a->kind == TERM_MAD) != (b->kind == TERM_MAD)) return b->kind == TERM_MAD;
    if (!shared_a && a->first != b->first) return a->first < b->first;
    return a->place < b->place;
}

/* A selection that one lane decides by a comparison: what does not belong to it comes behind it. */
static int is_apart(const Select *s, const Term *t) {
    return term_is_choice(t) && t->base != BASE_HALF && !t->color && !t->alone_at && !is_register(s,t) && !only_uniforms(t) && (t->masked || t->in[0].of->bytes);
}
static void collect_apart(Select *s, Term *t) {
    if (!is_apart(s,t)) return;
    *PUSH(s->cg,s->apart) = t;
    for (uint32_t i = s->apart.count-1; i > 0 && s->apart.items[i-1]->place > t->place; --i) {
        s->apart.items[i] = s->apart.items[i-1];
        s->apart.items[i-1] = t;
    }
}
/* Values of one lane do not move behind a selection. */
static void collect_single(Select *s, Term *t) {
    if (t->width != 1 || !t->place || is_leaf(s,t) || is_register(s,t) || only_uniforms(t) || t->kind == TERM_GUARD || t->kind == TERM_SAMPLE || t->kind == TERM_TEST || t->kind == TERM_COPY || is_apart(s,t) || t->color || t->target || term_is_mask(t) || is_half(t)) return;
    *PUSH(s->cg,s->singles) = t;
}
static void issue_tree(Select *s, Term *t);
static void issue_singles(Select *s, const Term *block) {
    uint32_t opens = term_opens(s->p,block->place), first = s->found.count;
    Term *mask = block->in[0].of;
    if (!block->masked || block->width < 2) return;
    while (mask->kind == TERM_COPY) mask = mask->in[0].of;
    if (is_leaf(s,mask) || only_uniforms(mask)) mask = NULL;
    for (uint32_t i = 0; i < s->singles.count; ++i) {
        Term *t = s->singles.items[i];
        int inner = t->users.count > 0;
        if (t->issued || t->place >= opens || !tree_ready(s,t)) continue;
        for (uint32_t k = 0; k < t->users.count; ++k) inner = inner && t->users.items[k]->width == 1 && t->users.items[k]->place && t->users.items[k]->place < opens;
        if (inner || t == mask) continue;
        *PUSH(s->cg,s->found) = t;
        for (uint32_t k = s->found.count-1; k > first; --k) {
            Term *a = s->found.items[k-1], *b = s->found.items[k];
            if (label(s,a) > label(s,b) || (label(s,a) == label(s,b) && a->place <= b->place)) break;
            s->found.items[k-1] = b;
            s->found.items[k] = a;
        }
    }
    for (uint32_t i = first; i < s->found.count; ++i) {
        Term *t = s->found.items[i];
        if (mask && !mask->issued && label(s,t) <= label(s,mask)) issue_tree(s,mask);
        uint32_t begin = s->order.count;
        if (!t->issued) issue_tree(s,t);
        for (uint32_t k = begin; k < s->order.count; ++k) s->order.items[k]->ahead = s->order.items[k]->width == 1;
    }
    s->found.count = first;
}
static void collect_tree(Select *s, Term *t) { if (!is_register(s,t) && is_tree_root(s,t)) *PUSH(s->cg,s->trees) = t; }

static void copies_at(Select *s, int place) {
    for (;;) {
        Term *best = NULL;
        for (uint32_t i = 0; i < s->trees.count; ++i) {
            Term *t = s->trees.items[i];
            if (!t->issued && (t->edge || is_behind(s,t)) && copy_place(s,t) == place && (!best || t->first < best->first)) best = t;
        }
        if (!best) return;
        append(s,best);
    }
}

/* The selections by a mask come before the operations around them, in the order of the program. */
static Term *next_block(const Select *s, Term *t, unsigned depth) {
    Term *best = NULL;
    if (is_leaf(s,t) || t->issued || !depth || is_register(s,t)) return NULL;
    if (t->kind == TERM_GUARD) return t;
    for (unsigned k = 0, from = 0; k < t->count; ++k) {
        Term *x = next_block(s,t->in[k].of,depth-1);
        if (!x) continue;
        int loose = best && term_is_choice(x) && term_is_choice(best) && !is_block(s,x) && !is_block(s,best); /* values of one operation */
        int first = !best || (!loose && x->place < best->place);
        if (best && x->kind == TERM_GUARD && best->kind == TERM_GUARD && x->in[0].of != best->in[0].of) first = label((Select *)s,t->in[k].of) >= label((Select *)s,t->in[from].of);
        if (first) { best = x; from = k; }
    }
    return best ? best : term_is_choice(t) && !is_tree_root(s,t) && !t->color && !t->alone_at && (t->masked || t->in[0].of->bytes || (t->width == 1 && t->base == BASE_FLOAT && !only_uniforms(t) && !t->target)) ? t : NULL;
}
static void issue_blocks(Select *s, Term *t) {
    for (Term *x; (x = next_block(s,t,16)) != NULL && x != t;) issue_tree(s,x);
}
/* Values with one user form trees below the outputs and the shared values. A
 * tree is walked depth first, the operand that needs more registers first.
 * Shared values come as soon as their operands are there, then the outputs. */
static void sequence(Select *s) {
    walk(s,collect_tree);
    for (uint32_t i = 0; i < s->tops.count; ++i) if (s->tops.items[i]->kind == TERM_TEST) take_turn(s,s->tops.items[i],s->tops.items[i]->place+1u);
    s->apart.count = s->singles.count = 0;
    if (s->p->cg->fragment && !s->early) walk(s,collect_apart);
    if (s->apart.count) walk(s,collect_single);
    for (uint32_t i = 0; i < s->apart.count; ++i) take_turn(s,s->apart.items[i],0x40000000u+s->apart.items[i]->place);
    copies_at(s,-1);
    for (uint32_t next = 0;;) {
        Term *best = NULL;
        for (uint32_t i = 0; i < s->trees.count; ++i) {
            Term *t = s->trees.items[i];
            if (t->issued || copy_place(s,t) || !tree_ready(s,t)) continue;
            if (!best || comes_before(s,t,best)) best = t;
        }
        while (next < s->apart.count && s->apart.items[next]->issued) ++next;
        if (next < s->apart.count && (!best || best->turn-1u >= s->apart.items[next]->turn)) { issue_singles(s,s->apart.items[next]); issue_tree(s,s->apart.items[next]); continue; }
        if (!best) {
            for (uint32_t i = 0; i < s->trees.count; ++i) if (!s->trees.items[i]->issued && !copy_place(s,s->trees.items[i])) cg_fail(s->cg,NULL,"internal error: a value is never computed");
            break;
        }
        if (s->p->cg->fragment && !s->early) issue_blocks(s,best);
        if (is_guarded(best) && best->target->in[1].of == best && best->kind == TERM_COPY) { /* the condition stands before the copy of a variable that it does not read */
            Term *test = best->target->in[0].of;
            if (!test->issued && test->in[0].of != best && test->in[1].of != best) issue_tree(s,test);
        }
        if (!best->issued) issue_tree(s,best);
    }
    copies_at(s,1);
    align_operands(s);
}

/* Legality ----------------------------------------------------------------- */

/* The internal operands of t, seen as if x were in the unified registers. */
static unsigned internal_operands(const Term *t, const Term *x) {
    unsigned mask = 0;
    for (unsigned k = 0; k < t->count; ++k) if (!t->in[k].unified && t->in[k].of != x) mask |= 1u<<k;
    return mask;
}

/* Lanes of the instructions that compute the value by halves. */
static Pieces pieces(const Term *t) {
    Pieces out = {{{{0},0}},0};
    int last = -1;
    if (is_half(t)) {
        out.count = 1;
        for (unsigned l = 0; l < t->width; ++l) if ((!t->secondary && !t->alone_at && !t->sparse && t->moves != 1) || t->live>>l & 1) out.item[0].lane[out.item[0].count++] = (uint8_t)l;
        return out;
    }
    for (unsigned l = 0; l < t->width; ++l) {
        if (!(t->live>>l & 1)) continue;
        int half = (int)((t->rooted ? t->first : t->target ? t->shift : 0u)+l)/2;
        if (t->width == 1 || half != last) ++out.count;
        Piece *q = out.item+out.count-1;
        q->lane[q->count++] = (uint8_t)l;
        last = half;
    }
    return out;
}
static int is_register_pair(const Piece *q) { return q->count == 2 && !(q->lane[0] & 1) && q->lane[1] == q->lane[0]+1; }

static int dot_fits(const Select *s, const Term *t, unsigned in) {
    if (t->lanes == 2 && !t->half && s->p->cg->fragment) {
        int natural = 0;
        for (unsigned b = 0; b < 2; ++b) if (in_order(t->in+b,2) && !t->in[b].negative && !t->in[b].absolute) {
            if (in>>b & 1) return 1;
            natural |= is_leaf(s,t->in[b].of) ? 1 : 2;
        }
        return natural ? 0 : !is_leaf(s,t->in[1].of) || in>>1 & 1; /* the second operand is copied */
    }
    for (unsigned b = 0; b < 2; ++b)
        if (in>>b & 1 && !t->in[b].negative && ((is_leaf(s,t->in[b].of) && !has_constant(t->in+b,t->lanes)) || fits(cg_second_swizzles,t->in+b,(1u<<t->lanes)-1))) return 1;
    return 0;
}

/* The mad of four lanes reads one factor from any register, the other operands from internal ones. */
static int one_outside(unsigned in) {
    return (in & 3) != 0; /* its sign is that of the product */
}
static int is_long_mad(const Select *s, const Term *t, unsigned in) {
    if (!(in & 4) || !one_outside(in)) return 0;
    if (in & 1 && t->in[0].negative != t->in[1].negative && s->p->cg->fragment) return 0; /* the first factor has the sign, and only the operand outside can have one */
    for (unsigned k = 0; k < 3; ++k) if (!fits(ANY,t->in+k,t->live) && !(t->width == 4 && listed("xyz1",t->in+k,4)) && !(in>>k & 1 && is_leaf(s,t->in[k].of))) return 0;
    return 1;
}

/* The second source of a whole operation can read operand k. */
static int second_reads(const Select *s, const Term *t, unsigned in, unsigned k) {
    const Use *u = t->in+k;
    uint8_t lane[4] = {0};
    if (u->negative && t->kind == TERM_ADD && t->width == 3 && s->p->cg->fragment && !s->early && !s->finished && !(in>>(1-k) & 1) &&
        !(t->in[1-k].of->web && t->in[1-k].of->web->under)) return 0; /* see keep_phantom */
    if (u->negative) return t->width < 4 && (t->kind == TERM_ADD || t->kind == TERM_MUL) && in>>k & 1 && !t->in[1-k].negative; /* a mad has signs everywhere */
    if (in>>k & 1) return is_leaf(s,u->of) || fits(cg_second_swizzles,u,t->live);
    int half = -1;
    for (unsigned l = 0; l < t->width && l < 4; ++l) {
        if (!(t->live>>l & 1)) continue;
        if (u->lane[l] > LANE_W || (half >= 0 && half != u->lane[l]/2)) return 0;
        half = u->lane[l]/2;
        lane[l] = u->lane[l]%2;
    }
    return in_table(cg_second_swizzles,lane,t->live,0);
}

/* One instruction can compute three or four lanes into an internal register. */
static int whole_fits(const Select *s, const Term *t, unsigned in) {
    if (t->kind == TERM_DOT) return dot_fits(s,t,in);
    if (term_is_choice(t)) { /* the values share a swizzle, which constants do not need */
        int same[2], constant[2];
        for (unsigned k = 0; k < 2; ++k) {
            const Use *u = t->in+1+k;
            same[k] = is_even(u,t->width);
            constant[k] = u->of->kind == TERM_LITERAL && same[k] && is_hardware_constant(u->of->bits[u->lane[0]]) && (t->width == 4 || !u->of->bits[u->lane[0]]);
        }
        if (!(in & 1)) return 0;
        for (unsigned k = 0; k < 2; ++k) if (!(in>>(k+1) & 1) && !(same[k] && (same[1-k] || (constant[k] && !t->secondary)))) return 0;
        return 1;
    }
    if (t->kind == TERM_MAD) {
        if (is_long_mad(s,t,in)) return 1;
        for (unsigned a = 0; a < 2; ++a) {
            unsigned b = 1-a;
            int one_a = !(in>>a & 1) && same_lanes(t->in+a,t->width) && t->in[a].of->kind == TERM_INPUT;
            int one_b = !(in>>b & 1) && same_lanes(t->in+b,t->width), one_c = !(in>>2 & 1) && same_lanes(t->in+2,t->width);
            if (((in>>a & 1 && fits(HALF_MAD[0],t->in+a,t->live)) || one_a) && ((in>>b & 1 && fits(HALF_MAD[1],t->in+b,t->live)) || one_b) &&
                ((in>>2 & 1 && fits(HALF_MAD[2],t->in+2,t->live)) || one_c)) return 1;
        }
        return 0;
    }
    if (term_is_pair(t)) return second_reads(s,t,in,0) || second_reads(s,t,in,1);
    if (t->kind == TERM_FRACTION || t->kind == TERM_DDX || t->kind == TERM_DDY) return second_reads(s,t,in,t->count-1u);
    return 1;
}

/* The secondary program arranges the pairs of a uniform operand of a mad when the hardware has no swizzle for the operand. */
static int in_mad_tables(const Term *t, unsigned k) {
    const Use *u = t->in+k;
    return fits(ANY,u,t->live) || (k < 2 && (fits(HALF_MAD[0],u,t->live) || fits(HALF_MAD[1],u,t->live)));
}
static int is_settled(const Select *s, const Term *t, unsigned k) {
    const Use *u = t->in+k;
    if (s->early || t->kind != TERM_MAD || is_half(t) || t->secondary || t->width < 2 || u->of->kind != TERM_UNIFORM || u->of->base != BASE_FLOAT || has_constant(u,t->width)) return 0;
    if (listed(COPIED[t->width-2][k < 2 ? 0 : 2],u,t->width)) return 1;
    if (k < 2 && t->in[2].of == u->of && t->width < 4 && listed(COPIED[t->width-2][2],u,t->width) && !is_settled(s,t,2)) return 1; /* two copies of it will not do */
    return t->width > 2 && !in_mad_tables(t,k);
}

/* A unified operand of a mad by halves. Its pairs lie in one register each, or a copy arranges them. */
static int copyable(const Select *s, const Term *t, unsigned in, unsigned k) {
    Pieces q = pieces(t);
    unsigned bad = 0;
    if (t->width == 1 || is_settled(s,t,k)) return 1;
    if (t->width == 4 && fits(ANY,t->in+k,t->live)) { /* beside a natural operand and a single lane */
        int alone = k == 2;
        /* A factor is the first to give up its copy unless the other one is also copied to an output. */
        for (uint32_t i = 0; i < t->in[!k].of->users.count && !alone; ++i) alone = t->in[!k].of->users.items[i]->kind == TERM_COPY;
        for (unsigned j = 0; j < 3; ++j) alone = alone && (j == k || !(in>>j & 1) || (is_leaf(s,t->in[j].of) && same_lanes(t->in+j,4)));
        if (alone) return 1;
    }
    for (unsigned i = 0; i < q.count; ++i) bad += is_register_pair(q.item+i) && !fits_pair(NATURAL,t->in+k,q.item[i].lane,2);
    return !bad || listed(COPIED[t->width-2][k < 2 ? 0 : 2],t->in+k,t->width);
}
static int half_mad_reads(const Select *s, const Term *t, unsigned in, unsigned k, unsigned source) {
    if (!(in>>k & 1)) return copyable(s,t,in,k);
    if (s->samples && t->width == 2 && is_leaf(s,t->in[k].of)) return 1; /* it can be read where it is */
    if (is_leaf(s,t->in[k].of) && !fits(ANY,t->in+k,t->live)) return k < 2 || t->width < 4; /* its copy has the lanes in this order */
    Pieces q = pieces(t);
    for (unsigned i = 0; i < q.count; ++i) if (is_register_pair(q.item+i) && !fits_pair(HALF_MAD[source],t->in+k,q.item[i].lane,2)) return 0;
    return 1;
}

static int parts_fit(const Select *s, const Term *t, unsigned in) {
    if (t->kind == TERM_DOT) return dot_fits(s,t,in);
    if (t->width == 1 || t->kind == TERM_ONE || t->kind == TERM_COPY || t->kind == TERM_JOIN) return 1;
    if (t->kind == TERM_MAD) {
        if (is_long_mad(s,t,in)) return 1;
        return half_mad_reads(s,t,in,2,2) && ((half_mad_reads(s,t,in,0,0) && half_mad_reads(s,t,in,1,1)) ||
                                              (half_mad_reads(s,t,in,1,0) && half_mad_reads(s,t,in,0,1)));
    }
    Pieces q = pieces(t);
    for (unsigned b = 0; b < (term_is_pair(t) ? 2u : 1u); ++b) {
        const Use *u = t->in+b;
        if (u->negative) continue;
        if (in>>b & 1) { if (is_leaf(s,u->of) || fits(cg_second_swizzles,u,t->live)) return 1; continue; }
        int natural = 1;
        for (unsigned i = 0; i < q.count; ++i) natural = natural && (!is_register_pair(q.item+i) || fits_pair(NATURAL,u,q.item[i].lane,2));
        if (natural || t->width == 2) return 1;
    }
    return 0;
}

static int is_whole(const Term *t) { return !t->direct && !t->split && t->width > 2; }
/* t can be encoded, also when x lies in the unified registers. */
static int legal(const Select *s, const Term *t, const Term *x) {
    if (t->kind == TERM_PACK || t->kind == TERM_SAMPLE || term_is_widening(t)) return 1;
    unsigned in = internal_operands(t,x);
    if (is_half(t) && !is_function(t)) { /* floats lie in internal registers */
        for (unsigned k = 0; k < t->count && t->kind != TERM_COPY; ++k) if (!(in>>k & 1) && !holds_half(s,t->in[k].of)) return 0;
        return 1;
    }
    if (!(t->color && t->kind == TERM_COPY) && !is_function(t)) for (unsigned k = 0; k < t->count; ++k) if (!(in>>k & 1) && holds_half(s,t->in[k].of)) return 0;
    return is_whole(t) ? whole_fits(s,t,in) : parts_fit(s,t,in);
}
static int readers_allow(const Select *s, const Term *x, uint32_t from) {
    for (uint32_t i = 0; i < x->users.count; ++i) if (x->users.items[i]->at >= from && !legal(s,x->users.items[i],x)) return 0;
    return 1;
}

/* Homes -------------------------------------------------------------------- */

static int reads_inside(const Term *user, const Term *x) {
    for (unsigned k = 0; k < user->count; ++k) if (user->in[k].of == x) return !user->in[k].unified;
    return 0;
}
static int is_inside(const Term *x) {
    for (uint32_t i = 0; i < x->users.count; ++i) if (reads_inside(x->users.items[i],x)) return 1;
    return 0;
}

/* A mad of four lanes that is written by halves takes its shape when its addend leaves the internal registers. */
static void shape_mads(Select *s) {
    for (uint32_t i = 0; i < s->order.count; ++i) {
        Term *t = s->order.items[i];
        if (t->kind != TERM_MAD || t->width != 4 || t->shaped || (!t->direct && !t->split) || !t->in[2].unified) continue;
        t->shaped = 1;
        if (!t->in[1].unified && t->in[0].unified) t->turned = 1;
    }
}
static void read_outside(Term *user, const Term *x) { for (unsigned k = 0; k < user->count; ++k) if (user->in[k].of == x) user->in[k].unified = 1; }
static void move_out(Select *s, Term *x, uint32_t from) {
    for (uint32_t i = 0; i < x->users.count; ++i) if (x->users.items[i]->at >= from) read_outside(x->users.items[i],x);
    shape_mads(s);
}

static int starts_copy(const Term *user, const Term *x) {
    for (unsigned k = 0; k < user->count; ++k) if (user->in[k].of == x) return user->in[k].cut;
    return 0;
}
/* The uses of one internal copy of a leaf. Returns 0 behind the last one. */
static int next_copy(const Term *x, uint32_t *begin, uint32_t *end) {
    *begin = *end;
    if (*begin >= x->users.count) return 0;
    for (*end = *begin+1; *end < x->users.count && !starts_copy(x->users.items[*end],x);) ++*end;
    return 1;
}
/* A selection of one lane reads its values where they were, although a copy is loaded for it. */
static int reads_apart(const Term *t) { return term_is_choice(t) && t->width == 1 && !t->alone_at && !is_half(t); }
static int copy_allows(const Select *s, const Term *x, uint32_t begin, uint32_t end) {
    unsigned inside = 0;
    for (uint32_t i = begin; i < end; ++i) {
        const Term *user = x->users.items[i];
        if (!reads_inside(user,x)) continue;
        if (user->kind == TERM_JOIN && user->rehosted == 2 && user->in[0].of == x) return 0; /* the copy takes the color */
        ++inside;
        if ((!reads_apart(user) || holds_half(s,x)) && !user->bytes && !(term_is_mask(user) && user->mask_lane) && !legal(s,user,x)) return 0;
    }
    return inside > 0;
}
static int release_copies(Select *s, Term *x) {
    uint32_t begin, end = 0;
    int changed = 0;
    while (next_copy(x,&begin,&end)) {
        if (!copy_allows(s,x,begin,end)) continue;
        for (uint32_t i = begin; i < end; ++i) read_outside(x->users.items[i],x);
        shape_mads(s);
        changed = 1;
    }
    return changed;
}

/* No other instruction has the swizzles of these operands. */
static int has_parts(const Term *t) {
    if (t->kind != TERM_MAD || t->width < 4 || is_half(t)) return 1;
    for (unsigned k = 0; k < 3; ++k) if (listed("xzyw yyyx zxyw xyz1",t->in+k,4)) return 0;
    return 1;
}
static int place_roots(Select *s) {
    int changed = 0;
    for (uint32_t i = 0; i < s->order.count; ++i) {
        Term *t = s->order.items[i];
        if (!t->rooted || t->direct || t->whole || !has_parts(t) || (t->width > 2 && !readers_allow(s,t,0))) continue;
        t->direct = 1;
        move_out(s,t,0);
        changed = 1;
    }
    return changed;
}

/* One lane of a texel, or of a variable beside a texel, is read where it lies in all parts of a mad of three lanes. */
static int is_lane_beside(const Term *t, unsigned k) {
    const Use *u = t->in+k;
    return t->width == 3 && u->lane[0] <= LANE_W && u->lane[1] == u->lane[0] && u->lane[2] == u->lane[0] && (is_texel(u->of) || (k == 1 && is_texel(t->in[0].of)));
}
/* A whole mad of three leaves is computed by halves when that frees two copies or more. */
static int approve(Select *s, Term *t) {
    unsigned copies = 0;
    if (t->kind != TERM_MAD || t->width < 3 || t->direct || t->split || t->halved || !is_inside(t)) return 0;
    for (unsigned k = 0; k < 3; ++k) {
        Term *x = t->in[k].of;
        unsigned j = 0, others = k == 2 && t->shares;
        if (!is_leaf(s,x) || (!listed(SPLIT_MAD[t->width-3][k],t->in+k,t->width) && !is_lane_beside(t,k))) return 0;
        while (j < k && t->in[j].of != x) ++j;
        if (j < k || t->in[k].unified) continue;
        for (uint32_t i = 0; i < x->users.count; ++i) others += x->users.items[i] != t && reads_inside(x->users.items[i],x);
        copies += !others;
    }
    int single = s->p->cg->fragment && is_even(t->in+1,t->width) && is_even(t->in+2,t->width); /* it reads both where they are */
    if (single && (is_uniform(t->in[0].of) || !in_order(t->in,t->width))) return 0;
    if (copies < 2 || (t->width == 4 && !single && !readers_allow(s,t,0))) return 0;
    t->halved = 1;
    /* The parts keep the order of the operands of the whole form, the unified factor first. */
    if (!t->in[0].unified && t->in[1].unified && !is_uniform(t->in[1].of) && !(is_texel(t->in[0].of) && is_lane_beside(t,1))) t->turned = 1;
    t->shaped = 1;
    return 1;
}

/* A mad that selects a constant one in the last lane of an operand. */
static int is_filled_mad(const Term *t) {
    int filled = 0;
    for (unsigned k = 0; k < 3 && t->kind == TERM_MAD && t->width == 4 && !is_half(t); ++k) filled |= t->in[k].of->kind != TERM_LITERAL && t->in[k].lane[3] == LANE_1;
    return filled;
}

/* A lane of a varying that moves for a selection of one lane. */
static int is_moved(const Term *t) { return t->kind == TERM_COPY && t->moves == 1 && t->width == 1 && !t->secondary && t->in[0].of->kind == TERM_INPUT; }
/* A texture is sampled between t and the last operation that reads the variable x. */
static int finds_texel(const Select *s, const Term *t, const Term *x) {
    uint32_t last = 0;
    if (!s->samples || (x->kind != TERM_INPUT && x->kind != TERM_UNIFORM)) return 0;
    for (uint32_t i = 0; i < x->users.count; ++i) if (x->users.items[i]->at > last) last = x->users.items[i]->at;
    for (uint32_t i = t->at; i < last && i < s->order.count; ++i) if (s->order.items[i]->kind == TERM_SAMPLE) return 1;
    return 0;
}
/* A coordinate has read the variable before. */
static int is_known(const Select *s, const Term *x) {
    for (uint32_t i = 0; i < x->users.count && (x->kind == TERM_INPUT || x->kind == TERM_UNIFORM); ++i) if (finds_texel(s,x->users.items[i],x)) return 1;
    return 0;
}
/* Leaves with fewer uses give up their copies first, among them those that are also copied to an output. */
static unsigned operations(const Select *s, const Term *t) {
    unsigned n = 0, copied = 0, second = 0, crossed = 0;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *user = t->users.items[i];
        if (user->kind == TERM_TEST || finds_texel(s,user,t)) continue; /* reads the register */
        if (user->kind != TERM_COPY || is_moved(user)) n += operand_count(user,t);
        else copied |= !is_guarded(user);
        for (unsigned k = 0; k < 2 && user->kind == TERM_MAD && !is_half(user) && user->width > 1; ++k) /* a factor with pairs across two registers */
            for (unsigned l = 0; l+1 < user->width && user->in[k].of == t; l += 2) crossed |= !fits_pair(NATURAL,user->in+k,(const uint8_t[]){(uint8_t)l,(uint8_t)(l+1)},2);
        if (user->kind == TERM_DOT && user->in[is_known(s,user->in[0].of) && !is_known(s,user->in[1].of) ? 0 : 1].of == t) second = 1; /* the operand of a dot product that is internal */
        for (unsigned k = 0; k < 2 && is_filled_mad(user); ++k) { /* the operand with a constant lane is the last one to leave but for literals */
            if (user->in[k].of == t && user->in[k].lane[3] == LANE_1) second = 1;
            if (user->in[k].of == t && t->kind == TERM_LITERAL) ++n;
        }
    }
    if (t->web && t->web->under && n > 1) n = 1;
    return 32*n+16*second+8*!copied+4*is_texel(t)+(t->kind == TERM_SAMPLE)+2*!crossed+is_known(s,t)+5*(s->p->cg->fragment && t->kind == TERM_LITERAL);
}
/* A mad of a color that is computed by halves keeps its internal register, unless functions read its lanes from any. */
static int stays_inside(const Select *s, const Term *t) {
    if (!s->p->cg->fragment || !t->halved || t->kind != TERM_MAD || t->split || t->direct) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *user = t->users.items[i];
        if (user->kind == TERM_FRACTION || (is_wide_map(user) ? !user->split : !legal(s,user,t))) return 1; /* a fraction reads its operand twice */
    }
    return 0;
}
static void sort_leaves(Select *s) {
    for (uint32_t i = 1; i < s->leaves.count; ++i) for (uint32_t j = i; j > 0 && operations(s,s->leaves.items[j]) < operations(s,s->leaves.items[j-1]); --j) {
        Term *x = s->leaves.items[j];
        s->leaves.items[j] = s->leaves.items[j-1];
        s->leaves.items[j-1] = x;
    }
}

static void release(Select *s, int once) {
    for (int changed = 1; changed;) {
        changed = 0;
        for (uint32_t i = 0; i < s->leaves.count; ++i) changed |= release_copies(s,s->leaves.items[i]);
        changed |= place_roots(s);
        for (uint32_t i = 0; i < s->order.count; ++i) changed |= approve(s,s->order.items[i]);
        if (once) break;
    }
}

typedef struct { Term *term; uint32_t since; int loaded; } Slot;
typedef struct { int free, early, cost; uint32_t next, begin; } Victim;

static uint32_t next_cut(const Term *x, uint32_t after) {
    for (uint32_t i = 0; i < x->users.count; ++i) if (x->users.items[i]->at > after && starts_copy(x->users.items[i],x)) return x->users.items[i]->at;
    return FAR;
}

/* What it takes to give up the register of x for its uses from q on. */
static int examine(const Select *s, const Term *x, uint32_t q, int now, uint32_t p, uint32_t since, Victim *v) {
    const Term *reader = s->order.items[p];
    *v = (Victim){1,1,0,FAR,since};
    if (is_leaf(s,x)) {
        uint32_t limit = next_cut(x,p);
        for (uint32_t i = 0; i < x->users.count; ++i) {
            const Term *user = x->users.items[i];
            if (!reads_inside(user,x) || user->halved) continue;
            if (user->at >= q && user->at < limit) {
                v->free = v->free && legal(s,user,x);
                if (user->at < v->next) v->next = user->at;
            } else if (user->at >= since && user->at < q) v->early = v->early && legal(s,user,x);
        }
        if (now && !legal(s,reader,x)) return 0;
        v->cost = !(v->free || v->early);
        return 1;
    }
    if (x->width < 3 || !readers_allow(s,x,0)) return 0;
    for (uint32_t i = 0; i < x->users.count; ++i) if (x->users.items[i]->at >= q && x->users.items[i]->at < v->next) v->next = x->users.items[i]->at;
    v->free = x->halved;
    v->cost = !x->halved;
    return 1;
}

/* Finds an internal register for x, which is loaded for the operation at p or is its result. */
static int occupy(Select *s, Slot *slot, Term *x, uint32_t p, int loaded) {
    int chosen = -2;
    uint32_t q = p+!loaded;
    Victim best = {0,0,0,0,0}, v;
    for (unsigned r = 0; r < 3; ++r) if (!slot[r].term) { slot[r] = (Slot){x,p,loaded}; return 1; }
    for (int r = 0; r < 3; ++r) {
        Term *y = slot[r].term;
        int now = loaded && reads_inside(s->order.items[p],y);
        if (loaded && slot[r].loaded && slot[r].since == p) continue;
        if (!examine(s,y,q,now,p,slot[r].since,&v)) continue;
        if (chosen == -2 || v.cost < best.cost || (v.cost == best.cost && v.next > best.next)) { chosen = r; best = v; }
    }
    if (!loaded && examine(s,x,q,0,p,p,&v) && (chosen == -2 || v.cost < best.cost || (v.cost == best.cost && v.next >= best.next))) { chosen = -1; best = v; }
    if (chosen == -2) return 0;
    Term *y = chosen < 0 ? x : slot[chosen].term;
    if (chosen >= 0 && is_leaf(s,y)) *PUSH(s->cg,s->holds) = (Hold){y,p,loaded ? x : NULL};
    if (!is_leaf(s,y)) { move_out(s,y,0); y->split = 1; }
    else if (best.free) move_out(s,y,q);
    else {
        for (uint32_t i = 0; i < y->users.count; ++i) {
            Term *user = y->users.items[i];
            if (user->at < q || !reads_inside(user,y)) continue;
            for (unsigned k = 0; k < user->count; ++k) if (user->in[k].of == y) user->in[k].cut = 1;
            break;
        }
        if (best.early) for (uint32_t i = 0; i < y->users.count; ++i)
            if (y->users.items[i]->at >= best.begin && y->users.items[i]->at < q) {
                if (chosen >= 0 && loaded && term_is_mask(y->users.items[i]) && reads_inside(y->users.items[i],y)) y->ghost = y->users.items[i];
                read_outside(y->users.items[i],y);
            }
    }
    if (chosen >= 0) slot[chosen] = (Slot){x,p,loaded};
    return 1;
}

static int still_read(const Select *s, const Term *x, uint32_t p) {
    uint32_t limit = is_leaf(s,x) ? next_cut(x,p) : FAR;
    for (uint32_t i = 0; i < x->users.count; ++i) {
        const Term *user = x->users.items[i];
        if (user->at > p && user->at < limit && reads_inside(user,x) && !(user->halved && is_leaf(s,x))) return 1;
    }
    return 0;
}

/* A single lane that all of its readers can take from any register gets its place after the pairing. */
/* A mask is written to pairs of registers and to the lane of its operands. */
static unsigned mask_bank(const Select *s, const Term *t, unsigned bank) {
    if (term_is_choice(t) && t->width == 1 && t->base != BASE_HALF && t->users.count == 1 && t->users.items[0]->color && t->users.items[0]->kind == TERM_COPY && !only_uniforms(t) && (t->in[0].of->bytes || is_bounded(s,t))) return BANK_NONE;
    if (t->kind == TERM_GUARD && t->width == 1 && bank == BANK_ANY && !has_place(t)) return BANK_NONE;
    if (!term_is_mask(t) || t->width > 1) return bank;
    if (t->bytes || (s->early && t->users.count == 1 && t->users.items[0]->upper)) return BANK_NONE;
    for (uint32_t i = 0; i < t->users.count; ++i) if (is_half(t->users.items[i]) && !is_half(t)) return BANK_INTERNAL; /* it is converted */
    return t->mask_lane > 2 && !is_half(t) ? BANK_INTERNAL : t->mask_lane == 2 && bank == BANK_ANY && !is_half(t) && t->in[0].unified && t->in[1].unified ? BANK_NONE : bank;
}
static int is_free(const Select *s, const Term *t) { return t->bytes || (t->width == 1 && !(t->at && term_is_pair(t) && spread_width(t) > 2) && !t->rooted && !t->target && !is_leaf(s,t) && readers_allow(s,t,0)); }

/* The parts of a join are computed in its register. */
static Term *home(Term *t) { while (t->target) t = t->target; return t; }
/* Its first lane there. */
static unsigned home_lane(const Term *t) {
    unsigned lane = 0;
    for (; t->target; t = t->target) lane += t->shift;
    return lane;
}

/* Internal registers lose their values here. */
static int is_barrier(const Term *t) { return t->kind == TERM_SAMPLE || (t->kind == TERM_TEST && t->kills); }

static void scan(Select *s) {
    Slot slot[3] = {{NULL,0,0},{NULL,0,0},{NULL,0,0}};
    for (uint32_t p = 0; p < s->order.count; ++p) {
        Term *t = s->order.items[p];
        if (!t->halved) for (unsigned k = 0; k < t->count; ++k) {
            Term *x = t->in[k].of;
            if (!is_leaf(s,x) || t->in[k].unified || slot[0].term == x || slot[1].term == x || slot[2].term == x) continue;
            uint32_t begin, end = 0;
            int released = 0;
            while (next_copy(x,&begin,&end)) {
                if (p < x->users.items[begin]->at || p > x->users.items[end-1]->at || !copy_allows(s,x,begin,end)) continue;
                for (uint32_t i = begin; i < end; ++i) read_outside(x->users.items[i],x);
                shape_mads(s);
                released = 1;
            }
            if (!released && !occupy(s,slot,x,p,1)) { s->failed = 1; return; }
        }
        for (unsigned r = 0; r < 3; ++r) if (slot[r].term && !still_read(s,slot[r].term,p)) slot[r].term = NULL;
        if (is_barrier(t)) for (unsigned r = 0; r < 3; ++r) if (slot[r].term) { /* no internal register keeps its value, variables are loaded again */
            Term *x = slot[r].term;
            if (!is_leaf(s,x)) { s->failed = 1; return; }
            for (uint32_t i = 0; i < x->users.count; ++i) if (x->users.items[i]->at > p) {
                for (unsigned k = 0; k < x->users.items[i]->count; ++k) if (x->users.items[i]->in[k].of == x) x->users.items[i]->in[k].cut = 1;
                break;
            }
            slot[r].term = NULL;
        }
        t = home(t);
        if (t->stored || t->direct || is_free(s,t) || !is_inside(t) || slot[0].term == t || slot[1].term == t || slot[2].term == t) continue;
        if (!occupy(s,slot,t,p,0)) { s->failed = 1; return; }
    }
}

/* Instructions ------------------------------------------------------------- */

static Step *new_step(Select *s, MachineOp op, const Term *t) {
    Step *x = PUSH(s->cg,*s->out);
    x->op = (uint8_t)op;
    x->to = x->from = FORMAT_F32;
    x->term = t;
    for (unsigned k = 0; k < 3; ++k) memset(x->in[k].lane,LANE_NONE,4);
    if (t && t->pack && t->width == 1) {
        x->vector = (uint16_t)(t->pack->leaf+1);
        x->row = t->position;
    }
    return x;
}

/* The third lane of a value of three lanes that is computed by halves stays internal, unless a whole operation reads the value. */
static int third_inside(const Term *t) {
    if (t->stored || t->kind == TERM_GUARD || is_guarded(t)) return 0;
    if (t->capped) return t->width == 3 && t->split && !(t->through>>2 & 1);
    if (t->kind == TERM_JOIN) for (uint32_t i = 0; i < t->users.count; ++i) if (term_is_scalar(t->users.items[i]) || is_half(t->users.items[i])) return 0;
    if (t->width != 3 || !t->split || t->rooted || t->half || (t->kind == TERM_JOIN && (!is_mapped(t) || t->in[2].of->target != t))) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *u = t->users.items[i];
        if (!u->direct && !u->split && !u->halved && u->width > 2) return 0;
    }
    return 1;
}

/* A bank as seen by one lane of an operand. */
typedef enum { FROM_INSIDE, FROM_REGISTERS, FROM_UNIFORM, FROM_CONSTANT } Origin;
static Origin origin(const Select *s, const Term *t, unsigned k, unsigned l) {
    const Use *u = t->in+k;
    if (u->copy && u->arranged) return FROM_INSIDE; /* the constant lanes were loaded with the others */
    if (u->lane[l] > LANE_W) return FROM_CONSTANT;
    if (!u->unified && !(t->halved && !t->direct && is_leaf(s,u->of))) return FROM_INSIDE;
    if (!is_leaf(s,u->of)) return u->lane[l] == LANE_Z && third_inside(u->of) ? FROM_INSIDE : FROM_REGISTERS;
    return u->of->kind == TERM_LITERAL ? FROM_CONSTANT : is_uniform(u->of) ? FROM_UNIFORM : FROM_REGISTERS;
}
/* The lane an internal register is read at. */
static unsigned inside_lane(const Term *t, unsigned k, unsigned l) {
    const Use *u = t->in+k;
    return u->lane[l] == LANE_Z && u->unified && u->of->web && third_inside(u->of) ? LANE_X : u->lane[l];
}

/* The four lanes of an operand. Those that the operation does not have follow from its kind. */
static void complete_lanes(const Term *t, unsigned k, uint8_t *lane) { /* see also form.c */
    const Use *u = t->in+k;
    unsigned width = term_reads(t), plain = 1, same = 1;
    int sum = t->kind == TERM_MUL || t->kind == TERM_ADD || t->kind == TERM_MAD, first = u->lane[0], second = u->lane[1];
    for (unsigned i = 0; i < 4; ++i) lane[i] = i < width ? u->lane[i] : LANE_X;
    for (unsigned i = 0; i < width; ++i) {
        plain = plain && u->lane[i] == i;
        same = same && u->lane[i] == first;
    }
    if (width == 3 && t->kind == TERM_ONE && u->negative && u->lane[2] > LANE_W) lane[3] = LANE_W;
    if (width == 4 || (t->kind == TERM_ONE && (u->negative || u->absolute))) return;
    if (width == 1 && !t->half && term_is_pair(t) && spread_width(t) > 1 && (u->negative || t->kind == TERM_MIN || t->kind == TERM_MAX)) {
        for (unsigned i = 1; i < 4; ++i) lane[i] = (uint8_t)(i < spread_width(t) ? first : plain ? (int)i : LANE_X);
        return;
    }
    if (width == 3 && same && term_is_pair(t) && !t->half && (is_spread(u) || t->widened)) { lane[3] = first == LANE_X ? LANE_W : LANE_0; return; }
    if (width == 2 && u->moved && t->kind == TERM_FRACTION && first == LANE_X) return;
    if (width == 2 && (u->moved || ((term_is_pair(t) || t->kind == TERM_FRACTION) && first == LANE_Y && second == LANE_X && !term_is_leaf(u->of) && !u->of->secondary))) { lane[2] = LANE_Z; lane[3] = LANE_W; return; }
    if (width == 2 && same && t->kind == TERM_ADD && !k && u->negative && u->of->kind == TERM_LITERAL && u->of->width == 1) { lane[2] = lane[3] = LANE_Y; return; }
    if (width == 2 && same && first <= LANE_W && t->widened && (u->negative || t->kind == TERM_MIN || t->kind == TERM_MAX)) {
        lane[2] = first == LANE_X ? LANE_Z : LANE_0;
        lane[3] = first == LANE_X ? LANE_W : LANE_0;
        return;
    }
    if (t->kind == TERM_ONE || (!t->half && (t->kind == TERM_MUL || t->kind == TERM_ADD) && has_constant(u,width))) {
        plain = 1;
        for (unsigned i = 0; i < width; ++i) plain = plain && (u->lane[i] == i || u->lane[i] > LANE_W);
        for (unsigned i = width; i < 4; ++i) lane[i] = (uint8_t)(first > LANE_W ? (t->kind == TERM_ONE || (width == 2 && first != LANE_1 && second <= LANE_W) ? LANE_0 : first) : plain ? (int)i : LANE_X);
        return;
    }
    if (plain && width == 1 && (t->kind == TERM_MIN || t->kind == TERM_MAX) && !u->negative) for (unsigned i = 1; i < 4; ++i) lane[i] = (uint8_t)(i < spread_width(t) ? 0 : i);
    else if (plain && !(width == 1 && sum && !u->negative)) for (unsigned i = width; i < 4; ++i) lane[i] = (uint8_t)i;
    else if (same && ((width == 1 && sum && !u->negative) || (width == 2 && !u->negative))) memset(lane,first,4);
    else if (width == 2 && t->kind == TERM_FRACTION && (first == LANE_Z ? second == LANE_X : first < LANE_Z && second == LANE_Z)) {
        lane[2] = LANE_Z;
        lane[3] = LANE_W;
    } else if (width == 2 && !u->negative && t->kind != TERM_FRACTION) {
        if (first == LANE_X && second == LANE_Z) lane[2] = lane[3] = LANE_W;
        else if (first == LANE_Z && second == LANE_X) { lane[2] = LANE_Y; lane[3] = LANE_W; }
        else if (first == LANE_Z && second == LANE_W && sum) { lane[2] = LANE_Z; lane[3] = LANE_W; }
    }
}

static void set_constant(Read *r, unsigned mask, uint32_t bits) {
    r->used = 1;
    for (unsigned d = 0; d < 4; ++d) if (mask>>d & 1) r->value[d] = bits;
}

static int is_zero(const Use *u);
/* Fills the lanes of source r from operand k of t. The destination lane is that of t moved by shift. */
/* Whether a slot of the constant bank has these halves in this order, or the one half that they all are. */
static int is_half_slot(const uint32_t *bits, unsigned count) {
    GxpOperand o = {0};
    unsigned equal = 1;
    o.bank = GXP_BANK_CONSTANT;
    o.format = GXP_FMT_F16;
    for (unsigned l = 1; l < count; ++l) equal &= bits[l] == bits[0];
    for (o.value = 0; o.value < 50; ++o.value) {
        unsigned good = 0;
        for (unsigned l = 0; l < 4; ++l) {
            float value;
            uint32_t x;
            if (!gxp_constant(&o,l,&value)) break;
            memcpy(&x,&value,sizeof x);
            good += cg_half(x) == cg_half(bits[l < count ? l : 0]) && (l < count || equal);
        }
        if (equal ? good > 0 : good == count) return 1;
    }
    return 0;
}

/* A half that a slot of the constant bank has in one lane. */
static int is_half_in_lane(uint32_t bits, unsigned lane) {
    GxpOperand o = {0};
    o.bank = GXP_BANK_CONSTANT;
    o.format = GXP_FMT_F16;
    for (o.value = 0; o.value < 50; ++o.value) {
        float value;
        uint32_t x;
        if (!gxp_constant(&o,lane,&value)) continue;
        memcpy(&x,&value,sizeof x);
        if (cg_half(x) == cg_half(bits)) return 1;
    }
    return 0;
}
/* Whether a literal beside value k of a selection of halves lies in the pool. */
static int is_pooled_beside(const Select *s, const Term *t, unsigned k) {
    const Use *u = t->in+3-k, *x = t->in+k;
    Ref r = origin_of(x);
    if (u->of->kind != TERM_LITERAL) return 1;
    if (is_zero(u)) return 0;
    return is_compared(t,k) || (is_leaf(s,r.of) && !r.lane) || !is_half_in_lane(u->of->bits[u->lane[0]],x->lane[0] & 1);
}
/* A mad of one lane that is only a factor of four-lane ones has their constants. */
static int is_wide_factor(const Term *t) {
    if (t->kind != TERM_MAD || t->width != 1 || t->half || t->placed || !t->users.count) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if (y->kind != TERM_MAD || y->width != 4 || y->base != t->base) return 0;
        for (unsigned k = 0; k < 3; ++k) for (unsigned l = 0; l < 4; ++l) if (y->in[k].of == t && y->in[k].lane[l] != LANE_X) return 0;
    }
    return 1;
}
static void read_operand(Select *s, const Term *t, unsigned k, const Piece *q, unsigned shift, Read *r) {
    const Use *u = t->in+k;
    unsigned constants = 0, scalar = (t->widened && t->widened < 4 && !t->alike) || (t->kind == TERM_COPY && q->count == 1) || (term_reads(t) == 1 && !(s->p->cg->fragment && is_wide_factor(t)) && !(term_is_pair(t) && !t->placed && (spread_width(t) == 4 || (t->narrow && s->p->cg->fragment)))); /* reads literals from the pool */
    uint32_t bits = 0, first = 0;
    int equal = 1;
    if (((t->ahead || t->nested) && term_is_pair(t)) || (t->sparse && t->kind == TERM_MAD && q->count == 1)) scalar = 1;
    if (t->kind == TERM_MAD && k == 1 && t->width == 4 && !is_half(t) && u->of->kind == TERM_LITERAL && is_even(t->in,4) && is_even(u,4) && term_stays(s->p,t->product)) scalar = 1; /* the product was one of single lanes */
    for (unsigned i = 0; i < s->cg->hints.joined && term_is_pair(t) && t->width == 1; ++i) scalar |= s->cg->hints.joins[i] == term_key(t);
    if (is_half(t) && u->of->kind == TERM_LITERAL && u->of->base == BASE_HALF) {
        const Use *other = t->in+(k ? 0 : 1);
        r->scalar = (uint8_t)(term_reads(t) == 1 || (t->color && term_is_pair(t) && other->of->kind != TERM_LITERAL && is_even(other,t->width)));
        scalar = r->scalar;
    }
    if (term_is_choice(t) && is_half(t)) scalar = r->scalar = t->width == 1 || t->alone_at ? k && is_pooled_beside(s,t,3-k) : t->in[0].of->moves && !t->masked;
    if (term_is_choice(t) && !is_half(t)) scalar = k && (t->width < 4 || t->alone_at) && (is_compared(t,3-k) || is_near_lane(t,3-k) || (t->width == 1 && !s->early && !t->in[0].of->bytes && !term_is_block(s->p,t->place) && is_leaf(s,t->in[3-k].of) && (t->in[3-k].of->kind == TERM_INPUT || is_uniform(t->in[3-k].of))) || (t->width == 1 && !t->in[0].of->bytes && (t->in[0].of->kind == TERM_ADD || (t->in[0].of->moves == 1 && t->in[0].of->width == 4 && !term_is_mask(origin_of(t->in).of))) && is_texel(t->in[3-k].of) && is_leaf(s,t->in[3-k].of) && !t->in[3-k].lane[0]));
    if (term_is_choice(t) && t->masked && t->halved && k && u->of->kind == TERM_LITERAL) {
        scalar = 1;
        r->immediate = is_zero(u) && t->width == 4;
    }
    unsigned beside = t->alone_at && !k && r->web == NULL ? (t->alone_at-1u)^1u : 4;
    if (term_is_choice(t) && t->width == 3 && t->halved && q->lane[0] == 2 && is_zero(u)) r->slot = 2; /* the third lane of (0,0,0,1) */
    r->used = 1;
    r->negative = u->negative;
    r->absolute = u->absolute;
    r->uniform = is_leaf(s,u->of) && is_uniform(u->of);
    for (unsigned i = 0; i < q->count; ++i) {
        unsigned l = q->lane[i], from = term_reads(t) == 1 ? 0 : l, d = l+shift;
        r->lane[d] = l == beside ? LANE_NONE : u->arranged ? (uint8_t)from : (uint8_t)inside_lane(t,k,from);
        if (u->copy && u->copy->moved && !u->arranged && r->lane[d] <= LANE_W) r->lane[d] = u->copy->place[r->lane[d]];
        if (!term_constant(u,from,&bits)) continue;
        if (!constants++) first = bits;
        equal = equal && bits == first;
        r->value[d] = bits;
    }
    uint8_t all[4];
    complete_lanes(t,k,all);
    if (t->widened == 3 && q->count == 3) all[3] = all[0];
    if (t->kind == TERM_ONE && q->count == 2 && !q->lane[0] && !u->negative && all[1] == all[0]+1 && (all[0] == LANE_X || all[0] == LANE_Z)) {
        all[2] = LANE_Z; /* half a register reads as a whole one */
        all[3] = LANE_W;
    } else if (t->kind == TERM_ONE && q->count == 2 && !q->lane[0] && all[0] == all[1] && all[0] <= LANE_W && (all[2] > LANE_W || all[3] > LANE_W)) all[2] = all[3] = all[0];
    int follows = (t->kind == TERM_MIN || t->kind == TERM_MAX) && is_leaf(s,u->of) && !listed(SWAPPED,u,t->width); /* the hidden lanes are those of the operand */
    if (!k && term_is_pair(t) && !follows && t->width > 2 && q->count == 2 && !q->lane[0] && !u->negative && fits_pair(NATURAL,u,q->lane,2)) {
        all[2] = u->lane[0];
        all[3] = u->lane[1];
        if (all[0] == LANE_X && all[1] == LANE_Y) { all[2] = LANE_Z; all[3] = LANE_W; }
    } else if (!k && term_is_pair(t) && t->width > 2 && q->count == 2 && !q->lane[0] && !u->negative && !is_leaf(s,u->of)) {
        if (all[0] == LANE_X && all[1] == LANE_Z) all[2] = all[3] = LANE_W;
        else if (all[0] == LANE_Z && all[1] == LANE_X) { all[2] = LANE_Y; all[3] = LANE_W; }
        else if (all[0] == LANE_Y && all[1] == LANE_Z) all[2] = all[3] = LANE_W;
    }
    if (t->again && !k && !u->arranged && t->kind != TERM_DOT) { /* lanes that repeat others are not computed */
        unsigned live = t->live;
        if (q->count == 1) for (unsigned l = 0; l < 4; ++l) all[l] = q->lane[0] == 2 ? LANE_0 : u->lane[q->lane[0]];
        else if (live == 5 && (t->kind == TERM_MUL || t->kind == TERM_ADD) && all[0] < LANE_Z && all[2] < LANE_Z) all[3] = LANE_Z;
        else if (live == 9) all[1] = all[3];
        if (q->count > 1) for (unsigned l = 0; l < 4; ++l) if (!(live>>l & 1)) r->gap[l] = all[l];
        if (q->count == 1 && q->lane[0] & 1) r->gap[0] = r->gap[q->lane[0]-1] = LANE_0;
    }
    for (unsigned i = 0, l = q->lane[q->count-1]+1u; i < 3; ++i, ++l) r->behind[i] = l < 4 && !u->arranged ? all[l] : LANE_X;
    if (t->kind == TERM_DOT && t->lanes == 3 && has_constant(u,3)) r->behind[0] = LANE_W;
    if (t->sparse && t->kind == TERM_ONE) { /* the lanes that are left out */
        int plain = (t->live & 13) == 9 && u->lane[0] == LANE_X && u->lane[3] == LANE_1 && (!(t->live & 2) || u->lane[1] == LANE_Y); /* xyz1 */
        for (unsigned l = 0; l < 4; ++l) if (!(t->live>>l & 1)) r->gap[l] = plain ? (uint8_t)l : u->lane[l];
        for (unsigned i = 0, l = q->lane[q->count-1]+1u; l < 4; ++i, ++l) r->behind[i] = u->lane[l];
    }
    if (!k && t->width == 1 && term_is_pair(t) && t->target && t->target->web && t->target->web->over && shift >= 2 && r->lane[shift] <= LANE_W && !r->negative) { /* the varying below it is not read */
        memset(r->behind,LANE_X,3);
        if (shift == 2) r->behind[0] = LANE_W;
        else r->before = 1;
    }
    if (t->color && t->kind == TERM_COPY && u->of->kind == TERM_LITERAL && u->of->base == BASE_HALF) {
        for (unsigned l = 0; l < 4; ++l) r->value[l] = u->of->bits[u->lane[l]];
        r->scalar = 0;
        r->web = is_half_slot(r->value,t->width) ? NULL : leaf_web(s,u->of);
        return;
    }
    if ((t->kind == TERM_TEST || term_is_mask(t)) && u->of->kind == TERM_LITERAL && (!bits || (!t->folded && !is_half(t) && bits>>31 == 0 && is_hardware_constant(bits)))) {
        r->web = NULL;
        return;
    }
    if (term_is_mask(t) && !k && u->negative && u->of->kind == TERM_LITERAL && !is_half(t) && is_hardware_constant(bits^0x80000000u)) {
        for (unsigned l = 0; l < 4; ++l) r->value[l] ^= 0x80000000u; /* the comparison has the sign */
        r->web = NULL;
        return;
    }
    if (t->constant) {
        r->web = t->constant == CONSTANT_POOL ? leaf_web(s,u->of) : NULL;
        r->immediate = t->constant == CONSTANT_ZERO;
        r->slot = t->slot;
        if (r->web && !t->lone) r->web->even = 1;
        return;
    }
    r->filled = t->kind == TERM_ONE || (!is_half(t) && (t->kind == TERM_MUL || t->kind == TERM_ADD) && has_constant(u,t->width));
    r->second = k == 1 && term_is_pair(t) && term_reads(t) > 1;
    r->swapped = r->second && (is_plain(u,t->width) || listed(SWAPPED,u,t->width));
    if (constants == q->count) {
        int selectors = term_reads(t) > 1;
        if (t->kind == TERM_ADD && t->width == 4 && !k && u->negative && u->of->kind == TERM_LITERAL && equal && !u->copy && !is_half(t) && first>>31 && is_hardware_constant(first^0x80000000u)) {
            r->web = NULL; /* the operation negates the constant */
            r->absolute = 0;
            for (unsigned i = 0; i < q->count; ++i) r->value[q->lane[i]+shift] = first^0x80000000u;
            return;
        }
        for (unsigned i = 0; i < q->count; ++i) selectors = selectors && u->lane[q->lane[i]] > LANE_W;
        uint32_t plain = first^0x80000000u;
        if (t->kind == TERM_MAD && k < 2 && u->negative && u->of->kind == TERM_LITERAL && equal && !scalar && !u->copy && !is_half(t) && is_hardware_constant(plain)) {
            r->web = NULL; /* the operation negates the constant */
            r->absolute = 0;
            for (unsigned i = 0; i < q->count; ++i) r->value[q->lane[i]+shift] = plain;
            return;
        }
        /* A literal that the operation cannot take from the hardware constants lies in the literal pool. */
        int hardware = u->of->kind != TERM_LITERAL || selectors || (equal && (!first || (!scalar && (is_half(t) && u->of->base == BASE_HALF ? first == 0x3f800000u || (term_is_choice(t) && t->width == 1) : is_hardware_constant(first))))) || (t->kind == TERM_ONE && t->secondary && !t->half && u->of->width == 1 && is_hardware_constant(u->of->bits[0])) ||
                       (t->kind == TERM_COPY && t->stored && t->width == 1 && !is_half(t) && cg_constant_lane(first) >= 0);
        if (t->kind == TERM_MAD && t->width == 2 && k < 2 && !is_half(t) && u->of->kind == TERM_LITERAL && !selectors && s->p->cg->fragment && is_leaf(s,t->in[2].of) && t->in[2].of->kind != TERM_LITERAL &&
            t->in[2].lane[0] == LANE_Z && t->in[2].lane[1] == LANE_W && !t->in[2].negative) hardware = 0;
        if (hardware && !u->copy) {
            r->web = NULL;
            r->negative = selectors && t->kind == TERM_ONE && u->negative;
            if (r->negative) for (unsigned i = 0; i < 4; ++i) r->value[i] ^= 0x80000000u; /* the operation takes the sign */
            r->absolute = 0;
            return;
        }
    }
    int apart = k && reads_apart(t) && is_leaf(s,u->of);
    if (u->copy && !apart) r->web = u->copy;
    else if (is_leaf(s,u->of)) r->web = leaf_web(s,u->of);
    else {
        Term *of = home(u->of);
        r->web = of->web;
        if (u->unified && third_inside(u->of) && u->lane[term_reads(t) == 1 ? 0 : q->lane[0]] == LANE_Z) r->web = u->of->rest;
        if (of != u->of) {
            int moved = (int)home_lane(u->of);
            for (unsigned d = 0; d < 4; ++d) if (r->lane[d] <= LANE_W) r->lane[d] = (uint8_t)(r->lane[d]+moved);
            for (unsigned i = 0; moved && i < 3; ++i) if (r->behind[i] <= LANE_W) {
                int lane = r->behind[i]+moved;
                r->behind[i] = (uint8_t)(lane < 0 || lane > LANE_W ? LANE_0 : lane);
            }
        }
    }
    if (!r->web) cg_fail(s->cg,NULL,"a value is read before it is computed");
}

static unsigned piece_mask(const Piece *q, unsigned shift) {
    unsigned mask = 0;
    for (unsigned i = 0; i < q->count; ++i) mask |= 1u<<(q->lane[i]+shift);
    return mask;
}

static int pair_encodes(const Select *s, const Term *t, const Piece *q) {
    int inside[3], natural[3] = {0};
    if (t->kind == TERM_ONE || t->kind == TERM_DOT) return 1;
    for (unsigned k = 0; k < t->count; ++k) {
        inside[k] = origin(s,t,k,q->lane[0]) == FROM_INSIDE;
        natural[k] = fits_pair(NATURAL,t->in+k,q->lane,2);
    }
    if (t->kind == TERM_MAD) {
        int all = 1, half = 1;
        if (!inside[2]) return 0;
        for (unsigned k = 0; k < 3; ++k) {
            all = all && fits_pair(ANY,t->in+k,q->lane,2);
            half = half && (inside[k] ? fits_pair(HALF_MAD[k],t->in+k,q->lane,2) : natural[k]);
        }
        return ((inside[0] || inside[1]) && all) || half;
    }
    if (!term_is_pair(t)) return inside[0] || natural[0];
    return inside[1] || (inside[0] && (t->kind == TERM_ADD || t->kind == TERM_MUL)) || natural[0] || natural[1];
}

/* Copies a misaligned pair or a lane of operand k into one register and reads that one. */
static Web *arranged_pair(Select *s, const Term *t, unsigned k, const Piece *q);
/* The second operand of a dot product of two lanes has no swizzle, so that others are copied. */
static int needs_pair(const Select *s, const Term *t) {
    return t->kind == TERM_DOT && t->lanes == 2 && !t->half && s->p->cg->fragment && !is_leaf(s,t->in[1].of) && !in_order(t->in+1,2) &&
           (is_leaf(s,t->in[0].of) || !in_order(t->in,2) || t->in[0].negative || t->in[0].absolute);
}
static Web *doubled_pair(Select *s, const Term *t) {
    static const Piece both = {{0,1},2};
    Term *of = t->in[1].of;
    int there = of->pair && of->width == 1;
    for (uint32_t i = there ? of->pair_at : 0; there && i < s->out->count; ++i) there = s->out->items[i].op != MOP_SAMPLE && s->out->items[i].op != MOP_KILL;
    if (there) return of->pair;
    of->pair_at = s->out->count;
    of->pair = arranged_pair(s,t,1,&both);
    of->pair->bank = BANK_INTERNAL;
    return of->pair;
}
static Web *arranged_pair(Select *s, const Term *t, unsigned k, const Piece *q) {
    const Piece both = {{0,1},q->count};
    Web *w = new_web(s,q->count > 1 ? BANK_NONE : BANK_ANY,q->count,NULL);
    Term copy = {0};
    copy.kind = TERM_COPY;
    copy.width = 2;
    copy.count = 1;
    copy.in[0] = t->in[k];
    copy.in[0].lane[0] = t->in[k].lane[q->lane[0]];
    if (q->count > 1) copy.in[0].lane[1] = t->in[k].lane[q->lane[1]];
    copy.in[0].negative = copy.in[0].absolute = 0;
    Read r = {0};
    memset(r.lane,LANE_NONE,4);
    read_operand(s,&copy,0,&both,0,&r);
    if (copy.in[0].arranged) for (unsigned i = 0; i < q->count; ++i) r.lane[i] = q->lane[i];
    /* The secondary program turns a uniform around that meets a pair with a constant. */
    Steps *out = s->out;
    if (!s->early && !s->p->cg->fragment && term_is_pair(t) && q->count > 1 && copy.in[0].of->kind == TERM_UNIFORM && has_constant(t->in+!k,t->width)) s->out = &s->p->early;
    Step *x = new_step(s,q->count > 1 ? MOP_MOVE : MOP_OR,NULL);
    s->out = out;
    x->web = w;
    x->mask = (uint8_t)((1u<<q->count)-1);
    x->in[0] = r;
    if (r.web && !copy.in[0].arranged && has_constant(copy.in,q->count)) { /* a move cannot select constants */
        x->op = MOP_MUL;
        x->single = 1;
        set_constant(x->in+1,x->mask,0x3f800000u);
    }
    return w;
}
/* The secondary program arranges all pairs of a uniform operand at once, for all operations that read the uniform alike. */
static const Settled *settled_operand(Select *s, const Term *t, unsigned k) {
    const Use *u = t->in+k;
    int known = in_mad_tables(t,k) || listed(COPIED[t->width-2][k < 2 ? 0 : 2],u,t->width);
    for (uint32_t i = 0; i < s->settled.count; ++i) {
        const Settled *x = s->settled.items+i;
        if (x->of == u->of && x->width == t->width && !memcmp(x->lane,u->lane,t->width)) return x;
    }
    Steps *out = s->out;
    s->out = &s->p->early;
    Settled *x = PUSH(s->cg,s->settled);
    x->of = u->of;
    x->width = t->width;
    memcpy(x->lane,u->lane,4);
    x->web = new_web(s,BANK_NONE,2,NULL);
    x->web->settled = 1;
    for (unsigned l = 0; l < t->width; l += 2) {
        unsigned n = t->width-l < 2 ? 1 : 2;
        const Piece q = {{(uint8_t)l,(uint8_t)(l+1)},n};
        if (!(u->lane[l] & 1) && (n < 2 || u->lane[l+1] == u->lane[l]+1)) continue; /* there already */
        if (known && (n < 2 || fits_pair(NATURAL,u,q.lane,2))) continue;
        Term copy = {0};
        copy.kind = TERM_COPY;
        copy.width = t->width;
        copy.count = 1;
        copy.in[0] = *u;
        copy.in[0].negative = copy.in[0].absolute = 0;
        Step *y = new_step(s,MOP_MOVE,NULL);
        y->web = x->web;
        y->mask = (uint8_t)piece_mask(&q,0);
        read_operand(s,&copy,0,&q,0,y->in);
        if (l && n == 2 && x->mask & 1 && u->lane[2] == u->lane[0] && u->lane[3] == u->lane[1]) { /* a copy of the first half */
            y->in[0].web = x->web;
            y->in[0].lane[2] = LANE_X;
            y->in[0].lane[3] = LANE_Y;
        }
        x->mask |= y->mask;
        x->web->words = (uint8_t)(l+n);
    }
    s->out = out;
    return x;
}
static void use_pair(Read *r, Web *w, const Piece *q, unsigned shift) {
    r->web = w;
    for (unsigned i = 0; i < q->count; ++i) r->lane[q->lane[i]+shift] = (uint8_t)i;
}

/* Operand k lies in an output or uniform register. */
static int is_far(const Select *s, const Term *t, unsigned k) {
    const Term *x = t->in[k].of;
    Origin from = origin(s,t,k,0);
    return from == FROM_UNIFORM || from == FROM_CONSTANT || (from == FROM_REGISTERS && !is_leaf(s,x) && x->direct && !x->target && !s->early);
}

/* A part of an output that a multiply-add reads cannot be in the output register when the other factor is not near. */
static int needs_register(const Select *s, const Term *x) {
    for (uint32_t i = 0; i < x->users.count; ++i) {
        const Term *t = x->users.items[i];
        if (t->kind != TERM_MAD || origin(s,t,0,0) == FROM_INSIDE || origin(s,t,1,0) == FROM_INSIDE) continue;
        if (t->in[0].of == x || (t->in[1].of == x && is_far(s,t,0))) return 1;
    }
    return 0;
}
static int is_part(const Select *s, const Term *x) { return !is_leaf(s,x) && x->rooted && x->direct && x->pack && x->width == 1 && is_tree_root(s,x); }
static int is_read_behind(const Term *x) {
    for (uint32_t i = 0; i < x->users.count; ++i) if (x->users.items[i]->at > x->pack->at) return 1;
    return 0;
}
/* Whether the other half of the register pair is a part as well. */
static int is_other_part(const Select *s, const Term *x) {
    for (unsigned k = 0; k < x->pack->count; ++k) if ((x->pack->in[k].of->first^1) == x->first && is_part(s,x->pack->in[k].of)) return 1;
    return 0;
}
/* Such parts get a register of their own, together with the other half of the register pair. */
static void move_parts(Select *s) {
    for (uint32_t i = 0; i < s->order.count; ++i) {
        Term *x = s->order.items[i], *other = NULL;
        if (!is_part(s,x) || x->target || x->kind != TERM_DOT || !needs_register(s,x)) continue;
        const Term *pack = x->pack;
        for (unsigned k = 0; k < pack->count; ++k) {
            Term *y = pack->in[k].of;
            if (y != x && y->width == 1 && y->kind == TERM_DOT && y->direct && !y->alone && (y->first^1) == x->first) other = y;
        }
        if (other && !(x->first & 1) && x->position && is_read_behind(x) && !is_tree_root(s,other)) other = NULL;
        Term *pair = NEW(s->cg,Term);
        pair->kind = TERM_JOIN;
        pair->split = 1;
        pair->width = (uint8_t)(other || x->first & 1 ? 2 : 1);
        pair->first = x->first & 0xfffeu;
        pair->count = pair->waits = (uint8_t)(1+(other != NULL));
        x->target = pair;
        x->shift = x->first & 1;
        if (!other) continue;
        other->target = pair;
        other->waits = (uint8_t)!needs_register(s,other);
        other->shift = other->first & 1;
    }
}


static int is_natural_second(const Term *t, unsigned k, const Piece *q, int inside) {
    const Use *u = t->in+k;
    if (inside && u->arranged) return 1; /* it was loaded in this order */
    if (inside) return fits_pair(cg_second_swizzles,u,q->lane,q->count);
    if (q->count == 2) return fits_pair(NATURAL,u,q->lane,2);
    return 1;
}

/* The lanes that the wide readers of a half value take. Its operands follow them in the lanes that are not written. */
static void lanes_of_readers(const Term *t, uint8_t *rest) {
    int known = 0;
    memset(rest,LANE_NONE,4);
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        for (unsigned k = 0; k < y->count; ++k) {
            const Use *u = y->in+k;
            if (u->of != t) continue;
            int good = (term_is_pair(y) || y->kind == TERM_MAD || (y->kind == TERM_COPY && !y->moves)) && y->width == 4;
            if (t->width == 1) good = good && y->base == BASE_HALF && !(u->negative && (y->kind == TERM_MUL || !term_is_leaf(y->in[!k].of)));
            if (!good || (known && memcmp(rest,u->lane,4))) { memset(rest,LANE_NONE,4); return; }
            memcpy(rest,u->lane,4);
            known = 1;
        }
    }
}

/* The factors of a product that is subtracted from a variable change places when that moves to the other lane of a register. */
static int turns_product(const Select *s, const Term *t, unsigned lane, unsigned shift) {
    const Use *a = t->in, *b = t->in+1, *c = t->in+2;
    unsigned to = lane+shift+(t->rooted ? t->first & 3 : 0);
    if (t->kind != TERM_MAD || is_half(t) || a->negative == b->negative || c->of->kind == TERM_LITERAL || !term_is_leaf(c->of) || c->lane[lane] > LANE_W) return 0;
    if (t->width > 1 ? c->lane[lane] == LANE_X : to > 1 || (!is_texel(c->of) && !((c->lane[lane]^to) & 1))) return 0;
    if (t->width > 1 && (t->direct || t->split)) return 0;
    for (unsigned k = 0; k < 2; ++k) {
        const Term *x = t->in[k].of;
        if (!is_leaf(s,x) || x->kind == TERM_LITERAL || (!s->early && is_uniform(x))) return 0;
    }
    return 1;
}
/* A mad that is computed by halves into unified registers has the factors of either half in an order of its own:
 * 1 when that is not the order of the operands, -1 when nothing is known about them. */
static int exchanges_factors(const Select *s, const Term *t, int upper) {
    const Use *a = t->in, *b = t->in+1, *c = t->in+2;
    int fixed[2], even[2], single = is_even(c,t->width) || c->of->kind == TERM_LITERAL;
    for (unsigned k = 0; k < 2; ++k) {
        const Term *x = t->in[k].of;
        /* Constants, and uniforms in the main program, cannot be the first source. */
        fixed[k] = s->early ? x->kind == TERM_LITERAL && is_even(t->in+k,t->width) && is_hardware_constant(x->bits[0]) : is_uniform(x) || x->secondary;
        even[k] = is_even(t->in+k,t->width);
    }
    if (t->width < 4 && !(single && a->negative != b->negative)) return -1;
    if (fixed[0] || fixed[1]) return fixed[0] && !fixed[1];
    if (!upper) return single && a->negative != b->negative;
    if (a->of != b->of) { /* whatever the signs are */
        Use u = *a, v = *b;
        u.negative = v.negative = c->negative;
        if (equal_uses(&u,c,t->width)) return b->of->kind != TERM_LITERAL || !b->negative;
        if (equal_uses(&v,c,t->width)) return 0;
    }
    if (equal_uses(a,c,t->width)) return !even[1] || a->of != b->of;
    if (equal_uses(b,c,t->width)) return 0;
    if (even[0] != even[1]) return even[0];
    if (a->unified != b->unified) return a->unified;
    return !even[0] && !single;
}

/* One instruction for some lanes of t. Its form is chosen when the registers are known. */
/* The term with operands that lie in one register in place of joined ones. */
static const Term *read_through(Select *s, const Term *t, const Piece *q, int *capped) {
    Term *y = NULL;
    for (unsigned k = 0; k < t->count; ++k) {
        const Term *join = t->in[k].of;
        if (join->kind != TERM_JOIN || is_leaf(s,join) || !(join->through>>q->lane[0] & 1)) continue;
        if (!y) { y = NEW(s->cg,Term); *y = *t; }
        Use *u = y->in+k;
        u->of = join->in[q->lane[0]].of;
        *capped = join->capped && q->lane[0];
        u->unified = 1;
        int plain = 0; /* a literal without a selector: the lanes that are not read are named as they lie */
        for (unsigned l = 0; l < join->width; ++l) plain |= join->in[l].of->kind == TERM_LITERAL && cg_constant_lane(join->in[l].of->bits[join->in[l].lane[0]]) < 0;
        for (unsigned l = 0; l < 4; ++l) {
            const Use *v = join->in+l;
            if (plain && l/2 != q->lane[0]/2u && v->of != u->of && u->lane[l] <= LANE_W) { u->lane[l] = (uint8_t)l; continue; }
            u->lane[l] = u->lane[l] > LANE_W ? u->lane[l] : l >= join->width ? LANE_X : v->of == u->of ? v->lane[0] : v->of->kind == TERM_LITERAL ? (uint8_t)cg_constant_lane(v->of->bits[v->lane[0]]) : LANE_X;
        }
    }
    return y ? y : t;
}
/* Halves of a join that are register pairs, or a register with a constant behind it, are read where they are. */
static void find_through(Select *s, Term *t) {
    if (t->kind != TERM_JOIN || !t->split || s->p->cg->fragment || (t->width < 3 && !t->capped)) return;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if (t->capped) continue;
        if ((!term_is_pair(y) && y->kind != TERM_MAD) || !(y->direct || y->split) || y->width < 3 || (y->rooted && y->first & 1)) return; /* halves that begin at an odd register do not match */
        for (unsigned k = 0; k < y->count; ++k) if (y->in[k].of == t && (!is_plain(y->in+k,y->width) || y->in[k].negative || y->in[k].absolute)) return;
    }
    for (unsigned l = 0; l < t->width; l += 2) {
        const Use *a = t->in+l, *b = a+1;
        if (!is_leaf(s,a->of) || a->of->kind == TERM_LITERAL || a->negative || a->absolute || a->lane[0] & 1) continue;
        if (l+1 < t->width && !(b->of == a->of && b->lane[0] == a->lane[0]+1 && !b->negative && !b->absolute) &&
            !(b->of->kind == TERM_LITERAL && !t->pooled && !t->capped && !b->negative && !b->absolute && cg_constant_lane(b->of->bits[b->lane[0]]) >= 0)) continue;
        t->through |= (uint8_t)(3u<<l);
    }
}
static int is_plain_float(const Select *s, const Use *u, unsigned width) { return is_leaf(s,u->of) && !holds_half(s,u->of) && is_plain(u,width) && !u->negative && !u->absolute; }
/* Whether the halves of a stored color exchange their operands. A texel comes behind variables and uniforms, then
   the result is 2: the operation has them in this order. */
static int turns_texel(const Select *s, const Term *t, int upper) {
    const Use *a = t->in, *b = t->in+1;
    if (!s->p->cg->fragment || s->early || is_half(t) || t->width != 4 || !t->split) return 0;
    if (t->kind == TERM_MAD) {
        const Use *c = t->in+2;
        if (!is_plain_float(s,a,4) || !is_plain_float(s,b,4) || !is_plain_float(s,c,4) || is_uniform(a->of) || is_uniform(b->of) || is_uniform(c->of) || !is_texel(a->of)) return 0;
        return is_texel(b->of) ? !is_texel(c->of) && !upper : !is_texel(c->of) || upper;
    }
    if (!term_is_pair(t) || a->negative || a->absolute || b->negative || b->absolute) return 0;
    int sums = t->kind == TERM_MUL || t->kind == TERM_ADD;
    if (!is_leaf(s,a->of)) return sums && upper && is_leaf(s,b->of) && b->of->kind != TERM_LITERAL && (is_plain(b,4) || listed("xyzz",b,4)) ? 2 : 0;
    if (!is_texel(a->of) || holds_half(s,a->of) || !is_leaf(s,b->of) || !(is_plain(a,4) || listed("xyzz",a,4))) return 0;
    if (is_texel(b->of)) return sums && !upper;
    if (b->of->kind == TERM_LITERAL) return sums && !upper && is_even(b,4) && is_hardware_constant(b->of->bits[b->lane[0]]);
    return is_plain(b,4) || listed("xyzz",b,4) ? 2 : 0;
}
/* Whether no other pair of registers lies behind the varying. */
static int is_last_wide(const Select *s, const Term *t) {
    const Program *p = s->p;
    unsigned end = t->web->index+t->web->room;
    for (uint32_t i = 0; i < p->terms.count; ++i) {
        const Term *x = p->terms.items[i];
        if ((x->kind == TERM_INPUT || x->kind == TERM_QUERY) && x->web && (unsigned)x->web->index+x->web->room > end+1u) return 0;
    }
    return 1;
}
/* Whether a mad reads a vector where it lies. */
static int reads_outside(const Select *s, const Term *t) {
    for (unsigned k = 0; k < 3; ++k) if (t->in[k].unified && is_leaf(s,t->in[k].of) && !is_even(t->in+k,t->width)) return 1;
    return 0;
}
/* The value of one lane is the whole color. */
static int is_whole_color(const Term *t) { return t->users.count == 1 && t->users.items[0]->color && t->users.items[0]->kind == TERM_COPY && t->users.items[0]->width == 4; }
/* A multiply-add of three lanes that reads two texels names its factors the other way round in the first two lanes. */
static int turns_factors(const Select *s, const Term *t, const Piece *q) {
    unsigned texels = 0;
    if (t->kind != TERM_MAD || is_half(t) || t->width != 3 || q->count != 2 || q->lane[0] || !s->p->cg->fragment || s->early) return 0;
    for (unsigned k = 0; k < 3; ++k) {
        const Term *x = t->in[k].of;
        if ((!t->halved && !t->in[k].unified) || (k < 2 && (is_uniform(x) || x->secondary || x->kind == TERM_LITERAL))) return 0;
        texels += is_texel(x);
    }
    return texels == 2 && !equal_uses(t->in,t->in+2,3) && !equal_uses(t->in+1,t->in+2,3);
}
static void emit_piece(Select *s, const Term *t, const Piece *q, unsigned shift, Web *to) {
    static const MachineOp ops[] = {
        [TERM_COPY] = MOP_MUL, [TERM_ONE] = MOP_MUL, [TERM_MUL] = MOP_MUL, [TERM_ADD] = MOP_ADD, [TERM_MIN] = MOP_MIN, [TERM_MAX] = MOP_MAX,
        [TERM_MAD] = MOP_MAD, [TERM_DOT] = MOP_DOT, [TERM_FRACTION] = MOP_FRACTION, [TERM_DDX] = MOP_DDX, [TERM_DDY] = MOP_DDY,
        [TERM_RCP] = MOP_RCP, [TERM_RSQ] = MOP_RSQ, [TERM_LOG] = MOP_LOG, [TERM_EXP] = MOP_EXP,
        [TERM_IF_EQ] = MOP_CHOOSE, [TERM_IF_NE] = MOP_CHOOSE, [TERM_IF_LT] = MOP_CHOOSE, [TERM_IF_LE] = MOP_CHOOSE,
        [TERM_MASK_EQ] = MOP_TEST, [TERM_MASK_NE] = MOP_TEST, [TERM_MASK_LT] = MOP_TEST, [TERM_MASK_LE] = MOP_TEST, [TERM_MASK_GT] = MOP_TEST, [TERM_MASK_GE] = MOP_TEST};
    static const Piece all = {{0,1,2,3},4};
    unsigned mask = piece_mask(q,shift), n = q->count, reads = term_reads(t);
    int capped = 0;
    t = read_through(s,t,q,&capped);
    int turn = n == 2 ? turns_texel(s,t,q->lane[0] == 2) : 0;
    if (turn == 2) {
        Term *y = NEW(s->cg,Term);
        *y = *t;
        y->in[0] = t->in[1];
        y->in[1] = t->in[0];
        t = y;
    }
    int inside[3] = {0,0,0};
    unsigned settled = 0;
    Web *copy[3] = {NULL,NULL,NULL};
    Piece lanes = t->kind == TERM_DOT ? all : *q;
    if (t->kind == TERM_DOT) lanes.count = t->lanes;
    for (unsigned k = 0; k < t->count && k < 3; ++k) inside[k] = origin(s,t,k,reads == 1 ? 0 : q->lane[0]) == FROM_INSIDE;
    if (t->kind == TERM_MAD) {
        int whole = inside[2] && (inside[0] || inside[1]);
        for (unsigned k = 0; k < 3 && !whole; ++k) if (!inside[k] && !s->early && t->width > 1 && t->in[k].of->kind == TERM_UNIFORM && (is_settled(s,t,k) || !copyable(s,t,1u<<!k,k))) {
            const Settled *y = settled_operand(s,t,k);
            if (y->mask>>q->lane[0] & 1) { copy[k] = y->web; settled |= 1u<<k; }
        }
        if (!whole && is_register_pair(q)) for (unsigned k = 0; k < 3; ++k)
            if (!inside[k] && !copy[k] && !fits_pair(NATURAL,t->in+k,q->lane,2)) copy[k] = arranged_pair(s,t,k,q);
        /* The first source names no output or uniform. */
        for (unsigned k = 0; k < 2 && !whole && !copy[0] && !copy[1] && is_far(s,t,0) && is_far(s,t,1); ++k)
            if (!is_leaf(s,t->in[k].of) && t->in[k].lane[q->lane[0]] <= LANE_W) copy[k] = arranged_pair(s,t,k,q);
    } else if (term_is_pair(t) && !((t->kind == TERM_ADD || t->kind == TERM_MUL) && (inside[0] || inside[1])) &&
               !t->in[0].negative && n == 2 && is_register_pair(q) && !is_natural_second(t,1,q,inside[1]) && !is_natural_second(t,0,q,inside[0]) && !inside[1]) {
        const uint8_t *x = t->in[0].lane, *y = t->in[1].lane;
        int first = x[q->lane[0]] == LANE_Y && x[q->lane[1]] == LANE_Z, second = y[q->lane[0]] == LANE_Y && y[q->lane[1]] == LANE_Z;
        unsigned k = !(first && !second && !inside[0]);
        copy[k] = arranged_pair(s,t,k,q);
    } else if (s->samples && t->count > 1 && !is_half(t) && t->width == 2 && n == 2 && is_register_pair(q) && !inside[1] && t->in[1].of->kind != TERM_LITERAL && !t->in[1].negative && !t->in[1].absolute &&
               ((term_is_pair(t) && t->in[0].negative) || t->kind == TERM_FRACTION) && !is_natural_second(t,1,q,0)) copy[1] = arranged_pair(s,t,1,q); /* the first operand cannot take its place */
    if (term_is_choice(t) && t->masked && t->halved && q->lane[0] == 2) for (unsigned k = 1; k < 3; ++k) /* the last varying makes room */
        if (t->in[k].of->kind == TERM_INPUT && is_last_wide(s,t->in[k].of)) {
            copy[k] = arranged_pair(s,t,k,q);
            s->out->items[s->out->count-1].edge = 1; /* never part of a pair */
            copy[k]->bank = BANK_NONE;
        }
    if (needs_pair(s,t)) copy[1] = doubled_pair(s,t);
    Step *x = new_step(s,ops[t->kind],t);
    x->web = to;
    x->mask = (uint8_t)mask;
    if (t->kind == TERM_COPY && t->moves && !term_is_widening(t)) {
        x->op = t->moves == 2 && !is_half(t) ? MOP_OR : MOP_MOVE;
        if (is_half(t)) x->from = x->to = FORMAT_F16;
        read_operand(s,t,0,q,shift,x->in);
        return;
    }
    if (term_is_mask(t)) {
        static const Piece one = {{0},1};
        unsigned lane = t->mask_lane-1u;
        if (!t->mask_lane) cg_fail(s->cg,NULL,"this condition is not supported");
        x->relation = (uint8_t)(REL_EQ+t->kind-TERM_MASK_EQ);
        x->detail = t->compared;
        x->mask = to->half ? 15 : lane > 1 ? 15 : t->bytes ? 1 : 3;
        if (to->half) x->to = FORMAT_F16;
        if (is_half(t)) x->from = FORMAT_F16;
        if (t->width > 1) { /* in the secondary program for all lanes */
            x->mask = 15;
            for (unsigned k = 0; k < 2; ++k) read_operand(s,t,k,q,0,x->in+k);
        } else for (unsigned k = 0; k < 2; ++k) {
            Read *r = x->in+k;
            read_operand(s,t,k,&one,0,r);
            if (!lane) continue;
            r->lane[lane] = r->lane[0];
            r->lane[0] = LANE_NONE;
        }
        for (unsigned k = 0; k < 2; ++k) if (!x->in[k].web && (lane || t->width > 1)) for (unsigned l = 0; l < 4; ++l) {
            x->in[k].lane[l] = LANE_X;
            x->in[k].value[l] = t->in[k].of->bits[t->in[k].lane[0]];
        }
        return;
    }
    if (term_is_choice(t)) {
        x->relation = (uint8_t)(REL_EQ+t->kind-TERM_IF_EQ);
    }
    if (term_is_widening(t)) {
        x->op = MOP_PACK;
        x->from = FORMAT_F16;
        read_operand(s,t,0,q,shift,x->in);
        return;
    }
    if (is_half(t)) {
        x->to = FORMAT_F16;
        /* These write the last lane as well when it is computed behind them. */
        if (q->count == 1 && (t->kind == TERM_MAD || term_is_choice(t)) && to->half && !t->color) x->mask = 3; /* a word has two lanes */
        if (q->count == 3 && !t->sparse && (t->color ? fills_color(t) || t->masked : (t->kind == TERM_MAD || term_is_choice(t)) && to->half)) x->mask = 15;
        if (t->kind == TERM_COPY) {
            x->op = MOP_PACK;
            if (t->count == 1) {
                read_operand(s,t,0,q,shift,x->in);
                if (t->secondary && q->count == 3 && q->lane[2] == LANE_Z) { x->mask = 15; x->in[0].lane[3] = x->in[0].lane[0]; }
                if (holds_half(s,t->in[0].of)) { x->op = MOP_MOVE; x->from = FORMAT_F16; }
                return;
            }
            for (unsigned k = 0; k < 2; ++k) read_operand(s,t,k,t->width == 2 ? &(Piece){{(uint8_t)k},1} : &(Piece){{(uint8_t)(2*k),(uint8_t)(2*k+1)},2},shift,x->in+k);
            return;
        }
        if (!is_function(t)) x->from = FORMAT_F16;
    }
    if (t->kind == TERM_COPY && (t->stored || (is_guarded(t) && !t->in[0].negative && !t->in[0].absolute))) { x->op = !t->stored && t->width == 1 && !has_place(t->target) && readers_allow(s,home((Term *)t),0) && !(t->in[0].of->kind == TERM_INPUT && t->in[0].lane[0] & 1 && is_whole_color(t->target)) ? MOP_OR : MOP_MOVE; read_operand(s,t,0,q,shift,x->in); return; }
    x->single = t->kind == TERM_ONE || t->kind == TERM_COPY;
    x->apart = t->apart;
    x->turned = x->single && t->in[0].absolute && !t->in[0].negative && !q->lane[0] && (n < 3 || !term_is_leaf(t->in[0].of) || (!in_order(t->in,n) && !has_constant(t->in,n) && listed(cg_second_swizzles,t->in,n)));
    if (is_half(t) && n == t->width) lanes_of_readers(t,x->rest);
    else memset(x->rest,LANE_NONE,4);
    if (t->kind == TERM_MAD) x->turned = t->turned && ((n == 2 && q->lane[0] == 2) || t->halved);
    int exchanged = t->kind == TERM_MAD && !is_half(t) && n == 2 && (t->width != 3 ? t->direct || t->split : s->p->cg->fragment && t->in[0].negative != t->in[1].negative) && (t->in[2].unified || (t->halved && t->width == 3)) ? exchanges_factors(s,t,q->lane[0] == 2) : -1;
    x->detail = term_is_choice(t) ? t->in[0].of->bytes : t->kind != TERM_DOT ? 0 : (mask>>3 & 1 && shift == 0 && !t->direct && !t->split) || is_half(t) ? 4 : t->lanes == 2 ? 3 : t->lanes;
    x->padded = (uint8_t)(x->detail > t->lanes ? t->narrow ? 2 : 1 : 0);
    for (unsigned k = 0; k < t->count && k < 3; ++k) {
        read_operand(s,t,k,&lanes,t->kind == TERM_DOT ? 0 : shift,x->in+k);
        if (!k && (capped || (t->kind == TERM_ONE && q->lane[0] == 2 && third_inside(t->in[k].of) && (t->in[k].of->capped || s->early)))) memset(x->in[k].behind,LANE_0,3);
        if (settled>>k & 1) { x->in[k].web = copy[k]; for (unsigned i = 0; i < n; ++i) x->in[k].lane[q->lane[i]+shift] = q->lane[i]; }
        else if (copy[k]) use_pair(x->in+k,copy[k],q,shift);
        if (t->kind == TERM_DOT) for (unsigned l = t->lanes; l < x->detail; ++l) x->in[k].lane[l] = LANE_0;
    }
    if (t->kind == TERM_DOT && copy[1]) { x->in[1].lane[0] = LANE_X; x->in[1].lane[1] = LANE_Y; x->in[1].web = copy[1]; }
    if (exchanged < 0 && s->p->cg->fragment && !s->early && t->kind == TERM_MAD && !is_half(t) && n > 2 && n == t->width && t->in[2].unified && t->in[0].negative != t->in[1].negative && !reads_outside(s,t)) exchanged = 1; /* the first factor has the sign, which belongs to the second source here */
    if (exchanged >= 0) {
        x->arranged = 1;
        if (exchanged) { Read r = x->in[0]; x->in[0] = x->in[1]; x->in[1] = r; }
    }
    if (turns_factors(s,t,q)) {
        Read r = x->in[0];
        x->in[0] = x->in[1];
        x->in[1] = r;
        if (r.negative != x->in[0].negative) { x->in[0].negative ^= 1; x->in[1].negative ^= 1; } /* the sign stays */
    }
    if (turn == 1 || (n == 1 && turns_product(s,t,q->lane[0],shift))) { Read r = x->in[0]; x->in[0] = x->in[1]; x->in[1] = r; }
    if (is_half(t) && t->kind == TERM_MAD && n == 3 && is_texel(t->in[1].of) && !is_texel(t->in[0].of) && !t->in[1].negative && (is_leaf(s,t->in[0].of) || !is_even(t->in+1,3))) { Read r = x->in[0]; x->in[0] = x->in[1]; x->in[1] = r; }
    if (term_is_choice(t) && is_half(t) && n == 1 && x->mask == 3) for (unsigned k = 0; k < 3; ++k) { /* both lanes of the word get the value */
        x->in[k].lane[1] = (uint8_t)(k || x->in[k].lane[0] > LANE_W ? x->in[k].lane[0] : x->in[k].lane[0]+1);
        x->in[k].value[1] = x->in[k].value[0];
    }
    if (x->single) set_constant(x->in+1,mask,0x3f800000u);
    if (t->kind == TERM_ONE && t->kept) x->arranged = 1;
    if (t->kind == TERM_ONE && t->in[0].of->shares && t->in[0].of->in[2].copy) {
        read_operand(s,t->in[0].of,2,&(Piece){{0,0,0,0},4},0,x->in+1);
        memset(x->in[1].lane,x->in[1].lane[0],4);
        x->single = 0;
        x->arranged = 1;
    }
    if (x->single && t->secondary && t->in[0].of->kind == TERM_LITERAL && !x->in[0].web && n == 2 && x->in[0].value[q->lane[0]] == x->in[0].value[q->lane[1]] && x->in[0].value[q->lane[0]] != 0x3f800000u) x->turned = 1;
    if (is_half(t) && t->kind == TERM_DOT && t->lanes == 3 && n == 4 && !t->extended) { Read r = x->in[0]; x->in[0] = x->in[1]; x->in[1] = r; } /* for the whole color */
    if (t->kind == TERM_DOT) x->matrix = (uint8_t)(is_matrix_row(s,t->in[0].of) || is_matrix_row(s,t->in[1].of));
}

/* Whether another value is written to the output register behind this one. */
static int is_followed(const Select *s, const Term *t) {
    for (uint32_t i = 0; i < s->roots.count; ++i) {
        const Root *r = s->roots.items+i;
        if (r->term != t && r->first <= t->first+1u && t->first+1u < r->first+(uint32_t)r->term->width) return 1;
    }
    return 0;
}
static void emit_copy(Select *s, const Term *t, const Piece *q, unsigned shift, Web *to, int single) {
    Step *x = new_step(s,single && q->count == 1 ? MOP_OR : MOP_MOVE,t);
    x->web = to;
    x->mask = (uint8_t)piece_mask(q,shift);
    x->edge = 1;
    read_operand(s,t,0,q,shift,x->in);
    if (!single && !s->early && t->width == 1 && t->direct && (t->in[0].of->secondary || t->lone) && !(t->first & 1) && !is_followed(s,t)) { /* the register behind it is copied as well */
        x->mask = 3;
        x->in[0].lane[1] = (uint8_t)(x->in[0].lane[0]+1);
    }
}

/* A whole leaf goes register by register, other lanes through swizzled moves. */
static void emit_copies(Select *s, const Term *t) {
    static const uint8_t order[2][3][4] = {{{1,0,0,0},{1,0,2,0},{1,0,3,2}},{{0,1,0,0},{0,1,2,0},{0,1,3,2}}};
    const uint8_t *lane = t->in[0].lane;
    unsigned n = t->width, even = !(t->first & 1);
    /* The third lane of a whole value is moved as an integer. */
    const Term *of = t->in[0].of;
    int same = t->edge || (of->secondary && of->kind != TERM_ONE && is_plain(t->in,n) && n > 1);
    Pieces q = pieces(t);
    if (same || even) {
        int back = of->secondary && (of->kind == TERM_ONE ? of->in[0].of->kind != TERM_FRACTION || of->in[0].absolute : (of->kind == TERM_MUL || of->kind == TERM_ADD) && n == 4 && has_constant(of->in,n) && of->uniform);
        const Use *u = t->in;
        for (unsigned i = 0; i < q.count; ++i) {
            if (t->spread && i) { /* the other lanes repeat the first half */
                Step *x = new_step(s,MOP_MOVE,t);
                x->web = t->web;
                x->mask = (uint8_t)piece_mask(q.item+i,0);
                x->in[0].used = 1;
                x->in[0].web = t->web;
                for (unsigned l = 0; l < q.item[i].count; ++l) x->in[0].lane[q.item[i].lane[l]] = (uint8_t)l;
                continue;
            }
            emit_copy(s,t,q.item+(back ? q.count-1-i : i),0,t->web,same);
            if (n != 4 || q.count != 2 || same || s->early || of->secondary || u->lane[0] != u->lane[2] || u->lane[1] != u->lane[3]) continue;
            Step *x = s->out->items+s->out->count-1;
            if (!x->in[0].web && of->kind != TERM_LITERAL) continue;
            if (x->in[0].web && of->kind == TERM_LITERAL) continue; /* from the literal pool */
            x = new_step(s,MOP_MOVE,t); /* the second half repeats the first one */
            x->web = t->web;
            x->mask = 12;
            x->in[0].used = 1;
            x->in[0].web = t->web;
            x->in[0].lane[2] = LANE_X;
            x->in[0].lane[3] = LANE_Y;
            return;
        }
        return;
    }
#define LANES(count,...) do { Piece one = {{__VA_ARGS__},count}; emit_copy(s,t,&one,0,t->web,0); } while (0)
    if (n == 1) LANES(1,0);
    else if (n == 3 && lane[1] == lane[2]) { LANES(1,0); LANES(2,1,2); }
    else if (n > 2 && !(lane[0] == 0 && lane[1] == 1) && ((lane[1] == 0 && lane[2] == 1) || (lane[1] == 2 && lane[2] == 3))) {
        LANES(2,1,2);
        LANES(1,0);
        if (n == 4) LANES(1,3);
    } else {
        int plain = lane[0] == 0 && lane[1] == 1 && n > 2;
        for (unsigned i = 0; i < n; ++i) {
            Piece one = {{order[plain][n-2][i]},1};
            emit_copy(s,t,&one,0,t->web,plain && i < 2);
        }
    }
#undef LANES
}

static int equal_lanes(const Term *t, const Piece *a, const Piece *b) {
    if (a->count != b->count || t->kind == TERM_DOT) return 0;
    for (unsigned k = 0; k < t->count; ++k) for (unsigned i = 0; i < a->count; ++i) if (t->in[k].lane[a->lane[i]] != t->in[k].lane[b->lane[i]]) return 0;
    return 1;
}

/* Whether the operation cannot select the lanes, so that the load has to do it. */
static int loads_swizzled(const Term *t, unsigned k) {
    const char *table = is_half(t) ? (t->kind == TERM_MAD ? HALF_MAD[k] : k ? cg_second_swizzles : NULL) : t->kind == TERM_MAD ? ANY : term_is_pair(t) || t->kind == TERM_DOT ? cg_second_swizzles : NULL;
    if (t->masked && !is_half(t) && k && t->in[k].of->kind == TERM_LITERAL && t->in[k].of->width == 1) return 1;
    if (table == ANY && t->width == 4 && listed("xyz1",t->in+k,4)) return 0;
    if (t->kind == TERM_DOT && t->lanes == 2 && !is_half(t) && (t->in[k].lane[0] || t->in[k].lane[1] != LANE_Y)) return 1;
    return table && t->width+t->lanes > 1 && !fits(table,t->in+k,t->kind == TERM_DOT ? (1u<<t->lanes)-1 : t->live);
}
enum { LOAD_SWIZZLED, LOAD_VARIABLE, LOAD_TEXEL, LOAD_KNOWN, LOAD_CONSTANT, LOAD_ADDEND, LOAD_TURNS };
/* Swizzled variables are loaded first, then others, then texels, then the constants of the hardware and texels that are added to a product with one. */
static int is_upper_mad(const Term *t) { return t->kind == TERM_MAD && t->color && is_half(t) && t->width == 2 && t->first == 2; }
static unsigned load_turn(const Select *s, const Term *t, unsigned at) {
    const Term *x = t->in[at].of;
    int vector = 0;
    if (at && is_upper_mad(t) && t->in[at].lane[0] != t->in[at].lane[1]) return LOAD_SWIZZLED;
    if (loads_swizzled(t,at) && (is_half(t) || (at == 2 && t->kind == TERM_MAD && !s->p->cg->fragment))) return LOAD_SWIZZLED;
    for (unsigned k = 0; k < 2 && at == 2 && t->kind == TERM_MAD && x->kind == TERM_SAMPLE; ++k) if (load_turn(s,t,k) == LOAD_CONSTANT) return LOAD_ADDEND;
    if (is_texel(x) || x->stored || (t->masked && x->kind == TERM_LITERAL)) return LOAD_TEXEL;
    if (is_known(s,x)) return LOAD_KNOWN;
    for (unsigned k = 0; k < t->count; ++k) for (unsigned l = 1; l < t->width; ++l) vector = vector || t->in[k].lane[l] != t->in[k].lane[0];
    unsigned lanes = 0; /* what only one lane reads comes from the pool */
    for (unsigned l = 0; l < t->width; ++l) lanes += t->in[at].lane[l] <= LANE_W;
    return vector && lanes != 1 && !term_is_choice(t) && (is_half(t) || t->kind == TERM_MAD) && x->kind == TERM_LITERAL && x->width == 1 && is_hardware_constant(x->bits[0]) ? LOAD_CONSTANT : LOAD_VARIABLE;
}
/* A constant of the hardware that a vector operation of two operands reads in all lanes. */
static int reads_constant(const Term *t, unsigned at) {
    const Term *x = t->in[at].of;
    return term_is_pair(t) && !is_half(t) && t->width > 2 && !is_even(t->in+!at,t->width) && x->kind == TERM_LITERAL && x->width == 1 && is_hardware_constant(x->bits[0]);
}
/* Whether an earlier attempt has found that a constant is better loaded from the pool. */
static int is_hinted(const Select *s, uint32_t bits) {
    for (unsigned i = 0; i < s->cg->hints.pooled; ++i) if (s->cg->hints.pool[i] == bits) return 1;
    return 0;
}
/* A difference of three lanes becomes a multiply-add when one of its variables is read where it lies. The internal registers
 * are chosen before that, when the variable still has its copy. */
static void keep_phantom(Select *s, Term *t, unsigned k) {
    const Use *u = t->in+k, *other = t->in+!k;
    Term *x = u->of;
    if (!s->p->cg->fragment || s->early || s->samples || t->kind != TERM_ADD || t->width != 3 || is_half(t) || t->direct || t->split || !u->unified || other->unified || x->phantom) return;
    if (!is_leaf(s,x) || (x->kind != TERM_INPUT && x->kind != TERM_QUERY) || holds_half(s,x) || u->negative || !other->negative) return;
    x->phantom_ends = t->at;
    for (uint32_t i = 0; i < x->users.count; ++i) {
        const Term *user = x->users.items[i];
        if (reads_inside(user,x)) { x->phantom_ends = 0; return; }
        if (user->at > x->phantom_ends) x->phantom_ends = user->at;
    }
    for (uint32_t i = t->at; i < x->phantom_ends; ++i) if (is_barrier(s->order.items[i])) x->phantom_ends = i;
    x->phantom = new_web(s,BANK_ANY,4,x);
    x->phantom->phantom = 1;
    Step *y = new_step(s,MOP_MOVE,x);
    y->web = x->phantom;
    y->mask = 7;
    *PUSH(s->cg,s->phantoms) = x;
}
/* The comparison t reads a variable as it is whose copy would have lasted beyond it. */
static void keep_ghost(Select *s, const Term *t) {
    for (unsigned k = 0; k < t->count; ++k) {
        Term *x = t->in[k].of;
        if (x->ghost != t || x->phantom) continue;
        x->phantom_ends = FAR;
        x->phantom = new_web(s,BANK_ANY,4,x);
        x->phantom->phantom = 1;
        Step *y = new_step(s,MOP_MOVE,x);
        y->web = x->phantom;
        y->mask = 7;
        *PUSH(s->cg,s->phantoms) = x;
    }
}
/* A single value that the selection t reads has its register before the variables that are loaded for t. */
static void keep_value(Select *s, const Term *t) {
    if (!s->p->cg->fragment || s->early || s->samples || t->width != 1 || !(reads_apart(t) || t->bytes)) return;
    for (unsigned k = 0; k < t->count; ++k) {
        Term *x = t->in[k].of;
        if (is_leaf(s,x) || x->width != 1 || x->bytes || x->secondary || x->phantom || is_half(x) || x->at >= t->at || !x->issued) continue;
        x->phantom_ends = t->at;
        x->phantom = new_web(s,BANK_ANY,4,x);
        x->phantom->phantom = 1;
        Step *y = new_step(s,MOP_MOVE,x);
        y->web = x->phantom;
        y->mask = 7;
        *PUSH(s->cg,s->phantoms) = x;
        return;
    }
}
static void end_phantoms(Select *s, uint32_t at) {
    for (uint32_t i = 0; i < s->phantoms.count && s->out->count; ++i) {
        Step *step = s->out->items+s->out->count-1;
        if (s->phantoms.items[i]->phantom_ends == at) step->ends[step->ends[0] != NULL] = s->phantoms.items[i]->phantom;
    }
}
static void load_copies(Select *s, Term *t) {
    keep_ghost(s,t);
    for (unsigned n = 0; n < (unsigned)LOAD_TURNS*t->count; ++n) {
        unsigned k = n%t->count;
        Use *u = t->in+k;
        if (load_turn(s,t,k) != n/t->count) continue;
        Term *x = u->of;
        unsigned mask = 0;
        keep_phantom(s,t,k);
        if (!is_leaf(s,x) || (u->unified && !(t->masked && !t->direct && k && x->kind == TERM_LITERAL && x->width == 1 && !t->in[3-k].unified)) || u->copy) continue;
        if (loads_swizzled(t,k)) {
            Web *w = new_web(s,BANK_INTERNAL,4,x);
            Step *y = new_step(s,MOP_MOVE,x);
            for (unsigned l = 0; l < term_reads(t); ++l) if (t->kind == TERM_DOT || t->live>>l & 1) { mask |= 1u<<l; y->in[0].lane[l] = u->lane[l]; }
            y->web = w;
            y->mask = (uint8_t)mask;
            y->in[0].used = 1;
            y->in[0].web = leaf_web(s,x);
            if (t->masked && x->kind == TERM_LITERAL) {
                y->in[0].immediate = !x->bits[0];
                if (y->in[0].immediate) { y->in[0].web = NULL; memset(y->in[0].value,0,sizeof y->in[0].value); }
                else y->in[0].web->even = 1;
            }
            if (has_constant(u,term_reads(t))) { /* a move cannot select constants */
                y->op = MOP_MUL;
                y->single = 1;
                set_constant(y->in+1,mask,0x3f800000u);
            }
            u->copy = w;
            u->arranged = 1;
            continue;
        }
        uint32_t begin, end = 0;
        while (next_copy(x,&begin,&end)) {
            if (t->at < x->users.items[begin]->at || t->at > x->users.items[end-1]->at) continue;
            Web *w = new_web(s,BANK_INTERNAL,4,x);
            for (uint32_t i = begin; i < end; ++i) {
                Term *user = x->users.items[i];
                if (user->halved) continue;
                for (unsigned j = 0; j < user->count; ++j) {
                    if (user->in[j].of != x || user->in[j].unified || user->in[j].copy) continue;
                    user->in[j].copy = w;
                    if (j && reads_apart(user)) continue;
                    for (unsigned l = 0; l < term_reads(user); ++l)
                        if (user->in[j].lane[l] <= LANE_W && (!term_is_lanewise(user) || user->live>>l & 1)) mask |= 1u<<user->in[j].lane[l];
                }
            }
            keep_value(s,t);
            if (!mask) cg_fail(s->cg,NULL,"a copy that nothing reads");
            Term copy = {0};
            Piece q = {{0},0};
            copy.kind = TERM_COPY;
            copy.width = 4;
            copy.count = 1;
            copy.in[0] = (Use){x,{0,1,2,3},0,0,1,0,0,0,NULL,0};
            for (unsigned l = 0; l < 4; ++l) if (mask>>l & 1) q.lane[q.count++] = (uint8_t)l;
            Step *y = new_step(s,MOP_MOVE,x);
            if (x->base == BASE_HALF) { y->op = MOP_PACK; y->from = FORMAT_F16; }
            y->web = w;
            y->mask = (uint8_t)mask;
            read_operand(s,&copy,0,&q,0,y->in);
            /* The lanes of a texel are moved to the front, and the constant one lies in the second lane. */
            int one = x->kind == TERM_LITERAL && x->width == 1 && x->bits[0] == 0x3f800000u && !term_is_choice(t) && t->width > 1;
            int upper = k && is_upper_mad(t) && q.count == 2; /* only the first operand of a mad of halves has a free swizzle */
            if (x->kind == TERM_LITERAL && x->width == 3 && mask == 7 && !(x->bits[0] | x->bits[1] | x->bits[2]) && x->base == BASE_FLOAT) y->in[0].slot = 1; /* from (0,0,0,1) */
            if (is_texel(x) || one || upper) {
                Read r = y->in[0];
                w->moved = 1;
                y->mask = 0;
                for (unsigned i = 0; i < q.count; ++i) {
                    unsigned to = i+(unsigned)one+2u*(unsigned)upper;
                    w->place[q.lane[i]] = (uint8_t)to;
                    y->mask |= (uint8_t)(1u<<to);
                    y->in[0].lane[to] = r.lane[q.lane[i]];
                    y->in[0].value[to] = r.value[q.lane[i]];
                }
                for (unsigned l = 0; l < 4; ++l) if (!(y->mask>>l & 1)) y->in[0].lane[l] = LANE_NONE;
            }
            if ((load_turn(s,t,k) == LOAD_CONSTANT && !is_filled_mad(t)) || (s->p->cg->fragment && reads_constant(t,k))) {
                y->in[0].web = NULL;
                set_constant(y->in,y->mask,x->bits[0]);
            }
            if (x->kind == TERM_LITERAL && x->width == 1 && x->base == BASE_FLOAT && !y->in[0].web && is_hinted(s,x->bits[0])) {
                static const uint32_t unit[2] = {0,0x3f800000u};
                y->in[0].web = leaf_web(s,one ? term_constants(s->p,BASE_FLOAT,unit,2) : x);
                for (unsigned l = 0; l < 4; ++l) if (y->mask>>l & 1) y->in[0].lane[l] = one ? LANE_Y : LANE_X;
                memset(y->in[0].value,0,sizeof y->in[0].value);
            }
            break;
        }
    }
}

/* The products of one value have it in the same place as the first one, where the other factor allows it. */
static void follow_first(Select *s, Term *t) {
    const Term *x = t->in[0].of, *first = t;
    Use *b = t->in+1;
    if (!s->p->cg->fragment || s->early || is_register(s,t) || t->kind != TERM_MUL || t->width != 4 || is_half(t) || t->direct || t->split || !is_even(b,4) || b->negative || b->absolute || t->in[0].unified) return;
    if (b->of->kind != TERM_LITERAL && !(is_leaf(s,b->of) && b->unified)) return;
    if (is_leaf(s,x) && !t->twin) return;
    for (uint32_t i = 0; i < x->users.count; ++i) {
        const Term *y = x->users.items[i];
        if (y->kind != TERM_MUL || y->width != 4 || is_half(y)) continue;
        if (y->at < first->at) first = y;
    }
    if (first == t || first->in[1].of != x || first->in[0].of == x || first->in[0].negative) return; /* a sign has an order of its own */
    Use u = t->in[0];
    t->in[0] = *b;
    *b = u;
}

/* The color operation behind a selection loads its variable first when the selection reads the same variable. */
static void load_ahead(Select *s, Term *t) {
    if (t->moves && t->users.count == 1) {
        const Term *user = t->users.items[0];
        if (!term_is_choice(user) || user->in[0].of == t) return;
        t = t->users.items[0];
    }
    if (!term_is_choice(t) || t->width > 1 || is_half(t)) return;
    for (unsigned k = 1; k < 3; ++k) {
        Term *x = t->in[k].of, *copy = NULL;
        if (x->moves == 1 && !is_leaf(s,x)) { copy = x; x = x->in[0].of; }
        if (x->kind != TERM_INPUT) continue;
        for (uint32_t i = 0; i < x->users.count; ++i) {
            Term *y = x->users.items[i];
            unsigned leaves = 0, loads = 0;
            if (y->at <= t->at || !y->color || y->halved || !term_is_pair(y)) continue;
            for (unsigned j = 0; j < y->count; ++j) {
                leaves += is_leaf(s,y->in[j].of);
                loads += y->in[j].of == x && !y->in[j].unified && !y->in[j].copy && in_order(y->in+j,y->width);
            }
            if (leaves != 1 || !loads) continue;
            if (copy) copy->in[0].unified = 0;
            load_copies(s,y);
        }
    }
}
/* The output register gets a value that lies elsewhere. */
static void keep(Select *s, const Term *t, Web *from, unsigned lane, unsigned to, unsigned count) {
    Step *x = new_step(s,count > 1 ? MOP_PACK : MOP_MOVE,t);
    x->web = new_web(s,BANK_OUTPUT,count,t);
    x->web->index = (uint16_t)to;
    x->mask = (uint8_t)((1u<<count)-1);
    x->edge = x->kept = 1;
    x->in[0].used = 1;
    x->in[0].web = from;
    for (unsigned l = 0; l < count; ++l) x->in[0].lane[l] = (uint8_t)(lane+l);
}
/* The registers of parts that a pair holds are copied when both are there. */
static void finish_part(Select *s, Term *t) {
    Term *pair = t->target;
    if (!pair || !pair->waits) return;
    if (!--pair->waits && pair->count == 2) keep(s,t,pair->web,0,pair->first,2);
    t->web = new_web(s,BANK_OUTPUT,1,t);
    t->web->index = t->first;
    if (t->waits) t->target = NULL; /* its readers take the output register */
}

/* A copy of a single lane between even registers moves an integer. */
static int is_integer_copy(const Select *s, const Term *join, const Use *u, unsigned l) {
    const Term *x = u->of;
    int pair = s->p->cg->fragment && join->width == 2 && !join->rooted;
    if (l & 1 || !is_leaf(s,x) || (x->kind == TERM_LITERAL && !join->rooted && !pair) || u->negative || u->absolute || u->lane[0] > LANE_W || u->lane[0] & 1) return 0;
    if (!s->p->cg->fragment) return 1; /* attributes begin at even registers */
    if (x->kind == TERM_INPUT || x->kind == TERM_QUERY) return pair || join->stored || !(x->web->index & 1);
    return join->width == 2;
}
/* Writes the lanes of a value that is put together, except for those which are computed there. */
static void emit_lanes(Select *s, Term *t, unsigned lanes) {
    int color = s->p->cg->fragment && !s->early, inside = t->web->bank == BANK_INTERNAL, row = s->p->cg->fragment && s->early && !inside;
    for (unsigned l = 0; l < t->width; ++l) {
        const Use *u = t->in+l;
        if (!(lanes>>l & 1) || u->of->target == t || (t->web->covered|t->web->done|t->through)>>l & 1) continue;
        unsigned group = color || inside || row ? same_source(t,l) & (inside ? 15u : l < 2 ? 3u : 12u) : 1u<<l;
        int modified = u->negative || u->absolute;
        Term *copy = NEW(s->cg,Term); /* the steps name it */
        Piece q = {{0},0};
        copy->kind = modified ? TERM_ONE : TERM_COPY;
        copy->count = 1;
        copy->in[0] = *u;
        t->web->done |= (uint8_t)group;
        if (l == 2 && t->rest) {
            q.count = 1;
            copy->width = copy->live = 1;
            if (modified) { emit_piece(s,copy,&q,0,t->rest); continue; }
            emit_copy(s,copy,&q,0,t->rest,0);
            s->out->items[s->out->count-1].edge = 0;
            continue;
        }
        if (lane_total(group) == 1) {
            q.count = 1;
            copy->width = copy->live = 1;
            if (modified) { emit_piece(s,copy,&q,l,t->web); continue; }
            emit_copy(s,copy,&q,l,t->web,0);
            Step *x = s->out->items+s->out->count-1;
            x->edge = 0;
            if (row && !(l & 1) && u->of->kind == TERM_UNIFORM && !(u->lane[0] & 1)) x->op = MOP_OR;
            if (inside ? color || (l+1 < t->width && lane_total(same_source(t,l+1)) > 1) : !color && !(t->direct && t->width == 2) && !(t->split && !s->p->cg->fragment)) continue;
            const Use *v = u+1;
            if (color && !(l & 1) && l+1 < t->width && !((t->web->covered|t->web->done)>>(l+1) & 1) && word_of(u) >= 0 && word_of(v) >= 0 && word_of(u)/2 == word_of(v)/2 && (u->of == v->of || word_of(v) > word_of(u))) { /* both lanes lie in one register pair */
                x->mask |= (uint8_t)(2u<<l);
                x->in[0].lane[l+1] = (uint8_t)(x->in[0].lane[l]+word_of(v)-word_of(u));
                if (v->of != u->of) {
                    x->in[0].beside = leaf_web(s,v->of);
                    x->in[0].beside_lane = v->lane[0];
                }
                t->web->done |= (uint8_t)(2u<<l);
                continue;
            }
            if (!inside && is_integer_copy(s,t,u,l)) {
                x->op = MOP_OR;
                if (x->in[0].web && x->in[0].web->bank == BANK_INTERNAL) { x->in[0].web = leaf_web(s,u->of); x->in[0].lane[l] = u->lane[0]; } /* only whole registers are copied */
                continue;
            }
            if (l & 1 || l+1 >= t->width || (t->web->covered|t->web->done)>>(l+1) & 1 || !is_leaf(s,v->of) || v->negative || v->absolute || !is_leaf(s,u->of)) continue;
            Read r = {0}; /* one instruction moves two lanes */
            memset(r.lane,LANE_NONE,4);
            copy->in[0] = *v;
            read_operand(s,copy,0,&q,l+1,&r);
            if (!r.web || !x->in[0].web || (r.web->bank == BANK_INTERNAL && r.lane[l+1] > LANE_Y) || (x->in[0].web->bank == BANK_INTERNAL && x->in[0].lane[l] > LANE_Y)) continue; /* it only names the first half */
            x->op = MOP_PACK;
            x->twin = 1;
            x->mask |= (uint8_t)(2u<<l);
            x->in[1] = r;
            t->web->done |= (uint8_t)(2u<<l);
            continue;
        }
        copy->width = 4;
        copy->live = (uint8_t)group;
        for (unsigned k = 0; k < t->width; ++k) if (group>>k & 1) { copy->in[0].lane[k] = t->in[k].lane[0]; q.lane[q.count++] = (uint8_t)k; }
        if (modified) { emit_piece(s,copy,&q,0,t->web); continue; }
        emit_copy(s,copy,&q,0,t->web,0);
        s->out->items[s->out->count-1].edge = 0;
    }
}
/* Whether a pair of lanes reads the third lane of a value, which lies elsewhere, beside another one. */
static int mixes_third(const Term *t, const Piece *q) {
    if (q->count != 2 || t->kind == TERM_DOT) return 0;
    for (unsigned k = 0; k < t->count; ++k) {
        const uint8_t *lane = t->in[k].lane;
        if (term_is_leaf(t->in[k].of) || !t->in[k].unified || !third_inside(t->in[k].of) || term_reads(t) == 1) continue;
        if (lane[q->lane[0]] <= LANE_W && lane[q->lane[1]] <= LANE_W && (lane[q->lane[0]] == LANE_Z) != (lane[q->lane[1]] == LANE_Z)) return 1;
    }
    return 0;
}
/* The four words of the sampler come before those of its first use. */
static Web *sampler_web(Select *s, const Term *t) {
    for (uint32_t i = 0; i < s->p->webs.count; ++i) if (s->p->webs.items[i]->sampler == t->leaf+1u) return s->p->webs.items[i];
    Web *w = new_web(s,BANK_SA,4,t);
    w->sampler = (uint16_t)(t->leaf+1u);
    return w;
}
static void emit_sample(Select *s, const Term *t) {
    Step *x = new_step(s,MOP_SAMPLE,t);
    int explicit_level = s->early && t->lookup == TEXTURE_PLAIN; /* there are no derivatives */
    x->to = t->base == BASE_HALF ? FORMAT_F16 : FORMAT_F32;
    x->detail = explicit_level ? TEXTURE_LEVEL : t->lookup;
    x->dimension = t->lanes-1u;
    x->mask = 15;
    x->web = leaf_web(s,(Term *)t);
    for (unsigned k = 0; k < t->count; ++k) {
        Read *r = x->in+(k ? 2 : 0);
        r->used = 1;
        r->web = is_register(s,t->in[k].of) ? leaf_web(s,t->in[k].of) : t->in[k].of->web;
        if (!k && (t->in[k].of->kind == TERM_JOIN || t->in[k].of->kind == TERM_ONE) && r->web) r->web->coordinate = 1;
        for (unsigned l = 0; l < (k ? 1u : t->lanes); ++l) {
            r->lane[l] = t->in[k].lane[l];
            if (r->lane[l] != r->lane[0]+l || r->lane[l] > LANE_W) cg_fail(s->cg,NULL,"internal error: a coordinate is not in one register");
        }
    }
    x->in[1].used = 1;
    x->in[1].web = sampler_web(s,t);
    for (unsigned l = 0; l < 4; ++l) x->in[1].lane[l] = (uint8_t)l;
}
/* Compares two lanes and sets the predicate, the discard follows the last part of its condition. */
static void emit_test(Select *s, const Term *t) {
    static const Piece one = {{0},1};
    Web *copy = NULL;
    const Use *b = t->in+1;
    if (is_leaf(s,b->of) && !is_uniform(b->of) && b->lane[0] & 1 && !holds_half(s,b->of)) { /* the second operand lies in an even register */
        Step *y = new_step(s,MOP_OR,NULL);
        copy = new_web(s,BANK_NONE,1,NULL);
        copy->even = 1;
        y->web = copy;
        y->mask = 1;
        read_operand(s,t,1,&one,0,y->in);
        y->in[0].second = y->in[0].swapped = 0;
    }
    Step *x = new_step(s,MOP_TEST,t);
    x->mask = 1;
    x->relation = t->relation;
    x->detail = t->compared;
    x->when = t->when;
    x->predicate = !t->guards;
    if (is_half(t)) x->to = x->from = FORMAT_F16;
    for (unsigned k = 0; k < 2; ++k) {
        read_operand(s,t,k,&one,0,x->in+k);
        if (x->in[k].web && (x->from == FORMAT_F16) != (holds_half(s,t->in[k].of) || t->in[k].of->base == BASE_HALF)) cg_fail(s->cg,NULL,"a value of this precision is not supported here");
        if (k && copy) {
            x->in[1].web = copy;
            x->in[1].lane[0] = LANE_X;
        }
    }
    if (!t->kills) return;
    x = new_step(s,MOP_KILL,NULL);
    x->when = WHEN_NOT_P1;
    new_step(s,MOP_NOP,NULL);
}
/* The internal copy of a varying that has lanes of a color in their places takes the others when these are not read any more. */
static Web *host_of(const Select *s, const Term *join, const Term *part) {
    if (!s->p->cg->fragment || s->early || join->kind != TERM_JOIN || join->base != BASE_FLOAT || join->direct || join->split || join == part || (term_is_choice(part) && join->rehosted != 2)) return NULL;
    for (unsigned l = 0; l < join->width; ++l) {
        const Use *u = join->in+l;
        const Term *x = u->of;
        int good = u->copy && !u->arranged && u->lane[0] == l && !u->negative && !u->absolute && is_leaf(s,x);
        for (uint32_t i = 0; i < x->users.count && good; ++i) {
            const Term *y = x->users.items[i];
            for (unsigned k = 0; k < y->count; ++k) if (y != join && y->in[k].of == x && y->in[k].copy == u->copy && y->at > part->at) good = 0;
        }
        for (unsigned k = 0; k < join->width && good; ++k) if (join->in[k].of == x && join->in[k].lane[0] != k) good = 0; /* a lane that moves */
        if (good) return u->copy;
        /* So does a computed value of which only some lanes have changed. */
        if (is_leaf(s,x) || x == part || !x->web || x->web->bank != BANK_INTERNAL || x->web->half || x->target || x->base != BASE_FLOAT || x->width != 4 || x->at >= part->at || u->lane[0] != l || u->unified || u->negative || u->absolute) continue;
        good = 1;
        for (uint32_t i = 0; i < x->users.count && good; ++i) good = x->users.items[i] == join || x->users.items[i]->at <= part->at;
        for (unsigned k = 0; k < join->width && good; ++k) if (join->in[k].of == x && (join->in[k].lane[0] != k || join->in[k].negative || join->in[k].absolute)) good = 0;
        if (good) return x->web;
    }
    return NULL;
}
/* Whether the varying below a color is loaded for the operations before it. */
static void note_host(Select *s) {
    for (uint32_t i = 0; i < s->order.count && s->p->cg->fragment && !s->early; ++i) {
        const Term *t = s->order.items[i];
        if (t->kind != TERM_JOIN || t->base != BASE_FLOAT) continue;
        if (s->cg->hints.hosted == 1 && t->rehosted) {
            int kept = 0;
            for (unsigned l = 0; l < t->count; ++l) kept = kept || (is_leaf(s,t->in[l].of) && !t->in[l].unified && !t->in[l].cut);
            if (!kept && !s->cg->hints.settled) { s->cg->hints.hosted = 2; s->cg->hints.changed = 1; }
        }
        if (!t->web || !t->web->over || s->cg->hints.hosted) continue;
        for (uint32_t k = 0; k < s->order.count; ++k) {
            const Term *y = s->order.items[k];
            for (unsigned n = 0; n < y->count && y != t; ++n) if (y->in[n].of->web == t->web->over && !y->in[n].unified && !y->halved && y->kind != TERM_KEEP) s->cg->hints.hosted = s->cg->hints.changed = !s->cg->hints.settled;
        }
    }
}
static void emit_value(Select *s, Term *t);
static void emit_term(Select *s, Term *t) {
    uint32_t begin = s->out->count;
    const Web *w = home(t)->web;
    if (t->leads) {
        Term *join = t->leads;
        unsigned lanes = 0;
        for (unsigned l = 0; l < join->width; ++l) if (is_leaf(s,join->in[l].of)) lanes |= 1u<<l;
        if (!join->web) join->web = new_web(s,BANK_INTERNAL,join->width,join);
        emit_lanes(s,join,lanes);
    }
    if (is_guarded(t) && t->kind == TERM_COPY && w && t->in[0].of->web == w) return; /* it is a texel in its place */
    if (t->kind == TERM_GUARD || (is_guarded(t) && t->kind == TERM_COPY && w && w->over && w->covered>>home_lane(t) & 1)) return; /* it is there */
    emit_value(s,t);
    if (is_guarded(t) && t->when && t->again) for (unsigned i = 0, both = !home(t)->split, at = home_lane(t); i < 2u-both; ++i) {
        unsigned lanes = (unsigned)t->again<<at & (both ? 15u : i ? 12u : 3u);
        if (!lanes) continue;
        Step *x = new_step(s,MOP_MOVE,t);
        x->web = home(t)->web;
        x->mask = (uint8_t)lanes;
        x->in[0].used = 1;
        x->in[0].web = x->web;
        for (unsigned l = at; l < 4; ++l) if (lanes>>l & 1) x->in[0].lane[l] = (uint8_t)(at+t->repeats[l-at]);
    }
    if (is_guarded(t) && t->when) for (uint32_t i = begin; i < s->out->count; ++i) if (s->out->items[i].web == home(t)->web) s->out->items[i].when = t->when;
}
static void emit_value(Select *s, Term *t) {
    if (t->kind == TERM_TEST) { emit_test(s,t); return; }
    if (t->kind == TERM_PACK) {
        if (!t->users.count) return;
        t->web = new_web(s,BANK_OUTPUT,t->width,t);
        t->web->index = t->first;
        return;
    }
    if (t->kind == TERM_KEEP) {
        Term *x = t->in[0].of;
        if (!x->target) keep(s,x,x->web,0,t->first,1);
        else if (x->target->count == 1) keep(s,x,x->target->web,x->shift,t->first,1);
        return;
    }
    if (t->kind == TERM_SAMPLE) { emit_sample(s,t); return; }
    unsigned shift = home_lane(t);
    Term *owner = home(t);
    int parts = owner->direct || owner->split || t->halved, inside = owner->inside || (term_is_choice(owner) && !owner->direct && !owner->split) || stays_inside(s,owner);
    if (t->target && owner->inside && shift && !owner->web) {
        unsigned first = 0;
        while (first < shift && is_leaf(s,owner->in[first].of)) ++first;
        if (first == shift) {
            owner->web = new_web(s,BANK_INTERNAL,owner->width,owner);
            emit_lanes(s,owner,(1u<<shift)-1);
        }
    }
    if (t->target && !owner->web && !s->p->cg->fragment && !is_guarded(t) && !owner->direct && !owner->split && !(t->kind == TERM_ONE && has_constant(t->in,t->width))) { /* what lies in its place already comes first */
        unsigned lanes = 0;
        for (unsigned l = 0; l < owner->width; ++l) {
            const Use *u = owner->in+l;
            lanes |= (unsigned)(is_leaf(s,u->of) && u->lane[0] == l && !u->negative && !u->absolute)<<l;
        }
        if (lanes) {
            owner->web = new_web(s,BANK_INTERNAL,owner->width,owner);
            emit_lanes(s,owner,lanes);
        }
    }
    load_ahead(s,t);
    if (t->kind == TERM_COPY && t->base == BASE_HALF && t->moves == 1 && t->users.count == 1 && t->users.items[0]->returned && term_is_choice(t->users.items[0]) && only_uniforms(t)) load_copies(s,t->users.items[0]);
    if (t->moves == 4 && t->users.count == 1 && t->users.items[0]->returned && !t->in[0].of->secondary) load_copies(s,t->users.items[0]); /* the variable beside a texel or a constant is loaded first */
    if (!t->halved) load_copies(s,t);
    if (t->kind == TERM_ADD && t->users.count == 1 && t->width > 1) { /* two varyings are loaded before the difference that selects one of them */
        Term *user = t->users.items[0];
        int varyings = term_is_choice(user) && user->color && !user->halved;
        for (unsigned k = 1; k < 3 && varyings; ++k) varyings = user->in[k].of->kind == TERM_INPUT && user->in[k].of->users.count == 1 && !user->in[k].unified && in_order(user->in+k,user->width);
        if (varyings) load_copies(s,user);
    }
    if (is_guarded(t) && t->kind == TERM_COPY && t->base == BASE_HALF && t->in[0].of->secondary) { /* it may lie in the registers of the variables that are loaded */
        Term *x = t->target->in[2].of;
        if (x->kind != TERM_COPY) load_copies(s,x);
    }
    if (t->color) {
        if (!s->color) {
            s->color = new_web(s,BANK_PA,2,t);
            s->color->half = s->color->result = 1;
        }
        t->web = owner->web = s->color;
        shift = t->first;
    } else if (!owner->web && (owner->split || (s->early && owner->direct)) && holds_half(s,owner)) {
        int whole = owner->width > 1;
        for (uint32_t i = 0; i < owner->users.count; ++i) whole = whole || owner->users.items[i]->moves == 4;
        owner->web = new_web(s,whole ? BANK_NONE : BANK_ANY,(owner->width+1u)/2,owner);
        owner->web->half = 1;
    } else if (!owner->web) {
        owner->web = new_web(s,owner->direct && !s->early ? BANK_OUTPUT : parts && !inside ? BANK_NONE : mask_bank(s,owner,is_free(s,owner) ? BANK_ANY : BANK_INTERNAL),term_is_mask(owner) && owner->width == 1 ? 2 : owner->width,owner);
        if (owner->direct && !s->early) owner->web->index = owner->first;
        if (owner->web->bank == BANK_INTERNAL) owner->web->host = host_of(s,owner,t);
        owner->web->either = (uint8_t)(owner->web->bank == BANK_NONE && s->p->cg->fragment && !s->early && t == owner && t->halved && t->kind == TERM_MAD && t->width == 4);
        if (!s->early && is_part(s,owner) && owner->users.count > 1 && !is_other_part(s,owner)) {
            owner->web->bank = BANK_ANY;
            owner->web->home = (uint16_t)(owner->first+1);
        }
        if (third_inside(owner)) {
            owner->rest = s->early ? new_web(s,BANK_NONE,1,owner) : owner->capped ? new_web(s,BANK_ANY,1,owner) : new_web(s,BANK_INTERNAL,4,owner);
            owner->rest->third = 1;
        }
    }
    if (t->target && owner->stored && shift) emit_lanes(s,owner,(1u<<shift)-1); /* the lanes in front of it */
    if (t->kind == TERM_COPY && t->direct && !is_half(t) && !term_is_widening(t)) { emit_copies(s,t); return; }
    if (t->kind == TERM_JOIN) { emit_lanes(s,t,15); return; }
    Pieces q;
    if (!parts && t->kind == TERM_DOT && t->lanes == 2 && t->width == 4) { /* it has three lanes at most */
        const Use *b = t->in+1;
        int even = !is_half(t) && t->in[0].lane[0] == t->in[0].lane[1] && (b->lane[0] == b->lane[1] || (b->of->moves == 3 && b->of->in[0].lane[0] == b->of->in[0].lane[1]));
        t->live = even ? 5 : 7;
        for (uint32_t i = 0; i < t->users.count; ++i) {
            Term *y = t->users.items[i];
            for (unsigned k = 0; k < y->count; ++k) if (y->in[k].of == t) for (unsigned l = 0; l < y->width; ++l) {
                if (y->in[k].lane[l] == LANE_W) y->in[k].lane[l] = LANE_Z;
                if (even && y->in[k].lane[l] == LANE_Y) y->in[k].lane[l] = LANE_X;
            }
        }
    }
    if (parts) q = pieces(t);
    else {
        q.count = 1;
        q.item[0].count = 0;
        for (unsigned l = 0; l < t->width; ++l) if (t->live>>l & 1) q.item[0].lane[q.item[0].count++] = (uint8_t)l;
    }
    if (parts && !is_half(t)) for (unsigned i = 0; i < q.count && q.count < 4; ++i) {
        if (!mixes_third(t,q.item+i)) continue;
        memmove(q.item+i+2,q.item+i+1,(q.count-i-1)*sizeof *q.item);
        q.item[i+1] = (Piece){{q.item[i].lane[1]},1};
        q.item[i].count = 1;
        ++q.count;
        if (i == 1) { Piece x = q.item[0]; q.item[0] = q.item[1]; q.item[1] = x; } /* the lane behind the first one is written before it */
        ++i;
    }
    for (unsigned i = 0; i < q.count; ++i) {
        Piece *x = q.item+i;
        Web *to = owner->web;
        if (owner->rest && shift+x->lane[0] == 2) { emit_piece(s,t,x,0u-x->lane[0],owner->rest); continue; }
        if (t->spread && i) { /* the other lanes repeat the first half */
            Step *y = new_step(s,MOP_MOVE,t);
            y->web = to;
            y->mask = (uint8_t)piece_mask(x,0);
            y->in[0].used = 1;
            y->in[0].web = to;
            for (unsigned l = 0; l < x->count; ++l) y->in[0].lane[x->lane[l]] = (uint8_t)l;
            continue;
        }
        if (t->direct && x->count == 2) {
            unsigned j = 0;
            while (j < i && !equal_lanes(t,q.item+j,x)) ++j;
            if (j < i) { /* equal halves are computed once */
                Step *y = new_step(s,MOP_MOVE,t);
                y->web = to;
                y->mask = (uint8_t)piece_mask(x,0);
                y->in[0].used = 1;
                y->in[0].web = to;
                for (unsigned l = 0; l < 2; ++l) y->in[0].lane[x->lane[l]] = q.item[j].lane[l];
                continue;
            }
        }
        if (parts && !t->sparse && x->count == 2 && x->lane[0] & 1 && !pair_encodes(s,t,x)) {
            for (unsigned l = 0; l < 2; ++l) { Piece one = {{x->lane[l]},1}; emit_piece(s,t,&one,shift,to); }
        } else emit_piece(s,t,x,shift,to);
    }
}

/* Copies of values to further outputs, or to the only one when readers keep the value internal. */
static void emit_root_copies(Select *s, Term *t, uint32_t first, uint32_t count, int all) {
    for (uint32_t i = first; i < first+count; ++i) {
        const Root *r = s->roots.items+i;
        if (r->term != t || ((r->first == t->first && t->direct) || (r->first != t->first) != all)) continue;
        if (t->alone && s->p->output_register[t->pack->leaf]+t->position == r->first) continue; /* see TERM_KEEP */
        if (s->early && (t->direct || all)) continue;
        Web *to = new_web(s,s->early ? BANK_NONE : BANK_OUTPUT,t->width,t);
        if (!s->early) to->index = r->first;
        for (unsigned l = 0; l < t->width;) {
            Step *x = new_step(s,MOP_MOVE,t);
            x->web = to;
            x->edge = 1;
            x->in[0].used = 1;
            x->in[0].web = t->web;
            do { x->mask |= (uint8_t)(1u<<l); x->in[0].lane[l] = (uint8_t)l; ++l; } while (l < t->width && (r->first+l) & 1);
        }
        if (s->early) { t->uniform = to; return; }
    }
}

/* A step that copies one output register to another. Returns the numbers of both. */
static int is_output_copy(const Step *x, unsigned *to, unsigned *from) {
    unsigned l = 0;
    if (x->op != MOP_MOVE || !x->edge || !x->mask || x->mask & (x->mask-1) || x->web->bank != BANK_OUTPUT || !x->in[0].web || x->in[0].web->bank != BANK_OUTPUT) return 0;
    while (!(x->mask>>l & 1)) ++l;
    *to = x->web->index+l;
    *from = x->in[0].web->index+x->in[0].lane[l];
    return 1;
}
/* Neighbouring copies of single lanes into one register pair are one instruction. */
static void merge_copies(Select *s) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < s->out->count; ++i) {
        Step *a = n ? s->out->items+n-1 : NULL, *b = s->out->items+i;
        if (a && a->edge && b->edge && a->op == b->op && a->web == b->web && a->in[0].web == b->in[0].web && a->mask != b->mask &&
            !(a->mask & (a->mask-1)) && !(b->mask & (b->mask-1))) {
            unsigned x = 0, y = 0;
            while (!(a->mask>>x & 1)) ++x;
            while (!(b->mask>>y & 1)) ++y;
            if ((a->web->index+x)/2 == (a->web->index+y)/2) {
                a->mask |= b->mask;
                a->in[0].lane[y] = b->in[0].lane[y];
                a->in[0].value[y] = b->in[0].value[y];
                a->op = MOP_MOVE;
                continue;
            }
        }
        unsigned to[2], from[2];
        if (a && is_output_copy(a,to,from) && is_output_copy(b,to+1,from+1) && !(to[0] & 1) && to[1] == to[0]+1 && from[0]/2 == from[1]/2) {
            Web *w = new_web(s,BANK_OUTPUT,2,a->term), *x = new_web(s,BANK_OUTPUT,2,a->term);
            w->index = (uint16_t)to[0];
            x->index = (uint16_t)(from[0] & ~1u);
            a->web = w;
            a->mask = 3;
            a->in[0].web = x;
            for (unsigned l = 0; l < 2; ++l) a->in[0].lane[l] = from[l] & 1;
            continue;
        }
        s->out->items[n++] = *b;
    }
    s->out->count = n;
}

/* Values whose lanes end up in a join are computed there. */
static void aim(Select *s, Term *join) {
    if (join->kind != TERM_JOIN || is_register(s,join)) return;
    for (unsigned l = 0; l < join->width; ++l) {
        Term *x = join->in[l].of;
        unsigned lane = join->in[l].lane[0], n = 0;
        if (is_leaf(s,x) || x->target || x->rooted || x->own || x->kind == TERM_JOIN || x->users.count != 1 || lane || join->in[l].negative || join->in[l].absolute) continue;
        while (l+n < join->width && n < x->width && join->in[l+n].of == x && join->in[l+n].lane[0] == n && !join->in[l+n].negative && !join->in[l+n].absolute) ++n;
        if (n != x->width) continue;
        for (unsigned k = 0; k < join->width; ++k) if ((k < l || k >= l+n) && join->in[k].of == x) n = 0; /* it is read in other places too */
        if (!n) continue;
        x->target = join;
        x->shift = (uint8_t)l;
    }
}

/* The rows of a matrix product read a vector that is put together. */
static int is_matrix_operand(const Term *t) {
    if (t->kind != TERM_JOIN || t->users.count < 2) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if (y->kind != TERM_DOT || y->lanes != t->width+(t->width == 3 && y->in[y->in[1].of == t].lane[3] == LANE_1)) return 0;
        for (unsigned k = 0; k < 2; ++k) if (y->in[k].of == t && (y->in[k].negative || y->in[k].absolute || !is_plain(y->in+k,t->width))) return 0;
    }
    return 1;
}
/* One move loads lanes of both halves into an internal register. */
static int spans(const Select *s, const Term *t) {
    if (t->kind != TERM_JOIN || (s->p->cg->fragment && !t->capped)) return 0;
    for (unsigned l = 0; l < 2; ++l) if (term_is_leaf(t->in[l].of) && t->in[l].of->kind != TERM_LITERAL && same_source(t,l) & 12) {
        int natural = !t->capped; /* its pairs are read where they are */
        for (unsigned k = 0; k < t->width; ++k) natural = natural && (t->in[k].of != t->in[l].of || t->in[k].lane[0] == k);
        if (!natural) return 1;
    }
    return 0;
}
/* A copy that had to give up its register keeps it until the value that takes it is written. */
static void end_copies(const Select *s, uint32_t at, uint32_t begin) {
    for (uint32_t i = 0; i < s->holds.count; ++i) {
        const Term *x = s->holds.items[i].term;
        Web *w = NULL;
        if (s->holds.items[i].at != at) continue;
        for (uint32_t k = 0; k < x->users.count; ++k) {
            const Term *user = x->users.items[k];
            for (unsigned j = 0; j < user->count && user->at < at; ++j) if (user->in[j].of == x && user->in[j].copy) w = user->in[j].copy;
        }
        uint32_t from = begin; /* the load that takes the register */
        while (from < s->out->count && !(s->out->items[from].term == s->holds.items[i].by && is_leaf(s,s->out->items[from].term))) ++from;
        Step *step = s->out->items+(from < s->out->count ? from : begin);
        if (!w) w = x->phantom;
        if (w && !step->ends[1]) step->ends[step->ends[0] != NULL] = w;
    }
}
/* Values that are read behind a texture access or a discard lie in unified registers. */
static void store_values(Select *s) {
    for (uint32_t p = 0; p < s->order.count; ++p) {
        if (!is_barrier(s->order.items[p])) continue;
        for (uint32_t i = 0; i < p; ++i) {
            Term *t = s->order.items[i], *x = home(t);
            int later = 0;
            if (x->stored || x->rooted || t->kind == TERM_KEEP || t->kind == TERM_PACK) continue;
            for (uint32_t k = 0; k < x->users.count; ++k) later = later || x->users.items[k]->at > p;
            if (x != t) later = later || x->at > p;
            if (!later) continue;
            x->stored = x->split = 1;
            x->inside = 0;
            if (!x->half || x->base != BASE_FLOAT) continue;
            for (unsigned k = 0; k < x->count; ++k) if (is_uniform(x->in[k].of) && x->in[k].of->base == BASE_HALF) cg_fail(s->cg,NULL,"a constant of a stored sum is not supported");
            x->half = 0;
        }
    }
}
/* Every operation follows the test that it depends on, since all of these set the same predicate. */
static void check_guards(Select *s) {
    const Term *test = NULL;
    for (uint32_t i = 0; i < s->order.count; ++i) {
        const Term *t = s->order.items[i];
        if (t->kind == TERM_TEST && t->guards) test = t;
        if (!is_guarded(t) || !t->when || t->target->in[0].of == test) continue;
        if (s->cg->hints.settled) cg_fail(s->cg,NULL,"two conditions need the same predicate");
        s->cg->hints.unguarded = 1;
        cg_retry(s->cg);
    }
}
/* A varying that nothing else reads is overwritten where it is. */
static void place_guard(Select *s, Term *t) {
    Term *base = t->in[1].of, *x = t->in[2].of, *of = base->in[0].of;
    unsigned written = 0, lanes = (unsigned)x->again<<x->shift;
    if (t->base == BASE_HALF || (lanes & 3 && lanes & 12 && x->live != 1)) return;
    int again = 0;
    for (unsigned k = 0; k < x->count; ++k) again = again || x->in[k].of == base;
    for (uint32_t i = 0; i < t->users.count && again; ++i) { /* one of two operands has to be loaded, and the variable is read twice */
        const Term *y = t->users.items[i];
        unsigned whole = 0;
        for (unsigned k = 0; k < y->count && y->count == 2 && t->width > 2 && !y->color; ++k) whole += y->in[k].of != t && is_leaf(s,y->in[k].of) && y->in[k].of->kind != TERM_LITERAL && !is_even(y->in+k,term_reads(y));
        if (whole) return;
    }
    if (t->inside || t->target || !readers_allow(s,t,0) || base->kind != TERM_COPY || of->kind != TERM_INPUT || !of->web || base->in[0].negative || base->in[0].absolute) return;
    int at = (int)base->in[0].lane[0], good = !((of->web->index+at) & 1);
    for (unsigned l = 0; l < t->width; ++l) good = good && base->in[0].lane[l] == at+l;
    for (uint32_t i = 0; i < of->users.count; ++i) good = good && (of->users.items[i]->at <= x->at || of->users.items[i] == t);
    for (unsigned l = 0; l < t->width && good; l += 2) { /* no part reads what one before it has written */
        for (unsigned k = 0; k < x->count; ++k) for (unsigned i = l; i < t->width && i < l+2; ++i) {
            const Use *u = x->in+k;
            if (i < x->shift || i >= (unsigned)x->shift+x->width) continue;
            unsigned from = term_reads(x) == 1 ? 0 : i-x->shift;
            if (u->lane[from] > LANE_W) continue;
            if (u->of == base) good = good && !(written>>u->lane[from] & 1);
            if (u->of == of && u->lane[from] >= at) good = good && !(written>>(u->lane[from]-at) & 1);
        }
        written |= 3u<<l;
    }
    if (!good) return;
    t->web = new_web(s,BANK_PA,t->width,t);
    t->web->over = of->web;
    t->web->apart = (int8_t)at;
    t->web->covered = (uint8_t)((1u<<t->width)-1);
    t->split = x->split = base->split = 1;
    move_out(s,t,0);
    move_out(s,base,0);
}
static void select_stream(Select *s) {
    if (s->p->cg->fragment && !s->early) walk(s,view_lanes);
    count_users(s);
    walk(s,move_sign);
    walk(s,fuse);
    count_users(s);
    walk(s,leave_rest);
    walk(s,move_swizzle);
    if (s->p->cg->fragment && !s->early) walk(s,note_placed);
    walk(s,order_operands);
    walk(s,choose_format);
    walk(s,extend_dot);
    walk(s,exchange_halves);
    walk(s,arrange_mad);
    count_users(s);
    walk(s,share_one);
    walk(s,aim);
    if (!s->early) {
        add_packs(s);
        walk(s,read_packs);
        count_users(s);
        walk(s,leave_base);
        count_users(s);
    }
    sequence(s);
    check_guards(s);
    store_values(s);
    for (uint32_t i = 0; i < s->order.count; ++i) { /* users in the order of evaluation */
        Term *t = s->order.items[i];
        for (unsigned k = 0; k < t->count; ++k) t->in[k].of->users.count = 0;
    }
    for (uint32_t i = 0; i < s->order.count; ++i) {
        Term *t = s->order.items[i];
        for (unsigned k = 0; k < t->count; ++k) {
            Term *x = t->in[k].of;
            int listed = t->kind == TERM_TEST;
            for (uint32_t j = 0; j < x->users.count; ++j) listed = listed || x->users.items[j]->kind != TERM_TEST;
            if (is_leaf(s,x) && !listed) *PUSH(s->cg,s->leaves) = x;
            add_user(s,x,t);
            if (x->viewed) add_user(s,x->viewed,t);
        }
    }
    for (uint32_t i = 0; i < s->order.count; ++i) if (s->order.items[i]->kind == TERM_GUARD) place_guard(s,s->order.items[i]);
    for (uint32_t i = 0; i < s->order.count; ++i) {
        Term *t = s->order.items[i];
        if (t->rooted || t->inside || !(t->width == 2 || t->kind == TERM_JOIN) || t->target || spans(s,t) || is_wide_map(t) || is_matrix_operand(t) || !readers_allow(s,t,0)) continue;
        int outputs = 1; /* a whole operation prefers a wide operand in an internal register */
        for (uint32_t k = 0; k < t->users.count; ++k) outputs = outputs && t->users.items[k]->rooted;
        if (t->width > 2 && !outputs && !t->outside) continue;
        move_out(s,t,0);
        t->split = 1;
        for (unsigned l = 0; t->web && t->web->over && l < t->count; ++l) if (t->in[l].of->target == t) {
            Term *x = t->in[l].of;
            x->split = 1;
            if (x->kind == TERM_GUARD) x->in[1].of->split = x->in[2].of->split = 1;
        }
    }
    for (uint32_t i = 0; i < s->order.count; ++i) { /* halves stay in the registers that are read as such */
        Term *t = s->order.items[i];
        if (t->rooted || t->target || !holds_half(s,t) || !readers_allow(s,t,0)) continue;
        move_out(s,t,0);
        t->split = 1;
    }
    for (uint32_t i = 0; i < s->order.count; ++i) { /* what the last lane of a color is computed from stays outside as well */
        Term *t = s->order.items[i];
        const Term *y = t->users.count == 1 ? t->users.items[0] : t;
        if (t->rooted || t->target || t->width != 1 || is_half(t) || y->kind != TERM_MAD || !y->sparse) continue;
        move_out(s,t,0);
        t->split = 1;
    }
    if (s->early) for (uint32_t i = 0; i < s->order.count; ++i) { /* values stay in the uniform registers when their readers take them by halves */
        Term *t = s->order.items[i];
        int ones = (t->width == 3 || (t->width == 1 && s->p->cg->fragment)) && t->users.count > 0;
        for (uint32_t k = 0; k < t->users.count; ++k) ones = ones && t->users.items[k]->kind == TERM_ONE;
        if (!ones || t->rooted || t->target || t->kind == TERM_JOIN || !has_parts(t) || !readers_allow(s,t,0)) continue;
        move_out(s,t,0);
        t->split = 1;
    }
    place_roots(s);
    sort_leaves(s);
    release(s,0);
    for (uint32_t i = 0; i < s->order.count; ++i) { /* the results of functions stay outside when no operand has to be copied for that */
        Term *t = s->order.items[i];
        if (t->kind == TERM_COPY && t->moves == 4) { move_out(s,t->in[0].of,0); t->in[0].of->split = 1; }
        if (t->rooted || t->target || !is_wide_map(t) || !readers_allow(s,t,0)) continue;
        move_out(s,t,0);
        t->split = 1;
    }
    scan(s);
    s->finished = 1;
    if (s->failed) cg_fail(s->cg,NULL,"the expression needs too many registers");
    release(s,1);
    for (uint32_t i = 0; i < s->order.count; ++i) {
        Term *t = s->order.items[i];
        for (unsigned k = 0; k < t->count; ++k) if (is_leaf(s,t->in[k].of)) release_copies(s,t->in[k].of);
        if (t->halved && !t->direct && !term_is_choice(t) && is_inside(t) && !stays_inside(s,t) && readers_allow(s,t,0)) { move_out(s,t,0); t->split = 1; }
    }
    note_host(s);
    if (s->p->cg->fragment) for (uint32_t i = 0; i < s->order.count; ++i) {
        Term *t = s->order.items[i];
        t->shadow = t->shadow || (!is_leaf(s,t) && t->width == 1 && t->base == BASE_FLOAT && !t->bytes && !t->secondary && spread_width(t) == 3);
    }
    for (uint32_t i = 0; i < s->order.count; ++i) follow_first(s,s->order.items[i]);
    if (!s->early) move_parts(s);
    for (uint32_t i = 0; i < s->order.count; ++i) find_through(s,s->order.items[i]);
    for (uint32_t i = 0; i < s->order.count; ++i) {
        uint32_t begin = s->out->count;
        emit_term(s,s->order.items[i]);
        if (begin < s->out->count) end_copies(s,i,begin);
        finish_part(s,s->order.items[i]);
        end_phantoms(s,i);
        if (s->order.items[i]->rooted) emit_root_copies(s,s->order.items[i],0,s->roots.count,0);
    }
    for (uint32_t i = 0; i < s->roots.count; ++i) emit_root_copies(s,s->roots.items[i].term,i,1,1);
    for (uint32_t i = 0; i < s->roots.count; ++i) if (s->roots.items[i].term->uniform) s->roots.items[i].term->web = s->roots.items[i].term->uniform;
    merge_copies(s);
}

/* The coordinate of a texel lies in neighbouring unified registers. */
/* The operation behind a coordinate computes its lanes in the order of the coordinate. */
static void turn_coordinate(Select *s, Use *u, unsigned width) {
    Term *t = u->of;
    int plain = t->width == width;
    if (is_register(s,t) || t->secondary || t->users.count != 1 || t->base != BASE_FLOAT || u->negative || u->absolute || has_constant(u,width) || only_uniforms(t)) return;
    if (t->kind == TERM_JOIN || t->kind == TERM_SAMPLE || t->kind == TERM_COPY || t->kind == TERM_ONE) return;
    for (unsigned l = 0; l < width; ++l) plain = plain && u->lane[l] == l;
    if (plain) return;
    Term *n = NEW(s->cg,Term);
    *n = *t;
    n->width = (uint8_t)width;
    n->live = (uint8_t)((1u<<width)-1);
    n->users.items = NULL;
    n->users.count = 0;
    if (t->width == 1 && t->kind != TERM_DOT && !t->narrow) n->widened = (uint8_t)width;
    if (t->kind != TERM_DOT && !term_is_scalar(t)) for (unsigned k = 0; k < t->count; ++k) n->in[k] = term_pick(t->in+k,u->lane,width);
    *u = plain_use(n);
}
static void settle_sample(Select *s, Term *t) {
    if (is_register(s,t) || t->kind != TERM_SAMPLE) return;
    for (unsigned k = 0; k < t->count; ++k) {
        Use *u = t->in+k;
        unsigned width = k ? 1 : t->lanes, low;
        if (!k) turn_coordinate(s,u,width);
        low = u->lane[0];
        int there = !u->negative && !u->absolute && !has_constant(u,width) && u->of->kind != TERM_LITERAL && u->of->base == BASE_FLOAT && u->of->kind != TERM_JOIN && !(low & 1);
        for (unsigned l = 1; l < width; ++l) there = there && u->lane[l] == low+l;
        if (!there && !(u->of->kind == TERM_JOIN && is_plain(u,width) && u->of->width == width)) {
            Term *y = NULL;
            for (uint32_t i = 0; i < s->levels.count && k && !y; ++i) if (equal_uses(s->levels.items[i]->in,u,1)) y = s->levels.items[i];
            if (!y) {
                y = copy_of(s,u,width);
                y->secondary = (uint8_t)only_uniforms(u->of);
                if (k) *PUSH(s->cg,s->levels) = y;
            }
            *u = plain_use(y);
        }
        u->unified = 1;
        if (!term_is_leaf(u->of)) u->of->stored = u->of->split = 1;
        if (u->of->kind == TERM_JOIN) for (unsigned l = 0; l < width; ++l) if (!term_is_leaf(u->of->in[l].of) && u->of->in[l].of->width == 1) u->of->in[l].of->sampled = 1;
    }
}

/* Terms of the secondary program that the main program reads. */
static void find_samples(Select *s, Term *t) { if (t->kind == TERM_SAMPLE && !t->secondary) s->samples = 1; }
static void find_early(Select *main, Select *early, Term *t) {
    if (t->viewed) { find_early(main,early,t->viewed); return; }
    if (term_is_leaf(t) || t->issued) return;
    t->issued = 1;
    *PUSH(main->cg,main->found) = t;
    if (term_is_widening(t)) {
        if (t->moves == 4 && t->in[0].of->secondary) find_early(main,early,t->in[0].of);
        return;
    }
    if (t->secondary) { add_root(early,t,early->tops.count,0); return; }
    if (main->samples) { /* in the order of evaluation */
        Term *kids[4];
        unsigned n = ordered_kids(main,t,kids);
        for (unsigned i = 0; i < n; ++i) find_early(main,early,kids[i]);
    }
    for (unsigned k = 0; k < t->count; ++k) find_early(main,early,t->in[k].of);
}

static void forget(Select *s, Term *t) {
    (void)s;
    t->issued = t->direct = t->rooted = t->packed = 0;
    t->at = 0;
}

/* Removes the copy of an equal half when no instruction reads both. */
static void share_halves(Program *p) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < p->early.count; ++i) {
        const Step *x = p->early.items+i;
        Web *w = x->web;
        int shared = x->op == MOP_MOVE && w && x->in[0].web == w && x->mask == 12 && !(x->term && x->term->spread);
        for (int change = 0; shared && change < 2; ++change) for (uint32_t k = 0; k < p->early.count+p->main.count; ++k) {
            Step *y = k < p->early.count ? p->early.items+k : p->main.items+k-p->early.count;
            for (unsigned m = 0; y != x && m < 3; ++m) if (y->in[m].used && y->in[m].web == w) {
                unsigned read = 0;
                for (unsigned l = 0; l < 4; ++l) if (y->in[m].lane[l] <= LANE_W) read |= 1u<<y->in[m].lane[l];
                if (read & 3 && read & 12) shared = 0;
                if (!change || !(read & 12)) continue;
                for (unsigned l = 0; l < 4; ++l) if (y->in[m].lane[l] <= LANE_W) y->in[m].lane[l] -= 2;
                for (unsigned l = 0; l < 3; ++l) if (y->in[m].behind[l] <= LANE_W) y->in[m].behind[l] = LANE_0;
            }
        }
        if (shared) w->words = 2;
        else p->early.items[n++] = *x;
    }
    p->early.count = n;
}

/* Texels take their registers in the order in which the program reads them, float ones first. */
static void number_query(Select *s, const Term *t, unsigned *n) {
    for (uint32_t i = 0; i < s->p->queries.count; ++i) {
        Query *q = s->p->queries.items+i;
        if (q->term == t && !q->number) q->number = (uint16_t)++*n;
    }
}
/* The operands of t in their final order. Of two leaves the one that no other operand shifts comes first. */
static Term *ordered_copy(Select *s, const Term *t) {
    Term *x = NEW(s->cg,Term);
    *x = *t;
    if (t->reversed && !(is_leaf(s,t->in[0].of) && is_leaf(s,t->in[1].of))) { x->in[0] = t->in[1]; x->in[1] = t->in[0]; return x; }
    if (t->extended) {
        if (t->reversed) { x->in[0] = t->in[1]; x->in[1] = t->in[0]; }
        return x;
    }
    order_operands(s,x);
    if (x->count < 2 || x->kind == TERM_JOIN || !is_leaf(s,x->in[0].of) || !is_leaf(s,x->in[1].of)) return x;
    Use a = x->in[0];
    if (a.negative || a.absolute ? !x->in[1].negative : !fits(cg_second_swizzles,&a,(1u<<term_reads(x))-1)) { x->in[0] = x->in[1]; x->in[1] = a; }
    return x;
}
/* A one in the last lane is a selector, and other constants lie in one literal. */
static void settle_constants(Select *s, Term *t) {
    uint32_t bits[4];
    unsigned n = t->width;
    if (!is_matrix_operand(t)) return;
    while (n > 0 && t->in[n-1].of->kind == TERM_LITERAL && !t->in[n-1].negative && !t->in[n-1].absolute) --n;
    if (n == t->width || !n) return;
    for (unsigned l = n; l < t->width; ++l) bits[l-n] = t->in[l].of->bits[t->in[l].lane[0]];
    if (n == 3 && bits[0] == 0x3f800000u) {
        t->width = t->count = 3;
        t->live = 7;
        for (uint32_t i = 0; i < t->users.count; ++i) for (unsigned k = 0; k < 2; ++k)
            if (t->users.items[i]->in[k].of == t) t->users.items[i]->in[k].lane[3] = LANE_1;
        return;
    }
    if (t->width-n < 2) return;
    Term *literal = term_constants(s->p,BASE_FLOAT,bits,t->width-n);
    for (unsigned l = n; l < t->width; ++l) { t->in[l].of = literal; t->in[l].lane[0] = (uint8_t)(l-n); }
}
/* A mad of a vertex program reads no other constant than a one in the last lane. Operands with others are multiplied by one. */
static void fill_operands(Select *s, Term *t) {
    if (is_leaf(s,t) || t->kind != TERM_MAD || t->width < 2 || t->half) return;
    for (unsigned k = 0; k < 3; ++k) {
        Use *u = t->in+k, x = *u;
        if (u->of->kind == TERM_LITERAL || !has_constant(u,t->width) || (t->width == 4 && listed("xyz1",u,4))) continue;
        x.negative = x.absolute = 0;
        Term *y = copy_of(s,&x,t->width);
        y->in[0].unified = 0;
        y->secondary = (uint8_t)only_uniforms(u->of);
        *u = (Use){y,{0,1,2,3},u->negative,u->absolute,0,0,0,0,NULL,0};
    }
}
/* Neighbouring negated lanes of one register are negated together before they are joined with other values. */
/* The first value of a joined vector takes the hardware constants with it when both halves have some of its lanes. */
/* When one of the constants of a joined vector has no selector, all of them are read from the pool: up to two values lie
 * together in the order of the lanes, of three the half that is constant does. */
static void pool_constants(Select *s, Term *t) {
    uint32_t bits[4];
    unsigned count = 0, literals = 0, plain = 0;
    uint8_t at[4];
    if (t->kind != TERM_JOIN || is_leaf(s,t) || t->rooted || t->half || t->base != BASE_FLOAT || t->width < 3 || only_uniforms(t) || is_matrix_operand(t)) return;
    for (unsigned l = 0; l < t->width; ++l) {
        const Use *u = t->in+l;
        if (u->of->kind != TERM_LITERAL) continue;
        if (u->negative || u->absolute) return;
        uint32_t value = u->of->bits[u->lane[0]];
        literals |= 1u<<l;
        plain |= cg_constant_lane(value) < 0;
        at[l] = 0;
        while (at[l] < count && bits[at[l]] != value) ++at[l];
        if (at[l] == count) bits[count++] = value;
    }
    if (!plain) return;
    t->pooled = 1;
    if (count == 2) {
        Term *literal = term_constants(s->p,BASE_FLOAT,bits,2);
        for (unsigned l = 0; l < t->width; ++l) if (literals>>l & 1) { t->in[l].of = literal; t->in[l].lane[0] = at[l]; }
    } else if (count == 3) for (unsigned l = 0; l < 4; l += 2) {
        if ((literals>>l & 3) != 3) continue;
        uint32_t half[2] = {bits[at[l]],bits[at[l+1]]};
        Term *literal = term_constants(s->p,BASE_FLOAT,half,2);
        for (unsigned k = 0; k < 2; ++k) { t->in[l+k].of = literal; t->in[l+k].lane[0] = (uint8_t)k; }
    }
}
static void join_constants(Select *s, Term *t) {
    if (is_leaf(s,t) || t->kind == TERM_JOIN || t->half) return;
    for (unsigned k = 0; k < t->count; ++k) {
        Term *join = t->in[k].of;
        unsigned first = 0, group = 0, constants = 0;
        if (join->kind != TERM_JOIN || join->pooled || join->width < 3 || is_leaf(s,join) || only_uniforms(join) || !is_plain(t->in+k,join->width) || term_reads(t) != join->width) continue;
        while (first+1u < join->width && join->in[first].of->kind == TERM_LITERAL) ++first;
        const Use *u = join->in+first;
        if (!is_leaf(s,u->of) || u->of->base != BASE_FLOAT || u->negative || u->absolute) continue;
        Use v = {0};
        v.of = u->of;
        for (unsigned l = 0; l < join->width; ++l) {
            const Use *x = join->in+l;
            int constant = x->of->kind == TERM_LITERAL && !x->negative && !x->absolute ? cg_constant_lane(x->of->bits[x->lane[0]]) : -1;
            if (constant >= 0) { constants |= 1u<<l; v.lane[l] = (uint8_t)constant; }
            else if (x->of == u->of && !x->negative && !x->absolute) v.lane[l] = x->lane[0];
            else continue;
            group |= 1u<<l;
        }
        if (!constants || (first && constants & (constants-1)) || (group != 3 && (group != 7 || join->width == 3))) continue;
        Term *y = copy_of(s,&v,group == 7 ? 3 : 2);
        Ref lanes[4];
        y->in[0].unified = 0;
        y->secondary = (uint8_t)only_uniforms(u->of);
        for (unsigned l = 0; l < join->width; ++l) lanes[l] = group>>l & 1 ? (Ref){y,(uint8_t)l,0,0,0} : (Ref){join->in[l].of,join->in[l].lane[0],join->in[l].negative,join->in[l].absolute,0};
        int negative = t->in[k].negative, absolute = t->in[k].absolute;
        t->in[k] = term_use(s->p,lanes,join->width);
        t->in[k].of->inside = group == 7;
        t->in[k].negative = (uint8_t)negative;
        t->in[k].absolute = (uint8_t)absolute;
    }
}
/* Of two operands with a sign the second one is copied, a uniform by the secondary program. */
static void settle_signs(Select *s, Term *t) {
    Use *u = t->in+1;
    if (is_register(s,t) || t->secondary || !term_is_pair(t) || !t->in[0].negative || !u->negative || !only_uniforms(u->of) || u->of->kind == TERM_LITERAL || has_constant(u,t->width)) return;
    Term *y = copy_of(s,u,t->width);
    y->in[0].unified = 0;
    y->secondary = y->apart = 1;
    *u = plain_use(y);
}
static void join_signs(Select *s, Term *t) {
    if (is_leaf(s,t) || t->kind == TERM_JOIN || t->half) return;
    for (unsigned k = 0; k < t->count; ++k) {
        Term *join = t->in[k].of;
        Ref lanes[4];
        unsigned done = 0;
        if (join->kind != TERM_JOIN || is_leaf(s,join) || only_uniforms(join) || !is_plain(t->in+k,join->width) || term_reads(t) != join->width) continue;
        for (unsigned l = 0; l < join->width; ++l) lanes[l] = (Ref){join->in[l].of,join->in[l].lane[0],join->in[l].negative,join->in[l].absolute,0};
        for (unsigned l = 0, n; l < join->width; l += n) {
            n = 1;
            if (!lanes[l].negative || lanes[l].of->kind == TERM_LITERAL || !is_leaf(s,lanes[l].of)) continue;
            while (l+n < join->width && lanes[l+n].of == lanes[l].of && lanes[l+n].negative && lanes[l+n].absolute == lanes[l].absolute) ++n;
            Use u = term_use(s->p,lanes+l,n);
            Term *y = copy_of(s,&u,n);
            y->in[0].unified = 0;
            for (unsigned i = 0; i < n; ++i) lanes[l+i] = (Ref){y,(uint8_t)i,0,0,0};
            ++done;
        }
        if (!done) continue;
        int negative = t->in[k].negative, absolute = t->in[k].absolute;
        t->in[k] = term_use(s->p,lanes,join->width);
        t->in[k].of->pooled = join->pooled;
        t->in[k].negative = (uint8_t)negative;
        t->in[k].absolute = (uint8_t)absolute;
    }
}
/* Uniforms are swizzled in the secondary program when the operation cannot do it. */
static void settle_swizzles(Select *s, Term *t) {
    if (t->kind != TERM_MAD || t->width != 4 || t->secondary || !(t->color || t->half)) return;
    Term *x = ordered_copy(s,t);
    x->half = 1;
    for (unsigned k = 0; k < 3; ++k) {
        const Use *u = x->in+k;
        if (u->of->kind != TERM_UNIFORM || u->of->base != BASE_FLOAT || !loads_swizzled(x,k) || fits("xyxy",u,15)) continue;
        Use plain = *u;
        plain.negative = plain.absolute = 0;
        Term *copy = copy_of(s,&plain,4);
        copy->secondary = 1;
        for (unsigned j = 0; j < 3; ++j) if (t->in[j].of == u->of && equal_uses(t->in+j,u,4)) {
            t->in[j].of = copy;
            for (unsigned l = 0; l < 4; ++l) t->in[j].lane[l] = (uint8_t)l;
        }
    }
}
/* Texels that become floats: leaves before computed operands. */
static int holds_choice(const Select *s, const Term *t, unsigned depth) {
    if (is_register(s,t) || t->viewed || !depth) return 0;
    if (term_is_choice(t)) return 1;
    for (unsigned k = 0; k < t->count; ++k) if (holds_choice(s,t->in[k].of,depth-1)) return 1;
    return 0;
}
static void visit_halves(Select *s, Term *t, unsigned *n);
static int has_several_users(const Term *t);
static unsigned need_of(Select *s, const Term *t, const Term *user);
static int is_below(const Select *s, const Term *t, const Term *x, unsigned depth) {
    if (t == x) return 1;
    if (term_is_leaf(t) || !depth) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (is_below(s,seen(t->in[k].of),x,depth-1)) return 1;
    return 0;
}
/* Halves with several users in the order of the source, those of one value or all. */
static void number_where(Select *s, const Term *t, int shared, unsigned base, unsigned *n) {
    const Program *p = s->p;
    for (;;) {
        const Term *next = NULL;
        for (uint32_t i = 0; i < p->queries.count; ++i) {
            const Query *q = p->queries.items+i;
            if (!q->number && q->term->base == base && (!shared || has_several_users(q->term)) && (!t || is_below(s,t,q->term,16)) && (!next || q->term->place < next->place)) next = q->term;
        }
        if (!next) return;
        number_query(s,next,n);
    }
}
static void number_shared(Select *s, const Term *t, unsigned *n) { number_where(s,t,1,BASE_HALF,n); }
/* The values of a selection by one lane keep their order. */
static void number_below(Select *s, const Term *t, unsigned base, unsigned *n) { number_where(s,t,0,base,n); }
static void visit_floats(Select *s, Term *t, unsigned *n) {
    if (t->kind == TERM_QUERY && t->base == BASE_FLOAT) number_query(s,t,n);
    if (t->viewed) { visit_floats(s,t->viewed,n); return; }
    if (is_register(s,t) || t->label == VISITED) return;
    t->label = VISITED;
    const Term *x = ordered_copy(s,t);
    if (t->base == BASE_FLOAT && t->kind != TERM_JOIN && !term_is_choice(t)) for (unsigned k = 0; k < x->count; ++k) { /* selections come first */
        Term *y = x->in[k].of;
        if (term_is_choice(y) && y->half && !is_register(s,y)) { number_shared(s,y,n); visit_halves(s,y,n); }
        else if (holds_choice(s,y,8)) visit_floats(s,y,n);
    }
    if (t->masked) {
        visit_floats(s,t->in[0].of,n);
        number_below(s,t,BASE_FLOAT,n);
    }
    for (unsigned k = 0; k < 2 && x->kind == TERM_MAD && is_texel(x->in[2].of); ++k) /* a texel that a factor is computed from comes before the other factor */
        if (!is_leaf(s,x->in[k].of) && is_leaf(s,x->in[2].of) && is_below(s,x->in[k].of,x->in[2].of,8)) visit_floats(s,x->in[2].of,n);
    for (unsigned turn = 0; turn < 4; ++turn) for (unsigned k = 0; k < x->count; ++k) {
        Term *y = x->in[t->kind == TERM_JOIN ? x->count-1-k : k].of;
        int row = t->kind != TERM_JOIN && t->kind != TERM_PACK && !is_wide_map(y) && (y->kind == TERM_JOIN || (is_leaf(s,y) && y->kind != TERM_LITERAL && has_constant(x->in+k,t->width))), behind = 0;
        for (unsigned j = 0; j < x->count && row; ++j) /* a row comes behind what needs more registers */
            behind = behind || (j != k && !is_leaf(s,x->in[j].of) && (y->kind == TERM_JOIN || !has_constant(x->in+j,t->width)) && need_of(s,x->in[j].of,t) > (is_leaf(s,y) ? 1u : need_of(s,y,t)));
        if (term_is_choice(y) && y->half && !is_register(s,y)) continue; /* with the halves */
        if ((behind ? 3u : t->kind == TERM_JOIN || is_wide_map(y) ? 0u : is_leaf(s,y) ? 1u : 2u) == turn) visit_floats(s,y,n);
    }
}
/* What only one value of a selection needs is not shared with the rest. */
static void note_branch(Select *s, Term *t) {
    if (is_register(s,t) || is_leaf(s,t) || t->branch) return;
    t->branch = 1;
    for (unsigned k = 0; k < t->count; ++k) note_branch(s,t->in[k].of);
}
static void note_branches(Select *s, Term *t) {
    if (!term_is_choice(t) || is_register(s,t)) return;
    for (unsigned k = 1; k < 3; ++k) if (!t->in[k].of->moves) note_branch(s,t->in[k].of);
}
static int is_moved_half(const Term *t) { return t->kind == TERM_COPY && t->base == BASE_HALF && (t->moves == 1 || t->moves == 2); }
/* Whether a selection reads another lane of t than the first, which counts as a value of its own. */
static int is_view(const Term *y, const Term *t) {
    if (y->branch || is_moved_half(y)) return 1;
    if (!term_is_choice(y) || y->width > 1) return 0;
    for (unsigned k = 0; k < 3; ++k) if (y->in[k].of == t && !y->in[k].lane[0]) return 0;
    return 1;
}
static unsigned direct_users(const Term *t) {
    unsigned n = 0;
    for (uint32_t i = 0; i < t->users.count; ++i) n += !is_view(t->users.items[i],t);
    return n;
}
/* The registers that t needs when every texel and varying takes one (Sethi and Ullman). */
static unsigned need_of(Select *s, const Term *t, const Term *user) {
    unsigned list[4], n = 0, most = 0;
    if (t->kind == TERM_LITERAL || t->kind == TERM_UNIFORM || t->secondary) return 0;
    if (is_leaf(s,t)) return is_view(user,t) || direct_users(t) < 2;
    if (is_moved_half(t)) return t->users.count < 2;
    for (unsigned k = 0; k < t->count; ++k) {
        unsigned j = 0, need;
        if (term_is_choice(t)) {
            Ref x = origin_of(t->in+k);
            for (; j < k; ++j) { Ref y = origin_of(t->in+j); if (x.of == y.of && x.lane == y.lane) break; }
        } else while (j < k && t->in[j].of != t->in[k].of) ++j;
        if (j < k) continue;
        need = need_of(s,t->in[k].of,t);
        for (j = n++; j > 0 && list[j-1] < need; --j) list[j] = list[j-1];
        list[j] = need;
    }
    for (unsigned k = 0; k < n; ++k) if (list[k] && list[k]+k > most) most = list[k]+k;
    return most;
}
/* Texels that stay halves: the operand that needs more registers first. */
static void visit_halves(Select *s, Term *t, unsigned *n) {
    if (t->kind == TERM_QUERY) number_query(s,t,n);
    if (t->viewed) { visit_halves(s,t->viewed,n); return; }
    if (is_register(s,t) || t->label == VISITED) return;
    t->label = VISITED;
    const Term *x = ordered_copy(s,t);
    unsigned need[4], done = 0;
    if (t->kind == TERM_GUARD) { /* the operation comes before a texel that it replaces, but not when both values are returned */
        int first = t->returned || t->in[1].of->kind != TERM_COPY;
        visit_halves(s,t->in[0].of,n);
        visit_halves(s,t->in[first ? 1 : 2].of,n);
        visit_halves(s,t->in[first ? 2 : 1].of,n);
        return;
    }
    if (t->kind == TERM_JOIN) {
        for (unsigned k = t->count; k-- > 0;) visit_halves(s,t->in[k].of,n);
        return;
    }
    if (t->masked) {
        if (!t->in[0].of->viewed) number_below(s,t->in[0].of,BASE_HALF,n);
        visit_halves(s,t->in[0].of,n);
        for (unsigned k = 1; k < 3 && t->body; ++k) number_below(s,t->in[k].of,BASE_HALF,n); /* the value of the statement first */
        number_below(s,t,BASE_HALF,n);
    }
    for (unsigned k = 0; k < x->count; ++k) need[k] = need_of(s,x->in[k].of,t);
    for (unsigned i = 0; i < x->count; ++i) {
        unsigned best = x->count;
        for (unsigned k = 0; k < x->count; ++k) if (!(done>>k & 1) && (best == x->count || need[k] > need[best])) best = k;
        done |= 1u<<best;
        visit_halves(s,x->in[best].of,n);
    }
}
/* A product counts together with the only sum that takes it. */
static int has_several_users(const Term *t) {
    const Term *first = NULL;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if (is_moved_half(y) && y->users.count > 1) return 1;
        if (is_view(y,t)) continue;
        if (y->kind == TERM_MUL && y->users.count == 1 && y->users.items[0]->kind == TERM_ADD) y = y->users.items[0];
        if (first && y != first) return 1;
        first = y;
    }
    return 0;
}
/* Where texels are read when selections are blocks of their own: outside, by the condition, or as they are by an arm. */
enum { READ_OUTSIDE, READ_JUDGED, READ_CHOSEN };
static int in_place(const Use *u, unsigned width) {
    for (unsigned l = 0; l < width; ++l) if (u->lane[l] != l) return 0;
    return !u->negative && !u->absolute;
}
static void note_texels(Select *s, Term *t, unsigned where, uint16_t *n) {
    const Program *p = s->p;
    if (t->label == VISITED) return;
    t->label = VISITED;
    if (is_register(s,t)) return;
    int block = is_bounded(s,t) || (term_is_choice(t) && t->width == 1 && (is_near_lane(t,1) || is_near_lane(t,2)));
    for (unsigned k = 0; k < t->count; ++k) {
        const Use *u = t->in+k;
        unsigned here = !block || where != READ_OUTSIDE ? where : k ? READ_OUTSIDE : READ_JUDGED;
        if (is_leaf(s,u->of)) {
            if (block && k && in_place(u,t->width)) here = READ_CHOSEN;
            for (uint32_t i = 0; i < p->queries.count; ++i) {
                Query *q = p->queries.items+i;
                if (q->term != u->of) continue;
                if (here == READ_JUDGED && !q->judged) q->judged = ++*n;
                q->chosen = q->chosen || here == READ_CHOSEN;
                ++q->uses;
            }
        } else note_texels(s,u->of,here,n);
    }
}
static unsigned texel_rank(const Query *q) { return q->chosen && q->uses > 1 ? 0 : q->judged ? 1 : q->chosen ? 3 : 2; }
static void number_beside_blocks(Select *s, unsigned *n) {
    Program *p = s->p;
    uint16_t judged = 0;
    for (uint32_t i = s->tops.count; i-- > 0;) if (s->tops.items[i]->kind != TERM_TEST) note_texels(s,s->tops.items[i],READ_OUTSIDE,&judged);
    walk(s,forget_users);
    count_users(s);
    for (;;) {
        const Query *next = NULL;
        for (uint32_t i = 0; i < p->queries.count; ++i) {
            const Query *q = p->queries.items+i;
            if (q->number || !q->uses || q->term->base != BASE_FLOAT) continue;
            unsigned a = texel_rank(q), b = next ? texel_rank(next) : 4;
            if (a < b || (a == b && (a == 1 ? q->judged < next->judged : q->term->place < next->term->place))) next = q;
        }
        if (!next) return;
        number_query(s,next->term,n);
    }
}
static void number_queries(Select *s) {
    unsigned n = 0;
    Program *p = s->p;
    count_users(s);
    walk(s,note_branches);
    for (unsigned k = 0; k < p->discards; ++k) for (uint32_t i = s->tops.count; i-- > 0;) { /* what discards read comes first */
        Term *t = s->tops.items[i];
        if (t->kind == TERM_TEST && p->tests.items[t->place].statement == k) visit_floats(s,t,&n);
    }
    if (s->bounded || s->blocks || s->near) number_beside_blocks(s,&n);
    for (uint32_t i = s->tops.count; i-- > 0;) visit_floats(s,s->tops.items[i],&n);
    count_users(s);
    walk(s,note_branches);
    if (s->tail) number_query(s,s->tail,&n);
    number_shared(s,NULL,&n);
    for (uint32_t i = s->tops.count; i-- > 0;) visit_halves(s,s->tops.items[i],&n);
    for (uint32_t i = 0; i < p->queries.count; ++i) if (!p->queries.items[i].number) p->queries.items[i].number = (uint16_t)++n; /* a texel that is the color */
    for (uint32_t i = 1; i < p->queries.count; ++i) for (uint32_t k = i; k > 0 && p->queries.items[k].number < p->queries.items[k-1].number; --k) {
        Query q = p->queries.items[k];
        p->queries.items[k] = p->queries.items[k-1];
        p->queries.items[k-1] = q;
    }
    walk(s,forget_users);
}

/* The fragment survives when the first operand has this relation to the second one. */
static void add_test(Select *s, const Result *a, const Result *b) {
    const Test *x = s->p->tests.items+a->test-1;
    Term *t = NEW(s->cg,Term);
    t->kind = TERM_TEST;
    t->base = BASE_BOOL;
    t->width = t->live = 1;
    t->count = 2;
    t->place = a->test-1u;
    t->relation = x->relation;
    t->when = x->when;
    t->kills = x->last;
    for (unsigned k = 0; k < 2; ++k) {
        const Ref *r = (k ? b : a)->lane;
        t->in[k] = (Use){r->of,{r->lane},r->negative,r->absolute,0,0,0,0,NULL,0};
    }
    add_root(s,t,0xffff,0);
}
static int is_zero(const Use *u) { return u->of->kind == TERM_LITERAL && !(u->of->bits[u->lane[0]]<<1); }
/* A lane that only the first operand of a test can name. */
static int is_odd(const Select *s, const Use *u) { return is_leaf(s,u->of) && u->of->kind != TERM_LITERAL && u->of->width > 1 && (u->lane[0] & 1 || (u->lane[0] && holds_half(s,u->of))); }
/* A lane of a texel is moved to the front of its register first, so a sum has it as second operand. */
static void note_tested(Select *s, Term *t) { (void)s; t->tested = 1; }
static int is_late_lane(const Select *s, const Use *u) { return is_texel(u->of) && !holds_half(s,u->of) && u->lane[0]; }
/* One lane in front of a register, for an instruction whose operands have to lie in the same place. */
/* Moves a lane of a half vector to the first word of a register, the word as it is or the lane to both of its lanes. */
static Use moved_half(Select *s, const Use *u, int word) {
    Use pair = *u;
    unsigned width = word ? 2 : 1;
    pair.lane[0] = (uint8_t)(word ? u->lane[0] & 2 : u->lane[0]);
    pair.lane[1] = (uint8_t)(word ? pair.lane[0]+1 : u->lane[0]);
    Term *y = NULL;
    for (uint32_t i = 0; i < s->moved.count && !y; ++i) {
        const Use *x = s->moved.items[i]->in;
        if (s->moved.items[i]->width == width && x->of == u->of && x->lane[0] == pair.lane[0] && x->lane[1] == pair.lane[1]) y = s->moved.items[i];
    }
    if (!y) {
        y = copy_of(s,&pair,width);
        y->base = BASE_HALF;
        y->half = y->formed = 1;
        y->moves = word ? 2 : 1;
        y->in[0].unified = 1;
        *PUSH(s->cg,s->moved) = y;
    }
    Use out = plain_use(y);
    out.lane[0] = word ? u->lane[0] & 1 : 0;
    return out;
}
/* A lane of a half vector that lies in a register. */
static int is_half_lane(const Select *s, const Use *u) { return is_leaf(s,u->of) && !only_uniforms(u->of) && holds_half(s,u->of) && !u->negative && !u->absolute; }
/* The condition of a selection of halves is the first lane, and both values are read from the same lane of a word. */
static void settle_halves(Select *s, Term *t) {
    int odd = 1, loose[3] = {0};
    for (unsigned k = 1; k < 3; ++k) loose[k] = t->in[k].of->kind == TERM_LITERAL && !is_pooled_beside(s,t,3-k);
    if (is_half_lane(s,t->in) && t->in[0].lane[0]) t->in[0] = moved_half(s,t->in,!(t->in[0].lane[0] & 1));
    for (unsigned k = 1; k < 3; ++k) if (!loose[k] && !(is_half_lane(s,t->in+k) && t->in[k].lane[0] & 1)) odd = 0;
    for (unsigned k = 1; k < 3; ++k) {
        Use *u = t->in+k;
        if (!is_half_lane(s,u) || (u->lane[0] < 2 && (u->lane[0] & 1u) == (unsigned)odd)) continue;
        *u = moved_half(s,u,(u->lane[0] & 1u) == (unsigned)odd);
    }
}
/* A half value that is not one of the compared ones becomes a float for the operation that reads it. */
static void widen_choice(Select *s, Term *t) {
    if (t->base != BASE_FLOAT || is_register(s,t)) return;
    for (unsigned k = 0; k < t->count; ++k) {
        Term *x = t->in[k].of;
        if (!(term_is_choice(x) || x->kind == TERM_GUARD) || x->base != BASE_HALF || only_uniforms(x) || (x->kind == TERM_GUARD ? t->kind == TERM_COPY || is_guarded(t) : x->width > 1 ? !is_masked(s,x) || t->kind == TERM_COPY || t->kind == TERM_JOIN || term_is_choice(t) : is_compared(x,1) && is_compared(x,2))) continue;
        Use u = plain_use(x);
        Term *y = copy_of(s,&u,x->width);
        y->base = BASE_FLOAT;
        y->formed = 1;
        y->moves = 4;
        t->in[k].of = y;
    }
}
static Use moved_lane(Select *s, const Use *u, int uniform) {
    for (uint32_t i = 0; i < s->moved.count; ++i) {
        Term *x = s->moved.items[i];
        if (x->in[0].of == u->of && x->in[0].lane[0] == u->lane[0] && x->in[0].negative == u->negative && x->in[0].absolute == u->absolute) return plain_use(x);
    }
    Term *y = copy_of(s,u,1);
    *PUSH(s->cg,s->moved) = y;
    y->moves = is_texel(u->of) || (is_uniform(u->of) && !(uniform && u->of->kind == TERM_UNIFORM && u->of->width > 1)) ? 2 : 1;
    y->secondary = (uint8_t)uniform;
    if (s->p->cg->fragment && is_moved(y)) y->in[0].unified = 0;
    return plain_use(y);
}
/* A value of a selection that is one lane. */
static int is_spread_arm(const Select *s, const Use *u, unsigned width) { return is_even(u,width) && (is_leaf(s,u->of) || u->of->width == 1); }
/* A constant that all lanes of an instruction can name. */
static int is_half_constant(uint32_t bits) {
    const uint32_t all[4] = {bits,bits,bits,bits};
    return is_half_slot(all,4);
}
static int is_plain_constant(uint32_t bits, unsigned width) { return width == 3 ? !bits : is_hardware_constant(bits); }
/* The value that a selection tests is a difference with the literal, and its values have no signs. */
static int is_below(const Select *s, const Term *t, const Term *x, unsigned depth);
/* Whether a value of the selection t is loaded, so that its condition reads the copy. */
static int is_loaded_arm(const Select *s, const Term *t, const Term *x) {
    if (t->width == 1) return 0;
    if (x->kind != TERM_INPUT || holds_half(s,x)) return 0;
    for (unsigned k = 1; k < 3; ++k) if (t->in[k].of == x && in_order(t->in+k,t->width)) return 1;
    return 0;
}
/* One uniform lane decides: the secondary program compares it in all lanes. */
static void use_floats(const Select *s, Term *t) {
    if (is_leaf(s,t) || t->base != BASE_HALF || t->formed) return;
    t->base = BASE_FLOAT;
    for (unsigned k = 0; k < t->count; ++k) use_floats(s,t->in[k].of);
}
/* A comparison of texels that are fetched as floats is one of floats. Beside a half they are loaded. */
static void fit_mask(Select *s, Term *t) {
    unsigned halves = 0, floats = 0;
    if (t->base != BASE_HALF || t->formed) return;
    for (unsigned k = 0; k < 2; ++k) {
        const Term *x = t->in[k].of;
        if (x->kind != TERM_LITERAL) *(is_all_half(s,x) ? &halves : &floats) += 1;
    }
    if (!floats) return;
    for (unsigned k = 0; k < 2; ++k) {
        Use *u = t->in+k;
        Term *y;
        if (halves) {
            if (!is_texel(u->of) || !is_leaf(s,u->of) || u->of->base != BASE_FLOAT) continue;
            y = copy_of(s,u,1);
            y->base = BASE_FLOAT;
            y->moves = 1;
            y->in[0].unified = 1;
        } else if (u->of->kind == TERM_LITERAL && !is_zero(u)) { /* the secondary program converts it */
            y = copy_of(s,u,1);
            y->base = BASE_FLOAT;
            y->secondary = y->formed = 1;
            *PUSH(s->cg,s->widened) = y;
        } else {
            use_floats(s,u->of);
            continue;
        }
        *u = plain_use(y);
    }
    if (!halves) t->base = BASE_FLOAT;
}
static void settle_uniform_mask(Select *s, Term *t, const Term *y) {
    Use *a = t->in, *b = t->in+1;
    if (t->width > 1) return;
    if (b->of->kind == TERM_LITERAL && !y->half) { /* it does not share its register with the values */
        Term *own = NEW(s->cg,Term);
        *own = *b->of;
        own->bits[0] = b->of->bits[b->lane[0]];
        own->width = own->live = 1;
        *b = plain_use(own);
    }
    for (unsigned l = 1; l < 4; ++l) { a->lane[l] = a->lane[0]; b->lane[l] = b->lane[0]; }
    Term *x = copy_of(s,a,y->width);
    x->moves = 1;
    x->secondary = x->formed = 1;
    *a = plain_use(x);
    if (y->half || (is_leaf(s,b->of) && b->of->kind != TERM_LITERAL && b->lane[0])) {
        x = copy_of(s,b,1);
        x->moves = 1;
        x->secondary = x->formed = 1;
        if (b->of->kind == TERM_LITERAL && is_hardware_constant(b->of->bits[b->lane[0]])) x->constant = CONSTANT_BANK;
        *b = plain_use(x);
        memset(b->lane,0,4);
    }
    t->width = y->width;
    t->live = (uint8_t)((1u<<t->width)-1);
    t->mask_lane = 1;
    t->secondary = 1;
    if (y->half) { t->base = BASE_HALF; t->half = t->formed = 1; }
    else t->whole = 1;
}
/* The operands of a mask lie in the same lane, or the second one is read from lane X. */
static void settle_mask(Select *s, Term *t, const Term *y) {
    Use *a = t->in, *b = t->in+1;
    if (t->mask_lane) return;
    fit_mask(s,t);
    choose_format(s,t);
    for (unsigned k = 0; k < 2; ++k) if (t->in[k].absolute) t->in[k] = plain_use(copy_of(s,t->in+k,1));
    int half = is_half(t);
    if (is_leaf(s,a->of) && a->lane[0]) {
        if (half ? a->lane[0] > 1 : is_texel(a->of)) *a = half ? moved_half(s,a,1) : moved_lane(s,a,0);
    }
    unsigned lane = a->lane[0];
    if (b->negative) { t->compared = TEST_ADD; b->negative = 0; }
    if (is_leaf(s,b->of) && b->of->kind != TERM_LITERAL && b->lane[0]) {
        int loaded = is_loaded_arm(s,y,b->of);
        if (half && b->lane[0] > 1) *b = moved_half(s,b,1);
        if (half || loaded) { if (b->lane[0] && b->lane[0] != lane) *b = half ? moved_half(s,b,0) : moved_lane(s,b,only_uniforms(b->of)); }
        else if (b->lane[0] == LANE_W && lane == LANE_W) { /* loaded into the same lane */
            Use u = *b;
            memset(u.lane,LANE_W,4);
            Term *x = copy_of(s,&u,4);
            x->moves = 1;
            x->live = 8;
            *b = plain_use(x);
            b->lane[0] = LANE_W;
        } else if (b->lane[0] & 1 && lane != LANE_Y) *b = moved_lane(s,b,only_uniforms(b->of));
    }
    for (unsigned k = 0; k < 2; ++k) {
        Term *x = t->in[k].of;
        if (x->kind == TERM_INPUT) leaf_web(s,x)->even = 1;
        if (is_leaf(s,x) && x->kind != TERM_LITERAL) t->in[k].unified = (uint8_t)(!is_loaded_arm(s,y,x) && (half || !s->p->cg->fragment || x->kind != TERM_INPUT));
        else if (x->moves && x->in[0].of->kind == TERM_INPUT && is_loaded_arm(s,y,x->in[0].of)) x->in[0].unified = 0;
    }
    t->mask_lane = (uint8_t)(lane+1);
}
/* Whether t is read by the selection y and otherwise only by what it tests. */
static int is_only_compared(const Select *s, const Term *t, const Term *y) {
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *x = t->users.items[i];
        if (x->kind == TERM_COPY && x->base == BASE_HALF && x->width == 1 && t->base == BASE_FLOAT) continue; /* converted before the selection */
        while (x != y && !is_leaf(s,x) && x->width == 1 && x->users.count == 1) x = x->users.items[0];
        if (x != y) return 0;
    }
    return 1;
}
/* One lane decides for all of a vector. */
/* The condition of a selection of one lane is a byte, and the comparison reads whole registers. */
static void settle_byte(Select *s, Term *t) {
    Use *c = t->in;
    Term *y = c->of;
    int uniform = only_uniforms(y);
    if (y->mask_lane) return;
    fit_mask(s,y);
    choose_format(s,y);
    int half = is_half(y);
    if (half && uniform) cg_fail(s->cg,NULL,"this selection is not supported");
    for (unsigned k = 0; k < 2; ++k) if (y->in[k].absolute) y->in[k] = plain_use(copy_of(s,y->in+k,1));
    if (y->in[1].negative) { y->compared = TEST_ADD; y->in[1].negative = 0; }
    for (unsigned k = 0; k < 2; ++k) {
        Use *u = y->in+k;
        if (!is_leaf(s,u->of) || u->of->kind == TERM_LITERAL) continue;
        if (half) {
            if (u->lane[0]) *u = moved_half(s,u,!(u->lane[0] & 1));
            if (u->lane[0]) *u = moved_half(s,u,0);
            u->unified = 1;
            continue;
        }
        if (u->lane[0] & 1) {
            unsigned negative = u->negative;
            u->negative = 0;
            *u = moved_lane(s,u,only_uniforms(u->of));
            u->negative = (uint8_t)negative;
            continue;
        }
        if (u->of->kind == TERM_INPUT) leaf_web(s,u->of)->even = 1;
        u->unified = uniform || u->lane[0] != LANE_X || !s->p->cg->fragment;
    }
    Use *a = y->in, *b = y->in+1;
    if (uniform && !half && is_leaf(s,a->of) && a->of->kind != TERM_LITERAL && a->lane[0] == LANE_Z && !(is_leaf(s,b->of) && b->of->kind != TERM_LITERAL && b->lane[0] == LANE_Z)) { /* lane X comes first */
        Use x = *a;
        *a = *b;
        *b = x;
        if (y->compared != TEST_ADD) a->negative = !a->negative; /* a > b is -b+a > 0, and -a > b is -b > a */
        y->compared = b->negative ? TEST_COMPARE : TEST_ADD;
        b->negative = 0;
    }
    y->mask_lane = 1;
    if (uniform && !only_uniforms(t)) { /* the main program loads it as a word */
        y->secondary = 1;
        Term *x = copy_of(s,c,1);
        x->moves = 2;
        x->in[0].unified = 1;
        *c = plain_use(x);
        return;
    }
    y->bytes = 1;
}
static void settle_masked(Select *s, Term *t) {
    Use *c = t->in;
    t->masked = 1;
    for (unsigned k = 1; k < 3; ++k) if (t->base == BASE_HALF && is_texel(t->in[k].of) && is_leaf(s,t->in[k].of) && t->in[k].of->base == BASE_FLOAT) {
        Term *y = copy_of(s,t->in+k,t->width); /* fetched as floats for the condition */
        y->base = BASE_HALF;
        y->half = y->formed = 1;
        y->in[0].unified = 1;
        t->in[k] = plain_use(y);
    }
    if (t->base == BASE_HALF && !t->color) choose_format(s,t);
    if (only_uniforms(c->of)) {
        if (term_is_mask(c->of)) {
            settle_uniform_mask(s,c->of,t);
            for (unsigned l = 0; l < 4; ++l) c->lane[l] = (uint8_t)l;
            if (!t->half) return;
            Term *y = copy_of(s,c,4);
            y->half = y->formed = y->moves = 1;
            y->in[0].unified = 1;
            *c = plain_use(y);
            return;
        }
        Term *y = copy_of(s,c,t->width);
        y->secondary = y->spread = y->formed = 1;
        *c = plain_use(y);
        return;
    }
    if (term_is_mask(c->of)) {
        settle_mask(s,c->of,t);
        memset(c->lane,c->of->mask_lane-1,4);
    }
    int half = t->half && is_all_half(s,c->of);
    if (!is_leaf(s,c->of) && (is_function(c->of) || (c->of->kind == TERM_DOT && c->of->lanes > 2)) && c->of->users.count < 2 && !c->negative && !c->absolute) { /* the result is written to all lanes */
        Term *x = NEW(s->cg,Term);
        *x = *c->of;
        x->width = t->width;
        x->live = (uint8_t)((1u<<t->width)-1);
        if (is_function(x)) memset(x->in[0].lane,x->in[0].lane[0],4);
        *c = plain_use(x);
        return;
    }
    int converted = t->half && (half || term_is_mask(c->of));
    if (converted) memset(c->lane,c->lane[0],4);
    if (term_is_mask(c->of) && c->of->repeated && c->of->repeated->width >= t->width && c->of->repeated->half == (t->half && converted)) {
        *c = plain_use(c->of->repeated);
        return;
    }
    Term *y = copy_of(s,c,converted ? 4 : t->width);
    if (term_is_mask(c->of)) c->of->repeated = y;
    y->moves = 1;
    y->base = BASE_FLOAT;
    if (t->half && (half || term_is_mask(c->of))) {
        y->base = BASE_HALF;
        y->half = y->formed = 1;
        if (!half) y->moves = 0; /* a conversion */
    }
    if (half || is_leaf(s,c->of)) y->in[0].unified = (uint8_t)(is_leaf(s,c->of) && !is_loaded_arm(s,t,c->of));
    *c = plain_use(y);
}
/* The value below t that reads the same lane as x takes the copy of it. */
static void load_compared(const Select *s, Term *t, const Use *x, Term *copy, unsigned depth) {
    if (is_leaf(s,t) || !depth) return;
    for (unsigned k = 0; k < t->count; ++k) {
        Use *u = t->in+k;
        if (u->of != x->of) load_compared(s,u->of,x,copy,depth-1);
        else if (u->lane[0] == x->lane[0] && (t->width == 1 || is_even(u,t->width))) {
            u->of = copy;
            u->unified = 0;
            memset(u->lane,0,4);
        }
    }
}
/* The comparison for a lane of a color that is not the first one reads whole registers in their places. */
static int is_in_lane(const Select *s, const Term *t) {
    const Term *y = t->in[0].of, *join = t->users.count == 1 ? t->users.items[0] : NULL;
    const Use *a = y->in, *b = y->in+1;
    if (!s->p->cg->fragment || only_uniforms(y) || is_half(t) || !join || join->kind != TERM_JOIN || join->in[0].of == t || join->users.count != 1 || !join->users.items[0]->color || join->users.items[0]->kind != TERM_COPY) return 0;
    if (!is_leaf(s,a->of) || a->of->kind != TERM_INPUT || !a->lane[0] || a->negative || a->absolute || b->absolute || holds_half(s,b->of)) return 0;
    return !is_leaf(s,b->of) || b->of->kind == TERM_LITERAL || !b->lane[0] || (b->of->kind == TERM_INPUT && a->lane[0] == b->lane[0]);
}
static void settle_choice(Select *s, Term *t) {
    if (!term_is_choice(t) || t->resolved) return;
    t->resolved = !t->alone_at;
    if (!t->color && t->width > 1) restore_condition(t);
    if (is_masked(s,t)) {
        if (!only_uniforms(t)) settle_masked(s,t);
        else if (term_is_mask(t->in[0].of)) cg_fail(s->cg,NULL,"this selection is not supported");
    }
    if (t->width == 1 && !t->alone_at && term_is_mask(t->in[0].of)) {
        if (is_in_lane(s,t)) {
            settle_mask(s,t->in[0].of,t);
            memset(t->in[0].lane,t->in[0].of->mask_lane-1,4);
        } else settle_byte(s,t);
    }
    Use *u = t->in, *a = u+1, *b = u+2;
    Term *d = u->of->moves ? u->of->in[0].of : u->of;
    if ((d->kind == TERM_ADD || d->kind == TERM_MAD) && d->users.count < 2) {
        unsigned k = d->kind == TERM_MAD ? 2 : d->in[1].of->kind == TERM_LITERAL;
        Use *c = d->in+k;
        int known = c->of->kind == TERM_LITERAL && !c->negative;
        uint32_t bits[4] = {0,0,0,0};
        for (unsigned l = 0; l < c->of->width && known; ++l) {
            uint32_t i = 0;
            bits[l] = c->of->bits[l]^0x80000000u;
            while (i < s->p->compared.count && s->p->compared.items[i] != bits[l]) ++i;
            known = i < s->p->compared.count;
        }
        if (known) {
            c->of = term_constants(s->p,c->of->base,bits,c->of->width);
            c->negative = 1;
            if (k == 1) { Use x = d->in[0]; d->in[0] = d->in[1]; d->in[1] = x; }
        }
    }
    for (unsigned k = 0; k < 3; ++k) if (t->in[k].negative || t->in[k].absolute) {
        Term *y = copy_of(s,t->in+k,t->width);
        if (t->width > 2 && only_uniforms(y)) {
            y->secondary = 1;
            y->spread = (uint8_t)is_even(y->in,t->width);
        }
        t->in[k] = plain_use(y);
    }
    if (t->alone_at) {
        unsigned l = t->alone_at;
        t->width = 1;
        t->alone_at = 0;
        if (t->half) settle_halves(s,t);
        else settle_choice(s,t);
        t->width = 4;
        t->alone_at = (uint8_t)l;
        for (unsigned k = 1; k < 3; ++k) memset(t->in[k].lane,t->in[k].lane[0],4);
        return;
    }
    for (unsigned k = 1; k < 3 && t->half && !t->masked && t->width == 4 && !only_uniforms(t) && only_uniforms(a->of) && only_uniforms(b->of) && is_even(a,4) && is_even(b,4); ++k) { /* both are read with one swizzle */
        u = t->in+k;
        if (u->of->kind != TERM_UNIFORM || u->of->width < 2 || !u->lane[0] || is_all_half(s,u->of)) continue;
        *u = moved_lane(s,u,1);
        memset(u->lane,0,4);
    }
    int parts = 0;
    if (t->width > 2 && only_uniforms(t)) {
        choose_format(s,t);
        t->whole = !t->half;
        for (unsigned k = 1; k < 3 && t->whole; ++k) { /* one lane is loaded into all of them */
            u = t->in+k;
            if (!is_even(u,t->width) || is_even(t->in+3-k,t->width) || !is_leaf(s,u->of)) continue;
            Term *y = copy_of(s,u,t->width);
            y->moves = 3;
            y->secondary = 1;
            *u = plain_use(y);
        }
        return;
    }
    if (t->base == BASE_HALF) {
        choose_format(s,t);
        u = t->in;
        if (t->half && t->width == 1) settle_halves(s,t);
        for (unsigned k = 1; k < 3 && t->half && t->width > 2 && t->masked; ++k) { /* the values are read as they are */
            u = t->in+k;
            Use *o = t->in+3-k;
            if (u->of->kind == TERM_LITERAL) {
                uint32_t bits[4];
                if (!is_even(u,t->width) || u->of->bits[u->lane[0]] == 0 || u->of->bits[u->lane[0]] == 0x3f800000u) continue;
                for (unsigned l = 0; l < 4; ++l) bits[l] = u->of->bits[u->lane[0]];
                *u = plain_use(term_constants(s->p,BASE_HALF,bits,4));
                u->unified = 1;
            } else if (is_leaf(s,u->of) && !in_order(u,t->width) && !only_uniforms(u->of)) {
                if (o->of->kind == TERM_LITERAL && is_even(o,t->width) && (o->of->bits[o->lane[0]] == 0 || o->of->bits[o->lane[0]] == 0x3f800000u) && fits(cg_second_swizzles,u,(1u<<t->width)-1)) continue;
                Term *y = copy_of(s,u,t->width);
                y->base = BASE_HALF;
                y->half = y->formed = 1;
                y->in[0].unified = 1;
                *u = plain_use(y);
            }
        }
        for (unsigned k = 1; k < 3 && t->half && t->width > 2 && !t->in[0].of->moves; ++k) {
            u = t->in+k;
            if (!only_uniforms(u->of) || only_uniforms(t->in[3-k].of) || !is_even(u,t->width) || (u->of->kind == TERM_LITERAL && is_half_constant(u->of->bits[u->lane[0]]))) continue;
            Term *y = copy_of(s,u,t->width);
            y->base = BASE_HALF;
            y->half = y->formed = y->moves = y->secondary = 1;
            *u = plain_use(y);
        }
    }
    for (unsigned k = 1; k < 3 && t->width == 4 && !t->masked && t->in[0].of->moves; ++k) { /* a texel that is compared as well is loaded into lane x */
        Use x = t->in[k];
        if (!is_texel(x.of) || is_all_half(s,x.of) || !is_leaf(s,x.of) || !x.lane[0] || !is_spread_arm(s,&x,4) || !is_spread_arm(s,t->in+3-k,4)) continue;
        Term *z = copy_of(s,&x,1);
        z->moves = 1;
        z->in[0].unified = 1;
        t->in[k] = plain_use(z);
        memset(t->in[k].lane,0,4);
        load_compared(s,t->in[0].of,&x,z,8);
    }
    for (unsigned k = 1; k < 3 && t->width == 4 && !t->masked && t->in[0].of->moves; ++k) { /* one lane decides and is one of the values */
        Use *x = t->in+k, *y = t->in+3-k;
        if (is_all_half(s,x->of) || !is_leaf(s,x->of) || x->of->kind == TERM_LITERAL || !x->lane[0] || !is_spread_arm(s,x,4) || !is_spread_arm(s,y,4)) continue;
        if (y->of->kind == TERM_LITERAL && is_zero(y)) { /* loaded in the same lane */
            static const uint32_t zeros[4] = {0,0,0,0};
            y->of = term_constants(s->p,BASE_FLOAT,zeros,x->lane[0]+1u);
            memset(y->lane,x->lane[0],4);
            continue;
        }
        unsigned to = y->of->kind == TERM_LITERAL ? 0 : y->lane[0]; /* the lower lane is the one that both are read in */
        if (to >= x->lane[0]) continue;
        if (y->of->kind == TERM_LITERAL && t->in[0].of->in[0].of == x->of && !t->in[0].of->in[0].negative && !t->in[0].of->in[0].absolute && t->in[0].of->in[0].lane[0] == x->lane[0]) { /* the copy that decides */
            t->in[0].of->in[0].unified = 1;
            *x = plain_use(t->in[0].of);
            memset(x->lane,0,4);
            continue;
        }
        Term *z = copy_of(s,x,to+1);
        z->live = (uint8_t)(1u<<to);
        if (only_uniforms(x->of)) z->secondary = 1;
        else z->moves = 1;
        z->in[0].unified = x->of != y->of && !z->secondary;
        *x = plain_use(z);
        memset(x->lane,(int)to,4);
    }
    if (t->width > 2 && !is_all_half(s,a->of) && !is_all_half(s,b->of) && (t->masked || !t->in[0].of->moves)) {
        int same[2] = {is_spread_arm(s,a,t->width),is_spread_arm(s,b,t->width)};
        if (same[0] && same[1] && !t->half) { /* both values are read with one swizzle */
            for (unsigned k = 0; k < 2; ++k) {
                Use *x = t->in+1+k, *y = t->in+2-k;
                if (x->of->kind == TERM_LITERAL || x->of->width == 1 || !x->lane[0]) continue;
                if (!is_texel(x->of) && y->of->kind == TERM_LITERAL ? is_plain_constant(y->of->bits[y->lane[0]],t->width) : y->lane[0] == x->lane[0]) continue;
                Use c = moved_lane(s,x,only_uniforms(x->of));
                for (unsigned l = 1; l < t->width; ++l) c.lane[l] = 0;
                *x = c;
            }
            return;
        }
        parts = !t->half && !is_leaf(s,t->in[0].of) && !t->in[0].of->secondary && !only_uniforms(t->in[0].of);
        for (unsigned k = 1; k < 3; ++k) {
            u = t->in+k;
            if (t->masked && !is_texel(u->of) && is_leaf(s,u->of) && !only_uniforms(u->of) && is_below(s,t->in[0].of,u->of,8)) parts = 0;
            parts = parts && (!t->masked || only_uniforms(u->of) || in_order(u,t->width)) && (u->of->users.count == 1 || (t->masked && is_texel(u->of) && is_only_compared(s,u->of,t))) && (only_uniforms(u->of) || (is_leaf(s,u->of) && !same[k-1] && fits_pair(NATURAL,u,(const uint8_t[]){0,1},2) && (t->width == 3 || fits_pair(NATURAL,u,(const uint8_t[]){2,3},2))));
        }
        for (unsigned k = 1; k < 3 && t->masked && !parts; ++k) { /* zeros and ones fit the swizzle of the other value */
            u = t->in+k;
            Use *o = t->in+3-k;
            if (u->of->kind != TERM_LITERAL || !is_even(u,t->width) || !is_leaf(s,o->of) || o->of->kind == TERM_LITERAL || o->negative || o->absolute || in_order(o,t->width) || same[2-k]) continue;
            if ((u->of->bits[u->lane[0]] && u->of->bits[u->lane[0]] != 0x3f800000u) || !fits(cg_second_swizzles,o,(1u<<t->width)-1)) continue;
            u->unified = o->unified = 1;
            return;
        }
        t->halved = (uint8_t)parts;
        for (unsigned k = 1; k < 3 && t->masked; ++k) { /* literals come from the pool */
            u = t->in+k;
            if (u->of->kind != TERM_LITERAL || !is_even(u,t->width) || (t->width == 3 && is_zero(u))) continue;
            uint32_t bits[2];
            bits[0] = bits[1] = u->of->bits[u->lane[0]];
            if (parts) {
                *u = (Use){term_constants(s->p,BASE_FLOAT,bits,2),{0,1,0,1},0,0,1,0,0,0,NULL,0};
                continue;
            }
            u->of = term_constants(s->p,BASE_FLOAT,bits,1);
            memset(u->lane,0,4);
            u->unified = 0;
        }
        for (unsigned k = 0; k < 2 && !parts && !(same[0] && same[1]); ++k) { /* the values are read with one swizzle */
            u = t->in+1+k;
            if (only_uniforms(u->of) || u->of->kind == TERM_LITERAL || in_order(u,t->width)) continue;
            Term *y = copy_of(s,u,t->width);
            if (!has_constant(u,t->width)) {
                y->kind = TERM_COPY;
                y->moves = 3;
            }
            *u = plain_use(y);
        }
    }
    for (unsigned k = 1; k < 3 && t->width > 1; ++k) { /* a vector from the secondary program */
        u = t->in+k;
        if (!only_uniforms(u->of) || (only_uniforms(t->in[3-k].of) && (t->masked || (is_even(u,t->width) && is_even(t->in+3-k,t->width)))) || u->of->base != BASE_FLOAT || in_order(u,t->width) || (t->in[0].of->moves && !t->masked)) continue;
        if (t->masked && ((u->of->kind == TERM_LITERAL && !(t->width == 3 && is_zero(u))) || u->of->moves == 3)) continue;
        int even = is_even(u,t->width);
        if (parts && t->width == 3 && is_zero(u) && even) continue;
        if (parts && even && (t->width == 3 || !is_uniform(u->of) || (u->of->kind == TERM_LITERAL && is_plain_constant(u->of->bits[u->lane[0]],4)))) { /* both parts read one pair */
            Term *y = copy_of(s,u,2);
            y->secondary = y->spread = 1;
            if (u->of->kind == TERM_LITERAL && t->width == 3) y->constant = CONSTANT_POOL;
            *u = (Use){y,{0,1,0,1},0,0,0,0,0,0,NULL,0};
            continue;
        }
        if (t->width == 3 && is_zero(u) && even) { /* loaded in all lanes */
            static const uint32_t zeros[4] = {0,0,0,0};
            *u = plain_use(term_constants(s->p,BASE_FLOAT,zeros,3));
            u->unified = 0;
        }
        if (u->of->kind == TERM_LITERAL && (!even || t->width == 2 || (t->width == 3 && is_zero(u)))) continue;
        Term *y = copy_of(s,u,t->width);
        y->secondary = 1;
        y->spread = (uint8_t)even;
        if (u->of->kind == TERM_LITERAL && t->width == 3) y->constant = CONSTANT_POOL;
        *u = plain_use(y);
    }
    if (t->width > 1 || t->base == BASE_HALF) return;
    u = t->in;
    int uniform = only_uniforms(t);
    if (!u->of->bytes && !u->of->moves && !holds_half(s,u->of) && (is_odd(s,u) || (is_leaf(s,u->of) && is_uniform(u->of) && !uniform))) *u = moved_lane(s,u,uniform);
    int odd[2] = {is_odd(s,a),is_odd(s,b)}, texel[2] = {odd[0] && is_texel(a->of),odd[1] && is_texel(b->of)};
    for (unsigned k = 0; k < 2; ++k) if (odd[k] && (texel[k] || ((!odd[1-k] || texel[1-k]) && !is_zero(t->in+2-k) && !(t->in[2-k].of->kind == TERM_LITERAL && !is_compared(t,1+k) && t->in[2-k].of->bits[t->in[2-k].lane[0]] == 0x3f800000u)))) t->in[1+k] = moved_lane(s,t->in+1+k,only_uniforms(t->in[1+k].of));
    for (unsigned k = 0; k < 3; ++k) if (t->in[k].of->kind == TERM_INPUT) {
        leaf_web(s,t->in[k].of)->even = 1;
        t->in[k].unified = t->in[k].lane[0] != LANE_X;
    } else if (k && is_leaf(s,t->in[k].of) && is_uniform(t->in[k].of) && t->in[k].lane[0] != LANE_X) t->in[k].unified = 1;
}
/* Whether a comparison reads its operands the other way round. The second one lies in an even register, best in lane x. */
static int turns_test(const Select *s, const Term *t) {
    const Use *a = t->in, *b = t->in+1;
    unsigned from = a->lane[0], lane = b->lane[0];
    int texel = is_texel(a->of), leaf = is_leaf(s,a->of), odd = is_odd(s,b);
    if (t->bytes && only_uniforms(a->of) && only_uniforms(b->of)) return leaf && from == LANE_Z && lane != LANE_Z;
    if (b->of->kind != TERM_INPUT && b->of->kind != TERM_UNIFORM) return odd && !is_odd(s,a);
    if (texel && from && !holds_half(s,a->of)) return lane != LANE_X || (odd && b->of->kind == TERM_INPUT);
    if (!odd) return lane == LANE_Z && !from && !is_odd(s,a);
    if (b->of->kind == TERM_UNIFORM && b->of->width > 1) return !leaf || !from;
    return !is_odd(s,a) || (from == LANE_W && lane == LANE_Y);
}
static void settle_test(Select *s, Term *t) {
    Use *a = t->in, *b = t->in+1;
    if (t->kind != TERM_TEST) return;
    if (t->when == WHEN_ALWAYS && is_zero(b) && !is_register(s,a->of) && a->of->width == 1 && a->of->users.count == 1 && !a->negative && !a->absolute && (a->of->kind == TERM_ADD || a->of->kind == TERM_MUL)) {
        const Term *x = a->of; /* the operation itself is compared with zero */
        Use p = x->in[0], q = x->in[1];
        int signs = p.negative+q.negative;
        int turn = signs ? q.negative : is_late_lane(s,&p) || p.of->kind == TERM_LITERAL || (is_odd(s,&q) && !is_odd(s,&p) && !is_late_lane(s,&q));
        if (signs < 2 && !p.absolute && !q.absolute) {
            t->folded = 1;
            t->compared = x->kind == TERM_ADD ? TEST_ADD : TEST_MUL;
            *a = turn ? q : p;
            *b = turn ? p : q;
            if (signs && x->kind == TERM_ADD && (!is_late_lane(s,b) || is_late_lane(s,a))) { /* a difference compares its operands */
                Use y = *a;
                t->compared = TEST_COMPARE;
                *a = *b;
                *b = y;
                b->negative = 0;
            }
        }
    }
    for (unsigned k = 0; k < 2; ++k) if (t->in[k].absolute) {
        Term *y = copy_of(s,t->in+k,1);
        t->in[k] = plain_use(y);
    }
    if (b->of->kind == TERM_LITERAL && b->of->base == BASE_HALF && !is_zero(b)) {
        Term *y;
        if (a->of->base == BASE_FLOAT) { /* the secondary program converts it */
            y = copy_of(s,b,1);
            y->base = BASE_FLOAT;
            y->secondary = y->formed = 1;
            *PUSH(s->cg,s->widened) = y;
        } else { /* it does not share its register with other operations */
            y = NEW(s->cg,Term);
            *y = *b->of;
            y->bits[0] = b->of->bits[b->lane[0]];
            y->width = y->live = 1;
        }
        *b = plain_use(y);
    }
    if (t->compared == TEST_COMPARE && !is_zero(b)) {
        if (b->negative) { t->compared = TEST_ADD; b->negative = 0; }
        else if (!b->of->secondary && !a->negative && !is_texel(b->of) && turns_test(s,t)) {
            Use x = *a;
            t->compared = TEST_ADD;
            *a = *b;
            a->negative = 1;
            *b = x;
        }
    }
    if (is_odd(s,b) && b->of->secondary) {
        Term *y = copy_of(s,b,1); /* the copy of a secondary value */
        y->secondary = 1;
        *b = plain_use(y);
    }
    if (b->of->kind == TERM_INPUT) leaf_web(s,b->of)->even = 1;
    for (unsigned k = 0; k < 2; ++k) t->in[k].unified = (uint8_t)is_leaf(s,t->in[k].of);
}

/* Whether the output with this register has one lane. */
static int is_whole_output(const Program *p, unsigned at) {
    for (uint32_t i = 0; i < p->graph->outputs.count; ++i) if (p->output_register[i] == at) return p->graph->outputs.items[i].io.type->columns <= 1;
    return 0;
}
static Term *early_row(const Term *t) {
    if (t->kind == TERM_DOT && t->rooted) for (unsigned k = 0; k < 2; ++k) if (t->in[k].of->secondary) return t->in[k].of;
    return NULL;
}
/* The rows of the first two lanes of an output are computed in turn, the second one first. */
static int begins_with_dots(const Program *p, const Term *a, const Term *b) {
    int first = 0;
    if (p->cg->fragment || !early_row(a) || !early_row(b) || b->first != a->first+1) return 0;
    for (uint32_t i = 0; i < p->results.count; ++i) first = first || p->output_register[p->results.items[i].output] == a->first;
    return first;
}

/* One operation, which a predicate can stop. */
static int is_guardable(const Use *u, unsigned width, const Term *base, uint32_t body) {
    const Term *x = u->of;
    int good = !u->negative && !u->absolute && x->users.count == 1 && x->width <= width && (term_is_pair(x) || x->kind == TERM_MAD || x->kind == TERM_FRACTION || (width == 1 && x->kind == TERM_DOT));
    for (unsigned l = 0; l < width; ++l) good = good && u->lane[l] <= LANE_W;
    for (unsigned k = 0; k < x->count && good; ++k) good = x->in[k].of == base || (body && x->in[k].of->place < body && x->in[k].of->kind != TERM_GUARD) || (term_is_leaf(x->in[k].of) && !(x->in[k].of->base == BASE_HALF && x->in[k].of->kind != TERM_LITERAL));
    return good;
}
static int is_value(const Use *u) { return !term_is_leaf(u->of) && u->of->kind != TERM_ONE && u->of->kind != TERM_COPY && u->of->kind != TERM_JOIN; }
static int has_guard(const Term *t) {
    int found = t->kind == TERM_GUARD || t->kind == TERM_SAMPLE;
    for (unsigned k = 0; k < t->count && !term_is_leaf(t) && !found; ++k) found = has_guard(t->in[k].of);
    return found;
}
/* A selection of a value that one operation computes does this operation only when it is selected, over the other value. */
/* Whether t can take the register pairs of its first value in a color. */
static int replaces(const Select *s, const Term *t, const Use *op, const Term *mask, const Use *first, unsigned n) {
    const Term *leaf = first->of;
    unsigned pairs = 0;
    if (leaf->kind != TERM_INPUT || first->negative || first->absolute) return 0;
    for (unsigned l = 0; l < n; ++l) {
        if (first->lane[l] != first->lane[0]+l) return 0;
        pairs |= 3u<<(first->lane[l] & ~1u);
    }
    for (uint32_t i = 0; i < leaf->users.count; ++i) {
        const Term *y = leaf->users.items[i];
        if (y == t || y == mask) continue;
        for (unsigned k = 0; k < y->count; ++k) for (unsigned l = 0; l < term_reads(y); ++l) {
            unsigned lane = y->in[k].lane[l];
            if (y->in[k].of == leaf && lane <= LANE_W && pairs>>lane & 1 && (y != op->of || (n > 1 && lane != first->lane[l]))) return 0;
        }
    }
    for (uint32_t i = 0; i < s->p->results.count; ++i) for (unsigned l = 0; l < s->p->results.items[i].width; ++l) {
        const Ref *u = s->p->results.items[i].lane+l;
        if (u->of == leaf && u->lane <= LANE_W && pairs>>u->lane & 1) return 0;
    }
    return 1;
}
/* The operation that computes some lanes of a value whose other lanes are those of the first one. */
static int changed_lanes(const Use *u, const Use *first, unsigned width, Use *op, unsigned *at) {
    const Term *join = u->of;
    unsigned low = 0, n = 0;
    if (join->kind != TERM_JOIN || u->negative || u->absolute || !in_order(u,width)) return 0;
#define KEEPS(l) (join->in[l].of == first->of && join->in[l].lane[0] == first->lane[l] && join->in[l].negative == first->negative && join->in[l].absolute == first->absolute)
    while (low < width && KEEPS(low)) ++low;
    if (low == width || !is_value(join->in+low)) return 0;
    while (low+n < width && join->in[low+n].of == join->in[low].of && join->in[low+n].lane[0] == n && !join->in[low+n].negative && !join->in[low+n].absolute) ++n;
    for (unsigned l = low+n; l < width; ++l) if (!KEEPS(l)) return 0;
#undef KEEPS
    if (n != join->in[low].of->width || (low && n > 1)) return 0;
    memset(op,0,sizeof *op);
    op->of = join->in[low].of;
    for (unsigned l = 0; l < n; ++l) op->lane[l] = (uint8_t)l;
    *at = low;
    return n;
}
/* Whether only the selection and what it replaces read its first value. */
static int is_replaced(const Term *base, const Term *t, const Term *op, const Term *join, const Term *mask) {
    for (uint32_t i = 0; i < base->users.count; ++i) {
        const Term *y = base->users.items[i];
        if (y != t && y != op && y != join && y != mask) return 0;
    }
    return 1;
}
/* The comparison of a selection as one that sets a predicate. */
static Term *test_of(Select *s, Term *mask) {
    static const uint8_t relations[] = {REL_EQ,REL_NE,REL_LT,REL_LE,REL_GT,REL_GE};
    Term *test = mask->guard;
    if (!test) {
        test = mask->guard = NEW(s->cg,Term);
        test->kind = TERM_TEST;
        test->base = BASE_BOOL;
        test->width = test->live = 1;
        test->count = 2;
        test->guards = 1;
        test->place = mask->place;
        test->relation = relations[mask->kind-TERM_MASK_EQ];
        test->in[0] = mask->in[0];
        test->in[1] = mask->in[1];
    }
    note_judged(s,test->in[0].of);
    note_judged(s,test->in[1].of);
    ++s->blocks;
    return test;
}
/* The float uniform behind a conversion. */
static Use unpacked(const Use *u) {
    Use x = *u;
    const Term *y = u->of;
    if (y->kind != TERM_COPY || y->base != BASE_HALF || y->in[0].of->kind != TERM_UNIFORM || y->in[0].of->base != BASE_FLOAT || u->negative || u->absolute) return x;
    x = y->in[0];
    for (unsigned l = 0; l < 4; ++l) x.lane[l] = u->lane[l] <= LANE_W ? y->in[0].lane[u->lane[l]] : u->lane[l];
    return x;
}
/* Whether an operation has an operand that the condition does not read. */
static int reads_new(const Term *x) {
    for (unsigned k = 0; k < x->count; ++k) if (x->in[k].of->kind == TERM_INPUT && !x->in[k].of->judged) return 1;
    return 0;
}
/* What one value of a selection of halves takes. */
typedef enum { ARM_PLAIN, ARM_CONVERTED, ARM_COMPUTED, ARM_LONG } Arm;
static Arm arm_of(const Term *t, const Use *arm) {
    Use plain = unpacked(arm);
    const Use *u = &plain;
    const Term *x = u->of;
    int inside = !t->body || x->place >= t->body;
    if (x->kind == TERM_LITERAL) return ARM_PLAIN;
    if (u->negative || u->absolute || !in_order(u,t->width)) return ARM_LONG;
    if (term_is_leaf(x)) return x->base == BASE_HALF || (t->returned && x->kind != TERM_UNIFORM) ? ARM_PLAIN : ARM_CONVERTED;
    if (!inside) return x->base == BASE_HALF ? ARM_PLAIN : ARM_CONVERTED;
    if ((x->base != BASE_HALF && (!t->returned || !reads_new(x))) || !(term_is_pair(x) || x->kind == TERM_MAD) || x->width != t->width) return ARM_LONG;
    for (unsigned k = 0; k < x->count; ++k) {
        const Term *y = x->in[k].of;
        if ((!term_is_leaf(y) && (!t->body || y->place >= t->body)) || (y->kind != TERM_LITERAL && y->base != x->base)) return ARM_LONG;
    }
    return ARM_COMPUTED;
}
static Term *half_copy(Select *s, const Use *u, unsigned width) {
    Term *y = copy_of(s,u,width);
    y->base = BASE_HALF;
    y->half = y->formed = 1;
    y->in[0].unified = 1;
    return y;
}
/* A selection of halves does the operation of one value only when it is selected, over the other one. */
static int guard_half(Select *s, Term *t) {
    Term *mask = t->in[0].of;
    const Use *yes = t->in+1, *no = t->in+2;
    int triangle = t->body && !t->both;
    if (!s->p->cg->fragment || t->width != 4 || (only_uniforms(t) && !t->returned)) return 0;
    if (t->returned) for (unsigned k = 0; k < 2; ++k) note_judged(s,mask->in[k].of);
    Arm a = arm_of(t,yes), b = arm_of(t,no);
    if (a == ARM_LONG || b == ARM_LONG) {
        if (t->body) cg_fail(s->cg,NULL,"branches are not supported");
        return 0;
    }
    const Use *op = triangle ? a ? yes : NULL : b ? no : NULL, *first = op == yes ? no : yes;
    if (!op) {
        for (unsigned k = 1; k < 3; ++k) if (arm_of(t,t->in+k) == ARM_CONVERTED) t->in[k] = plain_use(half_copy(s,t->in+k,t->width));
        if (!t->returned) return 0;
        t->half = t->formed = 1;
        int floats = 0; /* beside a float the other value is loaded as one */
        for (unsigned k = 1; k < 3; ++k) floats = floats || t->in[k].of->base == BASE_FLOAT;
        for (unsigned k = 1; k < 3; ++k) if (floats && t->in[k].of->base == BASE_HALF) {
            Use u = unpacked(t->in+k);
            u = u.of->base == BASE_FLOAT ? packed_uniform(s,&u,0,4) : t->in[k];
            Term *y = copy_of(s,&u,t->width);
            y->kind = TERM_COPY;
            y->base = BASE_FLOAT;
            y->formed = 1;
            y->moves = 4;
            y->in[0].unified = 1;
            t->in[k] = plain_use(y);
        }
        return 0;
    }
    if (s->cg->hints.unguarded) return 0;
    Use value = unpacked(op), before = *first;
    Term *test = test_of(s,mask), *x, *base, *leaf = first->of;
    if (arm_of(t,op) == ARM_CONVERTED) x = half_copy(s,&value,t->width);
    else {
        x = NEW(s->cg,Term);
        *x = *op->of;
        x->users.items = NULL;
        x->users.count = 0;
        x->half = x->formed = 1;
    }
    x->when = op == yes ? WHEN_P0 : WHEN_NOT_P0;
    if (arm_of(t,first) == ARM_COMPUTED) {
        base = NEW(s->cg,Term);
        *base = *leaf;
        base->users.items = NULL;
        base->users.count = 0;
        base->half = base->formed = 1;
    } else if (!term_is_leaf(leaf) && leaf->base == BASE_HALF && leaf->kind != TERM_COPY && is_replaced(leaf,t,op->of,op->of,mask)) base = leaf; /* it is changed where it is */
    else {
        Use u = *first;
        if (leaf->kind == TERM_LITERAL) {
            uint32_t bits[4];
            for (unsigned l = 0; l < 4; ++l) bits[l] = leaf->bits[u.lane[l]];
            u = plain_use(term_constants(s->p,BASE_HALF,bits,4));
            Term *y = half_copy(s,&u,4);
            y->secondary = 1;
            u = plain_use(y);
        } else if (unpacked(&before).of->kind == TERM_UNIFORM) {
            before = unpacked(&before);
            u = before.of->base == BASE_HALF ? before : packed_uniform(s,&before,0,4);
        }
        base = half_copy(s,&u,4);
        if (leaf->kind == TERM_QUERY && leaf->base == BASE_HALF && in_order(first,4)) {
            int alone = 1;
            for (uint32_t i = 0; i < leaf->users.count; ++i) alone = alone && (leaf->users.items[i] == t || leaf->users.items[i] == op->of || leaf->users.items[i] == mask);
            for (uint32_t i = 0; i < s->p->results.count; ++i) for (unsigned l = 0; l < s->p->results.items[i].width; ++l) alone = alone && s->p->results.items[i].lane[l].of != leaf;
            if (alone) t->web = leaf_web(s,leaf);
        }
    }
    base->target = x->target = t;
    t->split = x->split = base->split = 1;
    t->half = t->formed = 1;
    t->kind = TERM_GUARD;
    t->in[0] = plain_use(test);
    t->in[1] = plain_use(base);
    t->in[2] = plain_use(x);
    return 1;
}
static void guard(Select *s, Term *t) {
    if (term_is_choice(t) && t->base == BASE_HALF && t->width > 1) restore_condition(t);
    if (!term_is_choice(t) || !term_is_mask(t->in[0].of)) return;
    if (t->base == BASE_HALF && guard_half(s,t)) return;
    Term *mask = t->in[0].of;
    const Use *yes = t->in+1, *no = t->in+2, *op = no, *first = yes;
    unsigned n = t->width, at = 0, width = n;
    Use part;
    int zero = is_zero(mask->in+1), good = s->p->cg->fragment && !s->cg->hints.unguarded && t->base == BASE_FLOAT && mask->base == BASE_FLOAT && !only_uniforms(t);
    int positive = 0;
    int computed[2] = {!term_is_leaf(yes->of) && yes->of->place >= t->body, !term_is_leaf(no->of) && no->of->place >= t->body}, statement = t->body && computed[0] != computed[1] && (!t->both || first->of->place < t->body);
    if (t->body && t->base == BASE_HALF) good = statement = 0;
    if (t->body && t->base == BASE_HALF) ;
    else if (t->body && !t->both) {
        if (computed[0]) { op = yes; first = no; positive = 1; }
        if ((width = changed_lanes(op,first,n,&part,&at)) != 0) op = &part;
        else width = n;
        if (statement && !is_value(op) && op->of->kind == TERM_JOIN) cg_fail(s->cg,NULL,"branches are not supported");
        good = good && statement && is_value(op);
        if (statement && is_value(op) && (!good || !is_guardable(op,width,first->of,t->body) || (width < n && first->of->kind != TERM_INPUT && term_is_leaf(first->of)))) cg_fail(s->cg,NULL,"branches are not supported");
    } else if (!is_value(no)) {
        int there = (no->of->kind == TERM_INPUT || no->of->kind == TERM_UNIFORM) && !no->negative && !no->absolute;
        for (unsigned l = 0; l < n; ++l) there = there && no->lane[l] == l;
        op = yes;
        first = no;
        positive = 1;
        good = good && there && is_value(yes);
    }
    if (t->body && t->both && t->base != BASE_HALF && ((is_value(yes) && !is_guardable(yes,n,NULL,0)) || (is_value(no) && !is_guardable(no,n,NULL,0)))) cg_fail(s->cg,NULL,"branches are not supported");
    if (good && is_guardable(op,width,statement ? first->of : NULL,t->body) && (statement || !has_guard(first->of)) && first->of->kind != TERM_JOIN) {
        Term *test = test_of(s,mask), *base, *x = NEW(s->cg,Term), *leaf = first->of;
        *x = *op->of;
        x->when = positive ? WHEN_P0 : WHEN_NOT_P0;
        x->users.items = NULL;
        x->users.count = 0;
        x->width = (uint8_t)width;
        x->live = x->again = 0;
        for (unsigned l = 0, k; l < width; ++l) { /* a repeated lane is computed once */
            for (k = 0; op->lane[k] != op->lane[l]; ++k) ;
            x->repeats[l] = (uint8_t)k;
            if (k < l) x->again |= (uint8_t)(1u<<l);
            else x->live |= (uint8_t)(1u<<l);
        }
        x->placed = x->width == 1 && term_is_pair(x) && !x->alike && !x->narrow;
        for (unsigned k = 0; k < x->count && x->kind != TERM_DOT; ++k) x->in[k] = term_pick(x->in+k,op->lane,width);
        if (is_value(first) && !only_uniforms(leaf) && is_replaced(leaf,t,op->of,yes == first ? no->of : yes->of,mask) && !first->negative && !first->absolute && in_order(first,n) && leaf->width == n) base = leaf;
        else if (is_value(first) && term_is_pair(leaf) && leaf->users.count == 1 && !first->negative && !first->absolute && !only_uniforms(leaf)) { /* all lanes of the other value are computed */
            base = NEW(s->cg,Term);
            *base = *leaf;
            base->users.items = NULL;
            base->users.count = 0;
            base->width = (uint8_t)n;
            base->live = (uint8_t)((1u<<n)-1);
            for (unsigned k = 0; k < base->count; ++k) base->in[k] = term_pick(leaf->in+k,first->lane,n);
        } else {
            Use u = *first;
            int there = leaf->kind != TERM_UNIFORM || u.lane[0] == LANE_X || (n == 1 && !(u.lane[0] & 1));
            for (unsigned l = 1; l < n; ++l) there = there && (leaf->kind != TERM_UNIFORM || u.lane[l] == l);
            if (leaf->kind == TERM_LITERAL || !there) {
                Term *y = copy_of(s,&u,n);
                y->secondary = 1;
                y->spread = n > 1 && leaf->kind == TERM_LITERAL;
                if (n == 1 && leaf->kind == TERM_LITERAL && is_hardware_constant(leaf->bits[u.lane[0]])) y->constant = CONSTANT_BANK;
                u = plain_use(y);
            }
            base = copy_of(s,&u,n);
            base->in[0].unified = (uint8_t)!is_leaf(s,u.of);
        }
        int own = (leaf->kind == TERM_INPUT || leaf->kind == TERM_UNIFORM) && base->kind == TERM_COPY && base->in[0].of == leaf; /* the copy takes the place of the variable */
        for (unsigned l = 1; l < n; ++l) own = own && first->lane[l] == first->lane[0]+l;
        for (uint32_t i = 0; i < leaf->users.count && own; ++i) own = leaf->users.items[i] == t || leaf->users.items[i] == op->of || leaf->users.items[i] == mask || (op == &part && leaf->users.items[i] == (yes == first ? no : yes)->of);
        for (uint32_t i = 0; i < s->p->results.count && own; ++i) for (unsigned l = 0; l < s->p->results.items[i].width; ++l) own = own && s->p->results.items[i].lane[l].of != leaf;
        int fresh = base == leaf; /* a computed value is changed where it is */
        for (unsigned k = 0; k < 2 && fresh; ++k) if (test->in[k].of == leaf) test->in[k].unified = 0;
        t->owned = (uint8_t)replaces(s,t,op,mask,first,n);
        for (unsigned k = 0; k < x->count+2u && own; ++k) {
            Use *u = k < x->count ? x->in+k : test->in+k-x->count;
            unsigned lanes = k < x->count ? term_reads(x) : 1;
            int inside = u->of == leaf;
            for (unsigned l = 0; l < lanes && inside; ++l) inside = u->lane[l] > LANE_W || (u->lane[l] >= first->lane[0] && u->lane[l] < first->lane[0]+n);
            if (!inside) continue;
            for (unsigned l = 0; l < lanes; ++l) if (u->lane[l] <= LANE_W) u->lane[l] = (uint8_t)(u->lane[l]-first->lane[0]);
            u->of = base;
            u->unified = 0;
            if (k < 2 && x->kind == TERM_MAD) t->inside = 1;
        }
        if (n > 1 && (x->kind == TERM_MAD || term_is_pair(x)) && x->in[0].of == base && x->in[1].of != base && x->in[1].of->kind != TERM_LITERAL && !x->in[0].negative && !is_uniform(x->in[1].of)) {
            Use u = x->in[0];
            x->in[0] = x->in[1];
            x->in[1] = u;
        }
        base->target = x->target = t;
        x->shift = (uint8_t)at;
        t->kind = TERM_GUARD;
        t->in[0] = plain_use(test);
        t->in[1] = plain_use(base);
        t->in[2] = plain_use(x);
        return;
    }
    if (!zero || (s->p->cg->fragment && mask->in[0].absolute)) return;
    /* The value itself is compared with zero. */
    unsigned relation = (unsigned)mask->kind-TERM_MASK_EQ;
    static const uint8_t kinds[] = {TERM_IF_EQ,TERM_IF_NE,TERM_IF_LT,TERM_IF_LE,TERM_IF_LE,TERM_IF_LT};
    t->kind = kinds[relation];
    t->in[0] = mask->in[0];
    for (unsigned l = 1; l < n; ++l) t->in[0].lane[l] = t->in[0].lane[0];
    if (relation > 3) { Use u = t->in[1]; t->in[1] = t->in[2]; t->in[2] = u; }
}
/* Two selections by one absolute value compute it in one operation, and each reads its own lane. */
static void join_conditions(Select *s, Term *t) {
    if ((t->kind != TERM_ADD && t->kind != TERM_MAD) || is_register(s,t)) return;
    unsigned second = t->kind == TERM_MAD ? 2 : 1;
    Term *a = t->in[0].of, *b = t->in[second].of;
    if (t->in[0].negative ? !t->in[second].negative : 0) { Term *x = a; a = b; b = x; }
    if (a == b || !term_is_choice(a) || !term_is_choice(b) || a->width > 1 || b->width > 1) return;
    Term *x = a->in[0].of, *y = b->in[0].of;
    if (x == y || x->kind != TERM_ONE || y->kind != TERM_ONE || x->width > 1 || y->width > 1 || x->users.count != 1 || y->users.count != 1) return;
    if (x->in[0].of != y->in[0].of || x->in[0].lane[0] != y->in[0].lane[0] || x->in[0].negative != y->in[0].negative || x->in[0].absolute != y->in[0].absolute || x->in[0].lane[0] > LANE_W) return;
    x->width = 2;
    x->live = 3;
    x->in[0].lane[1] = x->in[0].lane[0];
    Use u = {x,{LANE_Y},0,0,0,0,0,0,NULL,0};
    y = copy_of(s,&u,1);
    y->moves = 1;
    y->secondary = t->secondary;
    b->in[0] = plain_use(y);
}
void cg_select(Program *p) {
    Select main = {0}, early = {0};
    main.p = early.p = p;
    main.cg = early.cg = p->cg;
    main.out = &p->main;
    early.out = &p->early;
    early.early = 1;
    for (uint32_t i = 0; i < p->results.count; ++i) for (unsigned l = 0; l < p->results.items[i].width; ++l) *PUSH(p->cg,main.tops) = p->results.items[i].lane[l].of;
    count_users(&main);
    walk(&main,guard);
    walk(&main,hoist_pair);
    count_users(&main);
    walk(&main,find_single);
    for (uint32_t i = 0; i < p->results.count; ++i) if (p->results.items[i].width > 1) for (unsigned l = 0; l < p->results.items[i].width; ++l) p->results.items[i].lane[l].of->single = 1;
    walk(&main,widen);
    if (p->cg->fragment) walk(&main,note_bounded);
    if (main.edge) walk(&main,note_late);
    walk(&main,forget_users);
    main.tops.count = 0;
    for (uint32_t i = 0; i < p->results.count; ++i) if (!p->results.items[i].test) push_swizzle(&main,p->results.items+i);
    for (uint32_t i = 0; i < p->results.count; ++i) {
        const Result *r = p->results.items+i;
        if (r->test) {
            if (r->side) add_test(&main,r-1,r);
            if (r->side && r->test == p->tests.count) walk(&main,note_tested);
            continue;
        }
        if (p->cg->fragment) { add_color(&main,r->lane,r->width); continue; }
        add_result(&main,r->lane,r->width,r->output,p->output_register[r->output]+r->first);
    }
    /* An output with a single uniform lane is a value of the secondary program. The register behind it is copied as well. */
    for (uint32_t i = 0; i < main.tops.count; ++i) {
        Term *t = main.tops.items[i];
        if (t->kind != TERM_COPY || t->color || t->width > 1 || t->edge || t->first & 1 || (t->in[0].of->kind != TERM_UNIFORM && !(t->constant == CONSTANT_BANK && t->lone)) || !is_whole_output(p,t->first)) continue;
        t->secondary = 1;
        for (uint32_t k = 0; k < i; ++k) {
            Term *y = main.tops.items[k];
            if (y->kind == TERM_COPY && y->width == 1 && y->in[0].of->kind == TERM_COPY && y->in[0].of->in[0].of == t->in[0].of && y->in[0].of->in[0].lane[0] == t->in[0].lane[0]) { t = y->in[0].of; break; }
        }
        Use u = {t,{0},0,0,0,0,0,0,NULL,0};
        Term *copy = copy_of(&main,&u,1);
        Term *old = main.tops.items[i];
        copy->rooted = 1;
        copy->first = old->first;
        old->rooted = 0;
        main.tops.items[i] = copy;
        for (uint32_t k = 0; k < main.roots.count; ++k) if (main.roots.items[k].term == old) main.roots.items[k].term = copy;
    }
    walk(&main,open_join);
    walk(&main,hoist);
    count_users(&main);
    walk(&main,settle_sample);
    walk(&main,settle_test);
    walk(&main,widen_choice);
    walk(&main,settle_choice);
    if (p->cg->fragment) {
        count_users(&main);
        walk(&main,join_conditions);
        walk(&main,settle_dot);
    }
    if (p->cg->fragment) {
        walk(&main,gather_row);
        walk(&main,hoist);
    }
    walk(&main,forget_users);
    if (p->cg->fragment) {
        count_users(&main);
        for (uint32_t i = 0; i < main.tops.count; ++i) fuse_color(&main,main.tops.items[i]);
        walk(&main,forget_users);
        walk(&main,settle_swizzles);
        count_users(&main);
        walk(&main,note_float_sum);
        walk(&main,note_crossing);
        walk(&main,forget_users);
    }
    else {
        walk(&main,tell_users);
        walk(&main,settle_constants);
        walk(&main,pool_constants);
        walk(&main,join_constants);
        walk(&main,join_signs);
        walk(&main,fill_operands);
        walk(&main,forget_users);
    }
    walk(&main,settle_signs);
    /* An output that is computed in the secondary program is a copy. */
    for (uint32_t i = 0; i < main.tops.count; ++i) {
        Term *t = main.tops.items[i];
        if (!t->secondary || t->kind == TERM_COPY) continue;
        if (t->color) cg_fail(p->cg,NULL,"colors of uniforms are not supported");
        Use u = {0};
        u.of = t;
        for (unsigned k = 0; k < t->width; ++k) u.lane[k] = (uint8_t)k;
        Term *copy = copy_of(&main,&u,t->width);
        copy->rooted = 1;
        copy->first = t->first;
        t->rooted = 0;
        main.tops.items[i] = copy;
        for (uint32_t k = 0; k < main.roots.count; ++k) if (main.roots.items[k].term == t) main.roots.items[k].term = copy;
    }
    if (p->cg->fragment) {
        number_queries(&main);
        walk(&main,note_lanes);
        cg_plan(p);
        for (uint32_t i = 0; i < main.tops.count; ++i) arrange_color(&main,main.tops.items[i],p->primary_words);
    }
    walk(&main,find_samples);
    if (main.samples) count_users(&main);
    for (uint32_t i = 0; i < main.tops.count; ++i) {
        if (i+1 < main.tops.count && begins_with_dots(p,main.tops.items[i],main.tops.items[i+1])) {
            Term *a = early_row(main.tops.items[i]), *b = early_row(main.tops.items[i+1]);
            if (a->place < b->place) { uint32_t place = a->place; a->place = b->place; b->place = place; }
        }
        find_early(&main,&early,main.tops.items[i]);
    }
    /* The constants of the innermost sum come first, but those that operations on halves have read before come last. */
    for (unsigned late = 0; late < 2; ++late) for (uint32_t i = main.widened.count; i-- > 0;)
        if (main.widened.items[i]->late == late) add_root(&early,main.widened.items[i],early.tops.count,0);
    if (main.samples) for (uint32_t i = 0; i < early.tops.count; ++i) early.tops.items[i]->place = i;
    for (uint32_t i = 0; i < main.found.count; ++i) main.found.items[i]->issued = 0;
    main.found.count = 0;
    if (early.tops.count) {
        count_users(&early);
        walk(&early,settle_sample);
        walk(&early,settle_choice);
        if (p->cg->fragment) {
            count_users(&early);
            walk(&early,join_conditions);
        }
        walk(&early,forget_users);
        select_stream(&early);
        walk(&early,forget);
    }
    select_stream(&main);
    share_halves(p);
}
