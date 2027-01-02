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

/* What stands for a coordinate in one part of the program. */
typedef struct { Term *of, *twin; unsigned arm; } Twin;
typedef struct {
    Program *p;
    Cg *cg;
    int early;              /* the secondary program */
    LIST(Root) roots;
    LIST(Term *) tops;
    int samples;            /* the program reads textures on its own */
    int finished;           /* the internal registers are assigned */
    LIST(Twin) twins;
    LIST(Term *) tests;     /* those of the statements, in their order */
    LIST(Term *) phantoms;  /* variables that would have been loaded */
    LIST(Term *) widened;   /* constants of halves that are also read as floats */      /* the terms of the roots without repetition */
    LIST(Term *) aside;     /* copies of operands with constants */
    LIST(Term *) trees;     /* terms that are evaluated on their own */
    LIST(Term *) apart;     /* selections that are blocks of their own, in the order of the program */
    LIST(Term *) singles;   /* values of one lane, if there are such selections */
    LIST(Term *) order, leaves;
    LIST(Term *) levels;    /* copies of coordinates, texture levels and biases */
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
    Term *torn, *alpha;     /* a tested color and its last lane, see split_tested */
    uint8_t given;          /* the alpha is computed */
    const Term *tail;       /* the texel of the last lane of a color, when that one is numbered first */
    int failed;
    Term *beside;     /* the half of the last lane of a color that is converted right behind the condition of the other lanes */
    unsigned jumps;   /* selections whose values are computed in blocks */
    int apartly;      /* the registers for pairs are counted as if they were single operations */
    TermList waiting;    /* what follows an operation on two numbers of which only one has been evaluated */
    const Term *asker; /* the operation for which an operand is evaluated */
    int diverged;     /* a condition that is not uniform has decided about a block */
    const Term *factored; /* the last mad of which one factor is copied for both halves */
    Web *factor;
    unsigned gathers; /* pairs of lanes that are copied for an operation */
    unsigned asides;  /* numbers that have made room for others */
    TermList parted;  /* constants of clamps apart from those of other operations */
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
/* A search for a term, or one that begins with it. Every one has its number, and the terms that it has visited know it. */
static Search new_search(const Term *of) {
    Search q = {of,++((Term *)of)->walks};
    return q;
}
static Visit *visit_of(const Term *t) { return &((Term *)t)->visit; }
static Visit *issue_of(const Term *t) { return &((Term *)t)->issue; }
static Visit *plain_of(const Term *t) { return &((Term *)t)->plain; }
static int is_visited(const Visit *v, Search q) { return v->of == q.of && v->walk == q.walk; }
static void note_visit(Visit *v, Search q, const Term *found, unsigned depth) {
    v->of = q.of;
    v->walk = q.walk;
    v->found = found;
    v->depth = depth;
}
/* Whether the search comes here for the first time, or with more steps left than before. */
static int enters(Visit *v, Search q, unsigned depth) {
    if (is_visited(v,q) && v->depth >= depth) return 0;
    note_visit(v,q,NULL,depth);
    return 1;
}
static int is_register(const Select *s, const Term *t) { return term_is_leaf(t) || (t->secondary && !s->early); }
/* What is read from a register, of which there may be internal copies. */
/* A value of a guarded operation, or the one that it may replace. */
/* A test of a uniform that holds an integer or a boolean. */
static int is_switch(const Term *t) { return t->kind == TERM_TEST && t->in[0].of->kind == TERM_UNIFORM && t->in[0].of->base != BASE_FLOAT && t->in[0].of->base != BASE_HALF; }
static int is_guarded(const Term *t) { return t->target && t->target->kind == TERM_GUARD; }
/* The value that an operation behind a test changes. */
static int is_ground(const Term *t) { return is_guarded(t) && t->target->in[1].of == t && !t->target->leave; }
static int is_leaf(const Select *s, const Term *t) { return is_register(s,t) || t->stored; }
/* A copy of a lane into the register of another one, or of both into one of their own, for one operation. */
static int is_gathered(const Term *t) { return t->kind == TERM_COPY && t->gathered == GATHER_TEXELS; }
static int is_texel(const Term *t) { return t->kind == TERM_QUERY || t->kind == TERM_SAMPLE; }
static int is_float_texel(const Use *u) { return u->of->kind == TERM_QUERY && u->of->base == BASE_FLOAT; }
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
/* The words of a value. One that a block takes from a texel has four. */
static unsigned block_words(const Term *t) {
    for (unsigned k = 1; k < t->count && t->kind == TERM_GUARD && t->jump; ++k) if (t->in[k].of->kind == TERM_SAMPLE) return 4;
    return t->width;
}
static Web *leaf_web(Select *s, Term *t) {
    if (t->web) return t->web;
    int half = t->base == BASE_HALF;
    if (t->kind == TERM_SAMPLE && is_guarded(t) && !t->target->web && t->target->jump && !t->shift) { /* the first one of two blocks */
        Term *owner = t->target;
        while (owner->target && !owner->shift && owner->target->kind == TERM_GUARD && owner->target->in[1].of == owner) owner = owner->target; /* later selections change it */
        if (owner->web) ;
        else if (half && owner->color) {
            if (!s->color) {
                s->color = new_web(s,BANK_PA,2,owner);
                s->color->half = s->color->result = 1;
            }
            owner->web = s->color;
        } else {
            owner->web = new_web(s,BANK_NONE,half ? 2 : 4,owner);
            owner->web->half = (uint8_t)half;
        }
        if (t->target->stored && owner->web->half == half) return t->web = owner->web;
    }
    for (Term *x = t; x->target && x->target->stored && !x->shift; x = x->target) { /* the value that a block changes */
        if (x->target->web) return x->target->web;
        if (x->target->kind != TERM_GUARD || (x != t && x->target->in[1].of != x)) break;
    }
    if (t->kind == TERM_SAMPLE) {
        t->web = new_web(s,BANK_NONE,half ? 2 : 4,t);
        t->web->half = (uint8_t)half;
        return t->web;
    }
    for (uint32_t i = 0; i < s->p->webs.count && !s->p->cg->fragment && t->kind == TERM_LITERAL && t->width == 1 && !half; ++i) { /* the bound of two joined clamps may be a number that others read as well */
        Web *w = s->p->webs.items[i];
        if (w->literal && !w->half && w->term && w->term->kind == TERM_LITERAL && w->term->width == 1 && w->term->base == t->base && w->term->bits[0] == t->bits[0]) return t->web = w;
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
    int computed = 0, whole = 1, doubled = 0; /* the whole variable is multiplied */
    if ((t->kind != TERM_MUL && t->kind != TERM_ADD) || t->width != 3 || t->users.count || u->negative || u->absolute || c <= LANE_W ||
        u->lane[0] != LANE_X || u->lane[1] != LANE_Y || u->lane[2] != LANE_Z) return NULL;
    for (unsigned k = 0; k < 2; ++k) {
        const Use *x = t->in+k;
        if (!term_is_leaf(x->of)) {
            if (t->kind != TERM_MUL || x->negative || x->absolute || (x->of->width == 1 && !term_is_pair(x->of) && x->of->kind != TERM_DOT)) return NULL;
            computed = 1;
            doubled |= x->of->kind == TERM_DOT || x->of->width == 3;
            continue;
        }
        if (x->negative || x->absolute || (x->of->kind != TERM_INPUT && x->of->kind != TERM_UNIFORM)) return NULL;
        for (unsigned l = 0; l < 3; ++l) if (x->lane[l] != l) return NULL;
        whole &= t->place < s->p->graph->nodes.count && s->p->graph->nodes.items[t->place].width == x->of->width;
    }
    if (computed && (only_uniforms(t) || (!whole && !doubled))) return NULL;
    for (unsigned k = 0; k < 2 && computed; ++k) { /* three lanes of a product of uniforms with a number are multiplied first */
        const Term *x = t->in[k].of, *y = t->in[1-k].of;
        if (x->width == 3 && !term_is_leaf(x) && only_uniforms(x) && y->width == 1 && !term_is_leaf(y) && y->kind != TERM_DOT) return NULL;
    }
    if (t->kind == TERM_ADD && c == LANE_0 && only_uniforms(t)) return NULL;
    if (t->kind == TERM_ADD && c != LANE_1 && (c != LANE_0 || !only_uniforms(t->in[1].of))) return NULL;
    Term *n = NEW(s->cg,Term);
    *n = *t;
    n->width = 4;
    n->live = 15;
    n->in[0].lane[3] = (uint8_t)(t->kind == TERM_MUL ? c : LANE_0);
    n->in[1].lane[3] = (uint8_t)(t->kind == TERM_MUL ? LANE_1 : c);
    if (computed) n->whole = 1; /* in an internal register */
    else settle_row(s,n);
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
    uint32_t bits[4] = {0};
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
/* Whether lanes of a variable go to the same lanes of an output. */
static int stays_in_lane(const Select *s, const Use *u, unsigned width, unsigned at) {
    if (s->p->cg->fragment || (u->of->kind != TERM_INPUT && u->of->kind != TERM_UNIFORM) || u->negative || u->absolute) return 0;
    for (unsigned l = 0; l < width; ++l) if (u->lane[l] != at+l) return 0;
    return 1;
}
static int repeats_beside(const Select *s, const Result *r);
static int goes_up(const Select *s, const Result *r);
/* A copy of some lanes of an output stays one when a computed value has the other lane of a register pair that it shares. */
static int is_beside_value(const Select *s, unsigned width, unsigned output, unsigned first) {
    const Result *r = result_of(s->p,output);
    unsigned at = first-s->p->output_register[output];
    int computed = 0;
    if (!r || r->first || width >= r->width) return 0;
    for (unsigned l = 0; l < r->width; ++l) computed |= !term_is_leaf(r->lane[l].of);
    if (!computed || (repeats_beside(s,r) && goes_up(s,r))) return 0; /* or when the other lanes are copies of one number */
    for (unsigned l = at; l < at+width; ++l) {
        unsigned other = l^1u;
        if (other >= at && other < at+width) continue;
        if (other >= r->width || term_is_leaf(r->lane[other].of)) return 0;
    }
    return 1;
}
/* The last lane beside the copies of one number, which comes behind them. */
static int ends_copies(const Select *s, const Use *u, unsigned width, unsigned output, unsigned first) {
    const Result *r = result_of(s->p,output);
    return r && width == 1 && first == s->p->output_register[output]+3u && stays_in_lane(s,u,1,3) && repeats_beside(s,r) && goes_up(s,r);
}
/* The other lane of the register pair is computed from the same attribute, in its register. */
static int changes_beside(const Select *s, const Use *u, unsigned width, unsigned output, unsigned first) {
    const Result *r = result_of(s->p,output);
    unsigned at = (first-s->p->output_register[output])^1u;
    if (width > 1 || !r || at < r->first || at >= (unsigned)r->first+r->width || u->of->kind != TERM_INPUT) return 0;
    const Term *t = r->lane[at-r->first].of;
    for (unsigned k = 0; k < t->count && !term_is_leaf(t); ++k) if (t->in[k].of == u->of) return 1;
    return 0;
}
/* Whether the position is computed from this vector. */
static int is_vector_of(const Program *p, const Term *t) {
    for (uint32_t i = 0; i < p->results.count; ++i) for (unsigned l = 0; l < p->results.items[i].width; ++l) {
        const Term *x = p->results.items[i].lane[l].of;
        for (; x; x = x->kind == TERM_MAD && x->width == 4 ? x->in[2].of : NULL) for (unsigned k = 0; k < 2 && k < x->count; ++k)
            if (x->in[k].of == t && ((x->kind == TERM_DOT && x->lanes == 4) || ((x->kind == TERM_MUL || x->kind == TERM_MAD) && x->width == 4 && is_even(x->in+k,4)))) return 1;
    }
    return 0;
}
static int repeats_beside(const Select *s, const Result *r);
static int goes_up(const Select *s, const Result *r);
/* Whether an output begins with the first two lanes of an attribute. */
static int copies_attribute(const Select *s) {
    for (uint32_t i = 0; i < s->p->results.count; ++i) {
        const Result *r = s->p->results.items+i;
        if (r->width > 1 && !r->first && r->lane[0].of->kind == TERM_INPUT && r->lane[1].of == r->lane[0].of && !r->lane[0].lane && r->lane[1].lane == 1 && !r->lane[0].negative && !r->lane[1].negative && !r->lane[0].absolute && !r->lane[1].absolute) return 1;
    }
    return 0;
}
static void add_result(Select *s, const Ref *lanes, unsigned width, unsigned output, unsigned first) {
    if (width == 1 && lanes->of->torn == 5) { add_root(s,lanes->of,output,first-1); return; }
    if (!s->p->cg->fragment && width == 4 && lanes[2].of->kind == TERM_JOIN && lanes[2].of->secondary && lanes[2].of->beside_last) { /* a uniform color, see join_uniform_color. Its second half waits behind the copies of attributes */
        for (unsigned l = 0; l < 4; l += 2) {
            Use half = term_use(s->p,lanes+l,2);
            Term *t = copy_of(s,&half,2);
            t->edge = (uint8_t)(l && copies_attribute(s) ? 4 : 1);
            t->inner = (uint8_t)(l > 0);
            add_root(s,t,output,first+l);
        }
        return;
    }
    if (literal_run(lanes,width) == width) { add_literals(s,lanes,width,output,first,result_of(s->p,output)->width == width); return; }
    Use u = term_use(s->p,lanes,width);
    if (u.of->kind == TERM_JOIN && u.of->width == width && !only_uniforms(u.of)) {
        /* The sign of all lanes is taken when they are together. */
        int same = lanes[0].negative || lanes[0].absolute;
        for (unsigned i = 0; i < width; ++i) same = same && term_is_scalar(lanes[i].of) && lanes[i].negative == lanes[0].negative && lanes[i].absolute == lanes[0].absolute;
        if (same) {
            Ref plain[4];
            for (unsigned i = 0; i < width; ++i) plain[i] = (Ref){lanes[i].of,lanes[i].lane,0,0,0,0};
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
    if (u.of->kind == TERM_JOIN && !s->p->cg->fragment && u.of->width == width && is_plain(&u,width) && is_vector_of(s->p,u.of)) { add_root(s,copy_of(s,&u,width),output,first); return; }
    if (u.of->kind == TERM_JOIN && !u.negative && !u.absolute && !u.of->rooted && u.of->width == width && is_plain(&u,width) && !only_uniforms(u.of)) {
        const Result *own = result_of(s->p,output);
        for (unsigned i = 0, n; i < width; i += n) {
            const Ref *r = lanes+i;
            if (!i && width == 4 && own && repeats_beside(s,own) && goes_up(s,own)) {
                Use two = term_use(s->p,lanes,2);
                add_result(s,lanes+2,1,output,first+2);
                add_root(s,copy_of(s,&two,2),output,first);
                n = 3;
                continue;
            }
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
        if (term_is_choice(u.of) && width > 1 && !only_uniforms(u.of) && !u.negative && !u.absolute) { /* it is selected in an internal register */
            Term *t = copy_of(s,&u,width);
            t->in[0].unified = 0;
            add_root(s,t,output,first);
            return;
        }
        settle_row(s,u.of);
        add_root(s,u.of,output,first);
        return;
    }
    Term *wide = width == 4 ? widen_operation(s,&u) : NULL;
    if (wide) { add_root(s,wide,output,first); return; }
    int variable = (u.of->kind == TERM_INPUT || u.of->kind == TERM_UNIFORM) && !u.negative && !u.absolute && width > 1 && (!(first & 1) || (!s->p->cg->fragment && !s->early && width > 2 && first == s->p->output_register[output] && is_plain(&u,width))), odd = variable && first & 1;
    int begin = first == s->p->output_register[output];
    int edge = variable && is_plain(&u,width), stays = !edge && stays_in_lane(s,&u,width,first-s->p->output_register[output]) && is_beside_value(s,width,output,first) && !changes_beside(s,&u,width,output,first), begins = variable && begin && !edge && width > 2 && !has_constant(&u,width) && is_plain(&u,2);
    for (unsigned i = 0; i < width;) {
        uint8_t lane[4] = {(uint8_t)i,(uint8_t)(i+1),0,0};
        unsigned n = (edge && width > 2) || begins ? (width-i < 2 ? 1 : 2) : width;
        if (odd) n = (first+i) & 1 || i+1 == width ? 1 : 2; /* the pairs are those of the output */
        Use half = n == width ? u : term_pick(&u,lane,n);
        Term *t = variable && !edge && !(begins && !i) ? copied_before(s,&half,n,(first+i) & 1) : NULL;
        if (t) { add_root(s,t,output,first+i); i += n; continue; }
        t = copy_of(s,&half,n);
        t->edge = (uint8_t)(stays ? 2 : edge || (begins && !i) ? 1 : ends_copies(s,&u,width,output,first) ? 3 : 0);
        if (!begin && t->edge) for (uint32_t k = 0; k < s->roots.count; ++k) { /* stays behind a swizzled copy that begins the output */
            const Term *x = s->roots.items[k].term;
            if (s->roots.items[k].output == output && s->roots.items[k].first == s->p->output_register[output] && x->kind == TERM_COPY && !x->edge && x->width == 2 && x->in[0].of->kind == TERM_INPUT) t->edge = 0;
        }
        t->inner = (uint8_t)!begin;
        if (!s->p->cg->fragment && !t->edge && t->kind == TERM_COPY && u.of->kind == TERM_INPUT) t->in[0].unified = 0; /* it reads the loaded attribute when there is one */
        add_root(s,t,output,first+i);
        i += n;
    }
}

/* Operations that deliver halves. */
static int is_half(const Term *t) { return t->half; }
static void make_color(Term *t) { t->color = t->half = 1; }
static int is_function(const Term *t) { return t->kind >= TERM_RCP && t->kind <= TERM_EXP; }
static unsigned words_read(const Select *s, const Term *x);
static int has_half_form(const Term *t) { return term_is_pair(t) || term_is_choice(t) || t->kind == TERM_TEST || term_is_mask(t) || t->kind == TERM_MAD || t->kind == TERM_FRACTION || (t->kind == TERM_DOT && (t->lanes > 2 || (t->base == BASE_HALF && t->in[0].of->base == BASE_HALF && t->in[1].of->base == BASE_HALF))); }

/* A value with two lanes in every unified register. */
static int holds_half(const Select *s, const Term *t) {
    if (is_leaf(s,t)) return t->base == BASE_HALF;
    return !t->color && t->base == BASE_HALF && (t->half || is_function(t));
}
/* Operations on halves are done in that format unless a float has to be loaded for it. */
static int is_even(const Use *u, unsigned width);
static int in_order(const Use *u, unsigned width);
static int is_mapped(const Term *join);
static int takes_halves(const Term *t) {
    if (t->base != BASE_HALF || !(has_half_form(t) || is_function(t) || t->kind == TERM_ONE)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (t->in[k].of->base != BASE_HALF) return 0;
    return 1;
}
enum { FORMED_FLOAT = 2 };
/* A pair of halves lies in an internal register when an operation on floats reads one of its lanes. */
static int is_float_pair(const Select *s, const Term *x) {
    if (!x->paired || !holds_half(s,x)) return 0;
    for (uint32_t i = 0; i < x->users.count; ++i) {
        const Term *y = x->users.items[i];
        if (y->formed == FORMED_FLOAT) return 1;
    }
    return 0;
}
/* The product or sum of both lanes of a pair is computed beside the copy of a variable, which only operations on floats can be. */
static int joins_move(const Select *s, const Term *t) {
    const Term *x = t->in[0].of;
    if (!s->p->cg->fragment || s->early || (t->kind != TERM_MUL && t->kind != TERM_ADD) || t->width != 1 || t->base != BASE_HALF || t->in[1].of != x || !x->paired || !holds_half(s,x)) return 0;
    for (; !t->color; t = t->users.items[0]) if (t->users.count != 1) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (t->in[k].of->kind == TERM_INPUT && t->in[k].of->base == BASE_FLOAT && t->width == 4) return 1;
    return 0;
}
/* The varying is the second operand of an operation on halves when it cannot change places with the first one. */
static int is_second_half(const Select *s, const Term *t) {
    const Use *a = t->in, *b = t->in+1;
    if (t->base != BASE_HALF || !s->p->cg->fragment || s->early || t->color || t->secondary || !(term_is_pair(t) || t->kind == TERM_MAD || t->kind == TERM_DOT) || (t->kind == TERM_DOT ? t->lanes : t->width) < 2) return 0;
    if (b->of->kind != TERM_INPUT || b->of->base != BASE_FLOAT) return 0;
    if (is_uniform(a->of) || only_uniforms(a->of)) return a->of->base == BASE_HALF && a->of->kind != TERM_LITERAL && a->lane[0] != a->lane[1];
    return t->kind == TERM_ADD && a->negative && is_leaf(s,a->of) && (a->of->base == BASE_HALF || a->of->common);
}
/* Whether a texel of halves is below t. */
static int reaches_half_texel(const Term *t, Search q) {
    if (is_texel(t)) return t->base == BASE_HALF;
    if (term_is_leaf(t)) return 0;
    if (!enters(visit_of(t),q,0)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (reaches_half_texel(t->in[k].of,q)) return 1;
    return 0;
}
static int holds_texel(const Term *t) { return reaches_half_texel(t,new_search(t)); }
/* A varying that several operations read as halves is loaded once, unless each of them reads the same texel beside it, which is
 * loaded then, or none does. The factors of a multiply-add are read by one of them. */
static void note_common(Select *s, Term *x) {
    unsigned n = 0, texels = 0;
    int kept = 0;
    const Use *partner = NULL;
    if (x->kind != TERM_INPUT || x->base != BASE_FLOAT) return;
    for (uint32_t i = 0; i < x->users.count; ++i) {
        const Term *y = x->users.items[i];
        const Use *own = NULL;
        if (y->base != BASE_HALF && !y->color) continue;
        int first = 1;
        for (uint32_t j = 0; j < i; ++j) first = first && x->users.items[j] != y;
        if (!first) continue;
        n += y->kind == TERM_MAD ? (unsigned)(y->in[0].of == x || y->in[1].of == x)+(y->in[2].of == x) : 1;
        if (y->kind == TERM_DOT && y->in[0].of == y->in[1].of) { ++n; kept = 1; }
        kept |= y->color || !(term_is_pair(y) || y->kind == TERM_MAD || y->kind == TERM_DOT) || (y->in[1].of == x && is_second_half(s,y));
        for (unsigned k = 0; k < y->count; ++k) {
            const Use *u = y->in+k;
            if (u->of == x || !holds_texel(u->of)) continue;
            kept |= !is_texel(u->of) || own;
            own = u;
        }
        texels += own != NULL;
        for (unsigned l = 0; own && partner && l < term_reads(y); ++l) kept |= own->of != partner->of || own->lane[l] != partner->lane[l];
        for (unsigned k = 0; own && k < y->count; ++k) kept |= y->in[k].of != x && y->in[k].of != own->of && y->in[k].of->kind != TERM_LITERAL;
        if (own) partner = own;
    }
    x->common = n > 1 && (kept || (texels && texels < n));
}
/* A literal of halves that an operation on floats converts itself: a constant of the hardware, a vector, and one that it reads twice. */
static int is_loaded_literal(const Term *t, unsigned k) {
    const Use *u = t->in+k;
    uint32_t bits = u->of->bits[u->lane[0] <= LANE_W ? u->lane[0] : 0];
    if (!(term_is_pair(t) || t->kind == TERM_MAD || t->kind == TERM_DOT) || u->lane[0] > LANE_W) return 0;
    for (unsigned l = 1; l < term_reads(t); ++l) if (u->lane[l] <= LANE_W && u->of->bits[u->lane[l]] != bits) return 1;
    for (unsigned j = 0; j < t->count && t->kind == TERM_MAD; ++j) if (j != k && t->in[j].of->kind == TERM_LITERAL && t->in[j].lane[0] <= LANE_W && t->in[j].of->bits[t->in[j].lane[0]] == bits) return 1;
    return !bits || (bits == 0x3f800000u && t->width > 1);
}
/* Whether the last lane of a color lies in an internal register when its others are put in front of it: it comes from a whole
 * vector, or from a varying that is loaded because an operation reads another vector where it lies. */
static int holds_last(const Select *s, const Term *join) {
    const Term *x = join->count ? join->in[join->count-1].of : NULL;
    if (!x || x->width != 4) return 0;
    if (!is_leaf(s,x)) return 1;
    for (uint32_t i = 0; i < x->users.count && x->kind == TERM_INPUT; ++i) {
        const Term *y = x->users.items[i];
        for (unsigned k = 0; k < y->count && term_is_pair(y); ++k) if (y->in[k].of != x && y->in[k].of->kind == TERM_INPUT && y->in[k].of->base == BASE_FLOAT && !is_even(y->in+k,y->width)) return 1;
    }
    return 0;
}
/* Whether t is computed from x. */
static int comes_from(const Term *t, const Term *x, unsigned depth) {
    if (t == x) return 1;
    if (!depth || term_is_leaf(t)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (comes_from(t->in[k].of,x,depth-1)) return 1;
    return 0;
}
/* Whether a sum of three lanes loads the uniform x, of which the dot product t takes the copy: that of the light in a half vector. */
static int is_loaded_for(const Select *s, const Term *x, const Term *t) {
    if (!s->p->cg->fragment || s->early || t->kind != TERM_DOT || t->lanes != 3 || x->kind != TERM_UNIFORM || x->width < 3) return 0;
    for (unsigned k = 0; k < 2; ++k) if (t->in[k].negative || t->in[k].absolute) return 0; /* one of halves has no signs */
    for (uint32_t i = 0; i < x->users.count; ++i) {
        const Term *y = x->users.items[i];
        if (y == t || y->width != 3 || y->base != BASE_FLOAT || y->secondary || (y->kind != TERM_ADD && y->kind != TERM_MAD) || comes_from(y,t,12)) continue;
        if (y->kind == TERM_MAD ? y->in[2].of == x && in_order(y->in+2,3) : (y->in[0].of == x || y->in[1].of == x) && in_order(y->in,3) && in_order(y->in+1,3)) return 1;
    }
    return 0;
}
static void choose_format(Select *s, Term *t) {
    unsigned halves = 0, floats = 0, values = 0, n = t->kind == TERM_MAD ? 2 : t->count;
    int main = t->base == BASE_HALF && s->p->cg->fragment && !s->early && !t->secondary;
    if (t->formed || is_register(s,t)) return;
    t->formed = 1;
    if (s->early && s->p->cg->fragment && t->base == BASE_HALF && term_is_pair(t)) { /* a product of halves loads its uniforms first */
        int floats = 0, numbers = 0;
        for (unsigned k = 0; k < 2; ++k) {
            floats += t->in[k].of->kind == TERM_UNIFORM && t->in[k].of->base == BASE_FLOAT && !t->in[k].negative && !t->in[k].absolute;
            numbers += t->in[k].of->kind == TERM_LITERAL && t->in[k].of->base == BASE_HALF;
        }
        if (floats == 1 && numbers == 1) {
            for (unsigned k = 0; k < 2; ++k) if (t->in[k].of->kind == TERM_UNIFORM) {
                Term *y = copy_of(s,t->in+k,t->width);
                y->moves = 1;
                y->base = BASE_FLOAT;
                y->formed = FORMED_FLOAT;
                t->in[k] = plain_use(y);
            }
            t->half = 1;
            return;
        }
    }
    for (unsigned k = 0; k < t->count; ++k) choose_format(s,t->in[k].of);
    if (t->color) return;
    if (s->early && s->p->cg->fragment && t->base == BASE_HALF && t->kind == TERM_MUL && t->width > 1) for (unsigned k = 0; k < 2; ++k) { /* a computed product of uniforms is scaled where it lies */
        const Term *x = t->in[k].of, *u = t->in[!k].of;
        if (u->kind == TERM_LITERAL && u->base == BASE_HALF && !term_is_leaf(x) && x->kind == TERM_MUL && x->base == BASE_FLOAT && !is_half(x)) { t->half = 1; return; }
    }
    if (t->kind == TERM_ONE && t->width == 4 && t->base == BASE_HALF && s->p->cg->fragment && (s->early || t->secondary) && t->in[0].of->kind == TERM_LITERAL && t->in[0].of->base == BASE_HALF) { t->half = 1; return; } /* a literal that is completed for a row of halves */
    if (joins_move(s,t)) { t->lifted = 1; return; }
    for (unsigned k = term_is_choice(t); k < n; ++k) {
        const Term *x = t->in[k].of;
        if (x->kind == TERM_LITERAL) continue;
        if (is_float_pair(s,x)) continue;
        values += main && !is_leaf(s,x) && !x->secondary;
        if (main && (x->common || (k == 1 && is_second_half(s,t)))) { ++halves; continue; }
        halves += (unsigned)holds_half(s,x) | x->lifted;
        if (is_texel(x) && x->base == BASE_FLOAT && t->base == BASE_HALF) ++halves; /* it is in an internal register anyway */
        else floats += is_leaf(s,x) && x->base == BASE_FLOAT && !is_loaded_for(s,x,t);
    }
    if (term_is_choice(t) && t->base == BASE_HALF && t->in[1].of->kind == TERM_LITERAL && t->in[2].of->kind == TERM_LITERAL) halves = 1;
    if (t->kind == TERM_JOIN && t->base == BASE_HALF && s->p->cg->fragment && is_mapped(t)) { /* a function of every lane of halves */
        t->half = 1;
        for (uint32_t i = 0; i < t->users.count && t->half; ++i) t->half = (uint8_t)takes_halves(t->users.items[i]);
        for (unsigned k = 0; k < t->count && t->half; ++k) t->half = (uint8_t)holds_half(s,t->in[k].of->in[0].of);
        return;
    }
    if (main && t->kind == TERM_MAD && t->width == 1 && t->in[2].of->kind == TERM_INPUT && t->in[2].of->base == BASE_FLOAT && !t->in[2].of->common) ++floats;
    if (main && !floats && values && (term_is_pair(t) || t->kind == TERM_FRACTION)) halves = 1;
    for (uint32_t i = 0; i < t->users.count && s->p->cg->fragment && !s->early && !t->secondary && t->base == BASE_FLOAT && halves && !floats && t->width == 3 && term_is_pair(t); ++i) { /* a vector of floats takes the product of a float, which is computed as one */
        const Term *y = t->users.items[i];
        for (unsigned k = 0; k < 2; ++k) floats += y->kind == TERM_JOIN && y->base == BASE_FLOAT && y->width == 4 && !holds_last(s,y) && (y->in[y->count-1].of->kind != TERM_UNIFORM || (y->users.count && y->users.items[0]->kind == TERM_MUL)) && !is_leaf(s,t->in[k].of) && t->in[k].of->base == BASE_FLOAT && !holds_half(s,t->in[k].of);
    }
    if (s->p->cg->fragment && !s->early && !t->secondary && t->base == BASE_FLOAT && halves && !floats && t->width == 3) { /* a product of a color and a half to which a constant is added */
        if (t->kind == TERM_MAD && (t->in[2].of->kind == TERM_LITERAL || t->in[2].of->kind == TERM_UNIFORM) && is_even(t->in+2,3)) ++floats;
    }
    t->half = halves && !floats && (has_half_form(t) || t->kind == TERM_ONE);
    for (unsigned k = 0; k < s->cg->hints.floated && (main || ((t->kind == TERM_DOT || ((t->kind == TERM_MUL || t->kind == TERM_MAD) && t->width > 2)) && s->p->cg->fragment && !s->early && !t->secondary)) && t->half; ++k) if (s->cg->hints.floats[k] == term_key(t) && !(s->cg->hints.refused>>k & 1)) {
        t->half = 0;
        t->floated = (uint8_t)(k+1);
        t->kept = t->kind == TERM_MUL; /* as those of halves */
        for (unsigned j = 0; j < 2 && t->kept; ++j) if (t->in[j].of->kind == TERM_RSQ && t->in[j].of->users.count < 2) {
            t->in[j].of->base = BASE_FLOAT;
            t->in[j].of->within = 1;
        }
        for (unsigned j = 0; j < 2; ++j) if (t->in[j].of->half && t->in[j].of->kind == TERM_MAD && !is_leaf(s,t->in[j].of)) t->in[j].of->within = 1;
    }
    if (!t->half && has_half_form(t)) t->formed = FORMED_FLOAT;
    if (!t->half) for (unsigned k = 0; k < t->count; ++k) { /* the literals are floats then */
        Use *u = t->in+k;
        if (u->of->kind != TERM_LITERAL || u->of->base != BASE_HALF || (main && is_loaded_literal(t,k))) continue;
        Ref lane[4];
        for (unsigned l = 0; l < u->of->width; ++l) lane[l] = term_literal(s->p,BASE_FLOAT,u->of->bits[l]);
        u->of = term_use(s->p,lane,u->of->width).of;
    }
}

static Term *copy_of(Select *s, const Use *u, unsigned width);
/* A dot product of two lanes of halves has a third one, which the second operand gets from a product with one. */
/* A factor of two lanes that names a constant beside a value is put together in registers. */
static void store_filled(Select *s, Term *t) {
    if (!s->p->cg->fragment || s->early || is_register(s,t) || t->kind != TERM_MAD || t->width != 2 || t->live != 3 || is_half(t)) return;
    for (unsigned k = 0; k < 3; ++k) {
        Use *u = t->in+k;
        if (u->of->kind == TERM_LITERAL || u->of->base != BASE_FLOAT || only_uniforms(u->of) || !has_constant(u,2)) continue;
        Term *y = copy_of(s,u,2);
        y->in[0].unified = 1;
        if (!term_is_leaf(u->of)) u->of->split = 1;
        y->in[0].negative = y->in[0].absolute = 0;
        y->formed = FORMED_FLOAT;
        y->stored = y->split = 1;
        y->web = new_web(s,BANK_NONE,2,y);
        Use v = plain_use(y);
        v.negative = u->negative;
        v.absolute = u->absolute;
        v.unified = 1;
        *u = v;
    }
}
/* Whether the second operand of a dot product of three lanes can be read like this. */
static int is_dot_factor(const Use *u) {
    const uint8_t lane[4] = {u->lane[0],u->lane[1],u->lane[2],LANE_1}; /* a product with zero fills the operation */
    return !has_constant(u,3) && cg_swizzle(cg_second_swizzles,lane,4);
}
static void extend_dot(Select *s, Term *t) {
    if (s->p->cg->fragment && !is_register(s,t) && t->kind == TERM_DOT && t->half && t->lanes == 3 && has_constant(t->in+1,3) && !t->in[1].negative && !t->in[1].absolute && !only_uniforms(t)) { /* the second operand of halves cannot name a constant */
        Term *y = copy_of(s,t->in+1,3);
        y->base = BASE_HALF;
        y->half = y->formed = 1;
        y->stored = y->split = 1;
        y->web = new_web(s,BANK_NONE,2,y);
        y->web->half = 1;
        y->web->chained = 1; /* it takes what the other values leave */
        t->in[1] = plain_use(y);
        t->in[1].unified = 1;
        t->extended = 1; /* the factors keep their order */
        return;
    }
    if (s->p->cg->fragment && !is_register(s,t) && t->kind == TERM_DOT && !t->half && t->lanes == 3 && !only_uniforms(t) && !is_dot_factor(t->in) && !is_dot_factor(t->in+1) &&
        !t->in[1].negative && !t->in[1].absolute && t->in[0].of->kind != TERM_LITERAL && t->in[1].of->kind != TERM_LITERAL) { /* only one of them can name a constant or take its lanes in any order */
        Term *y = copy_of(s,t->in+1,3);
        if (y->kind == TERM_COPY) y->moves = 1;
        const Term *first = t->in[0].of, *second = y->in[0].of; /* variables that other operations read as well are loaded for all */
        y->in[0].unified = !(term_is_leaf(second) && second->users.count > 1);
        t->in[1] = plain_use(y);
        t->in[0].unified = !(term_is_leaf(first) && first->users.count > 1);
        return;
    }
    if (is_register(s,t) || t->kind != TERM_DOT || !t->half || t->lanes != 2) return;
    Use u = t->in[1];
    u.lane[2] = LANE_1;
    Term *y = copy_of(s,&u,3);
    y->base = BASE_HALF;
    y->half = y->formed = 1;
    y->in[0].unified = 0;
    if (only_uniforms(u.of)) y->secondary = 1;
    t->in[1] = (Use){y,{LANE_X,LANE_Y,LANE_Z,LANE_X},0,0,0,0,0,0,NULL,0,0};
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
        *u = (Use){y,{0,1,2,3},u->negative,u->absolute,0,0,0,0,NULL,0,0};
    }
}

/* A uniform that the secondary program turned into halves, or a constant of them. */
static int is_packed_leaf(const Select *s, const Term *t) {
    if (t->base != BASE_HALF) return 0;
    return t->kind == TERM_LITERAL || (t->kind == TERM_COPY && t->secondary && (is_leaf(s,t->in[0].of) || (t->in[0].of->kind == TERM_JOIN && only_uniforms(t))));
}
/* The same or an operation on them. */
static int is_packed_value(const Select *s, const Term *t) { return is_packed_leaf(s,t) || (t->base == BASE_HALF && (term_is_pair(t) || t->kind == TERM_MAD)); }
/* A product of uniforms joins a sum of halves. The first source cannot name a uniform, so it reads a copy in the primary registers. */
static void copy_factor(Select *s, Term *t) {
    Use *a = t->in, *b = t->in+1;
    if (!is_leaf(s,t->in[2].of)) {
        Use x = *a;
        *a = *b;
        *b = x;
        b->negative = a->negative;
        a->negative = 0;
    }
    int lane = is_even(a,t->width);
    if (a->absolute || a->negative || (!lane && !in_order(a,t->width)) || (lane && a->lane[0] > LANE_Y)) return;
    Use u = {a->of,{LANE_X,LANE_Y,LANE_Z,LANE_W},0,0,0,0,0,0,NULL,0,0};
    Term *y = copy_of(s,&u,lane ? 2 : 4);
    y->base = BASE_HALF;
    y->place = t->place;
    y->moves = lane ? 2 : 0;
    y->half = y->formed = y->direct = 1;
    y->in[0].unified = 1;
    a->of = y;
}
/* Two operands that lie in unified registers from the start change places. */
static int is_block_result(const Term *t) { return t->kind == TERM_GUARD && t->jump; }
static void exchange_halves(Select *s, Term *t) {
    if (t->extended) return;
    if (!s->early && s->p->cg->fragment && t->kind == TERM_MAD && t->half && t->base == BASE_HALF && t->width > 2 && only_uniforms(t->in[0].of) && only_uniforms(t->in[1].of)) { copy_factor(s,t); return; }
    if (s->early && s->p->cg->fragment && t->half && !t->color && (t->kind == TERM_MUL || t->kind == TERM_ADD || t->kind == TERM_MAD) && is_packed_value(s,t->in[0].of) && is_packed_value(s,t->in[1].of)) {
        Use u = t->in[0];
        if (u.negative || u.absolute || (t->in[1].negative && (t->kind != TERM_MAD || t->minus))) return;
        u.negative = t->in[1].negative; /* the sign stays with the second one */
        t->in[0] = t->in[1];
        t->in[0].negative = 0;
        t->in[1] = u;
        t->reversed ^= 1;
        return;
    }
    if (!t->half || is_register(s,t) || !(t->kind == TERM_MUL || t->kind == TERM_ADD || t->kind == TERM_DOT || t->kind == TERM_MAD)) return;
    Use *a = t->in, *b = t->in+1, x = *a;
    if (t->kind == TERM_DOT && t->color && s->color && s->color->held && ((is_leaf(s,a->of) && a->of->web == s->color) || (is_leaf(s,b->of) && b->of->web == s->color))) return;
    if (t->kind == TERM_MAD && !is_uniform(a->of) != !is_uniform(b->of)) { /* the first source names no uniform */
        if (is_uniform(b->of)) return;
        if (holds_half(s,a->of) && holds_half(s,b->of)) { *a = *b; *b = x; return; }
    }
    if (t->kind == TERM_MAD) {
        int leaf = is_leaf(s,a->of), other = is_leaf(s,b->of);
        if (s->p->cg->fragment && t->width == 4 && (has_constant(a,4) || has_constant(b,4))) return; /* copies select the constants */
        if (s->p->cg->fragment && leaf != other && (t->color || t->base == BASE_HALF) && !holds_half(s,t->in[2].of) && is_leaf(s,t->in[2].of) && !t->in[2].negative) { /* beside a float they keep their order */
            return;
        }
        if (s->p->cg->fragment && leaf && other && b->negative && !a->negative && !a->absolute && !b->absolute && t->width > 1 && !is_even(a,t->width) && holds_half(s,a->of) && holds_half(s,b->of) && !holds_half(s,t->in[2].of)) {
            x.negative = 1; /* the sign stays with the second one */
            *a = *b;
            a->negative = 0;
            *b = x;
            return;
        }
        if (leaf && holds_half(s,a->of) && !holds_half(s,b->of) && !is_uniform(b->of) && s->p->cg->fragment) {
            const Term *c = t->in[2].of;
            if (t->base == BASE_HALF && !(is_leaf(s,c) && holds_half(s,c) && !is_uniform(c) && !c->secondary)) return;
            *a = *b;
            *b = x;
            return;
        }
        if (t->width > 2 && s->p->cg->fragment && t->base == BASE_HALF) { /* one lane of a varying stays where it is beside a computed value or below a computed sum */
            const Use *one = is_even(a,t->width) ? a : is_even(b,t->width) ? b : NULL;
            if (one && one->of->kind == TERM_INPUT && one->of->base == BASE_HALF && (leaf != other || (leaf && other && !is_leaf(s,t->in[2].of)))) return;
        }
        if (t->width > 2 && leaf && other && s->p->cg->fragment && t->base == BASE_HALF && a->of->width == 1 && a->of->kind != TERM_LITERAL && is_even(a,t->width) && (b->of->kind == TERM_INPUT || b->of->kind == TERM_UNIFORM) && in_order(b,t->width) && !a->negative && !b->negative && !a->absolute && !b->absolute) { *a = *b; *b = x; return; }
        if (t->width > 1 && other && is_even(a,t->width)) return;
        if (!leaf && !other) return;
        const Term *y = leaf ? b->of : a->of;
        if (leaf != other && (y->users.count > 1 || y == t->in[2].of)) return;
    }
    if (!holds_half(s,a->of) || !holds_half(s,b->of) || a->negative || a->absolute || (t->kind == TERM_DOT && t->lanes == 3 && t->width == 4)) return;
    if ((t->kind == TERM_MUL || t->kind == TERM_ADD) && !b->negative && !b->absolute && (is_block_result(a->of) || is_block_result(b->of))) { /* what a block has computed follows a vector and precedes one lane or a uniform */
        const Use *other = is_block_result(a->of) ? b : a;
        int behind = t->width > 1 && is_leaf(s,other->of) && !is_uniform(other->of) && other->of->kind != TERM_LITERAL && !is_even(other,t->width) && b->of != a->of;
        if (behind != (other == a)) { *a = *b; *b = x; }
        return;
    }
    if (t->kind == TERM_MAD ? a->of->kind == TERM_LITERAL || b->of->kind == TERM_LITERAL : is_leaf(s,a->of) || is_gathered(a->of) ? !is_leaf(s,b->of) : is_uniform(b->of) || t->width < 2 || !is_even(b,t->width)) return;
    if (t->kind == TERM_MUL && a->of->kind == TERM_MUL && s->p->cg->fragment && !is_leaf(s,a->of) && !is_leaf(s,b->of)) return; /* a chain of products */
    if (b->absolute && t->base == BASE_HALF) return;
    if (t->kind == TERM_MUL && t->base == BASE_FLOAT && t->width > 2 && s->p->cg->fragment && !s->early && is_texel(a->of) && is_leaf(s,a->of) && b->of->kind == TERM_MUL && is_leaf(s,b->of) && is_even(b,t->width)) return; /* a light map that a number of the secondary program scales */
    if (t->kind == TERM_MUL && t->base == BASE_HALF && !is_leaf(s,a->of) && !is_gathered(a->of) && is_leaf(s,b->of)) return;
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
    t->in[0] = (Use){term_constants(s->p,BASE_HALF,bits,repeated ? 2 : 4),{LANE_X,LANE_Y,repeated ? LANE_X : LANE_Z,repeated ? LANE_Y : LANE_W},0,0,1,0,0,0,NULL,0,0};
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
        if (!is_leaf(s,t) || t->base != BASE_FLOAT || (t->kind != TERM_INPUT && t->kind != TERM_UNIFORM && t->kind != TERM_LITERAL) || lanes[l].negative || lanes[l].absolute) return 0;
        if (t->kind == TERM_LITERAL && cg_constant_lane(t->bits[lanes[l].lane]) >= 0) return 0;
        for (unsigned k = 0; k < l; ++k) if (lanes[k].of == t || (t->kind == TERM_LITERAL && lanes[k].of->kind == TERM_LITERAL)) return 0;
        if (l == 2 && only_uniforms(t) && only_uniforms(lanes[1].of) && !only_uniforms(lanes[0].of)) return 0;
    }
    return 1;
}
static Use plain_use(Term *t) { return (Use){t,{0,1,2,3},0,0,0,0,0,0,NULL,0,0}; }
/* A spread uniform operand of an operation that gets constant lanes is a vector with a one in these. */
static int is_varying(const Term *t);
static int is_integer_copy(const Select *s, const Term *join, const Use *u, unsigned l);
static int is_even(const Use *u, unsigned width) {
    for (unsigned l = 1; l < width; ++l) if (u->lane[l] != u->lane[0]) return 0;
    return 1;
}
/* A product or sum takes the constant lanes behind its own ones. NULL when they do not fit. */
static Term *absorb(Select *s, Term *t, const uint8_t *lane, unsigned width) {
    unsigned n = t->width, spread = 2, first = 0, known = 2; /* a uniform vector takes a zero in the secondary program */
    int added = 0; /* constants that the second operand cannot select, so the first one does and the other adds zero */
    if (only_uniforms(t)) return NULL; /* the secondary program puts them together */
    if ((t->kind != TERM_MUL && t->kind != TERM_ADD) || n >= width) return NULL;
    for (unsigned k = 0; k < 1u+(t->kind == TERM_ADD) && n == 3 && t->base == BASE_HALF && s->p->cg->fragment; ++k) { /* one value for all lanes in front of a vector of three */
        const Use *u = t->in+k, *v = t->in+(1-k);
        if (u->of->width != 1 || u->of->kind == TERM_LITERAL || !is_even(u,n) || v->of->width != 3 || !in_order(v,n) || v->negative || v->absolute || u->absolute || (u->negative && t->kind == TERM_MUL)) continue;
        if (t->kind == TERM_ADD && lane[3] != LANE_1) return NULL;
        Term *y = NEW(s->cg,Term);
        *y = *t;
        y->width = 4;
        y->live = 15;
        y->in[0] = *u;
        y->in[1] = *v;
        y->in[0].lane[3] = t->kind == TERM_ADD ? (uint8_t)LANE_0 : lane[3];
        y->in[1].lane[3] = LANE_1;
        y->extended = 1;
        return y;
    }
    for (unsigned k = 0; k < 2; ++k) {
        const Use *u = t->in+k;
        if (u->absolute || (u->negative && t->kind == TERM_MUL) || has_constant(u,n)) return NULL;
        if (!is_even(u,n) || (n == 1 && !only_uniforms(u->of))) continue;
        if (!k && n == 3 && t->kind == TERM_MUL && t->base != BASE_HALF && s->p->cg->fragment && u->of->width == 1 && term_is_pair(u->of) && !only_uniforms(u->of) && !is_even(t->in+1,n)) continue; /* one operation on single lanes is repeated by the first source */
        if (!only_uniforms(u->of) || spread < 2) return NULL;
        spread = k;
    }
    if (spread < 2) first = 1-spread;
    else if (n < 3) return NULL;
    else if (t->in[1].negative) first = 1;
    if (t->kind == TERM_ADD && t->in[1-first].negative) return NULL;
    for (unsigned l = n; l < width; ++l) if (t->kind == TERM_ADD && spread == 2 && lane[l] != LANE_1) {
        if (t->base == BASE_HALF || t->in[1].of->kind == t->in[0].of->kind || (!is_uniform(t->in[0].of) && !is_uniform(t->in[1].of))) return NULL;
        known = is_uniform(t->in[1].of);
        if (t->in[known].negative) return NULL;
        first = 1-known;
    }
    for (unsigned l = n; l < width; ++l) added = added || (t->kind == TERM_ADD && t->base != BASE_HALF && !t->in[first].negative && lane[l] != LANE_0 && lane[l] != LANE_1);
    Term *y = NEW(s->cg,Term);
    *y = *t;
    y->width = (uint8_t)width;
    y->live = (uint8_t)((1u<<width)-1);
    Use *a = y->in+first, *b = y->in+1-first;
    if (t->kind == TERM_ADD && is_leaf(s,a->of)) a->unified = 1;
    for (unsigned l = n; l < width; ++l) {
        a->lane[l] = (uint8_t)(t->kind == TERM_ADD && !added ? LANE_0 : lane[l]);
        b->lane[l] = (uint8_t)(t->kind != TERM_ADD ? LANE_1 : added ? LANE_0 : lane[l]);
    }
    if (known < 2) {
        Term *v = copy_of(s,b,width);
        v->secondary = 1;
        *b = plain_use(v);
    }
    if (spread < 2) {
        Term *v = copy_of(s,b,width);
        if (b->of->kind == TERM_LITERAL) v->secondary = 1;
        if (b->of->kind == TERM_LITERAL && n == 1) v->taken = v->apart = 1;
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
/* Whether one operation gives a lane behind constants. It is computed there. */
static int is_behind_constants(const Select *s, const Ref *lanes) {
    unsigned found = 0;
    if (lanes->of->kind != TERM_LITERAL || !s->p->cg->fragment) return 0;
    for (unsigned l = 0; l < 4; ++l) {
        const Term *x = lanes[l].of;
        if (x->base != BASE_FLOAT) return 0;
        if (x->kind == TERM_LITERAL) continue;
        if (is_leaf(s,x) || only_uniforms(x) || x->width != 1 || x->kind < TERM_MUL || x->kind > TERM_MAD || lanes[l].negative || lanes[l].absolute) return 0;
        ++found;
    }
    return found == 1;
}
/* The operand of a sum or product of single lanes that the second source reads beside a constant: a first lane without a
 * sign. The operands keep their places when both are. -1 when there is none. */
static int row_operand(const Select *s, const Term *t) {
    int good[2];
    for (unsigned k = 0; k < 2; ++k) {
        const Use *u = t->in+k;
        good[k] = !u->negative && !u->absolute && (!is_leaf(s,u->of) || u->lane[0] == LANE_X);
        if (good[k] && u->of->kind == TERM_INPUT) good[k] = 1;
    }
    return good[1] ? 1 : good[0] ? 0 : -1;
}
/* The signs of a color go into the reciprocals that give its lanes, unless they differ. */
static int negate_reciprocals(Select *s, const Ref *lanes, unsigned width, Ref *out) {
    unsigned found = 0;
    for (unsigned l = 0; l < width; ++l) if (lanes[l].of->kind == TERM_RCP && !lanes[l].negative) return 0;
    for (unsigned l = 0; l < width; ++l) {
        const Ref *r = lanes+l;
        out[l] = *r;
        if (r->of->kind != TERM_RCP || r->absolute || r->of->users.count || only_uniforms(r->of)) continue;
        out[l].of = NULL;
        for (unsigned k = 0; k < l; ++k) if (lanes[k].of == r->of) out[l].of = out[k].of;
        if (!out[l].of) {
            out[l].of = NEW(s->cg,Term);
            *out[l].of = *r->of;
            out[l].of->in[0].negative ^= 1;
        }
        out[l].negative = 0;
        ++found;
    }
    return found > 0;
}
/* The sign of a color with constant lanes goes into the product that gives the others. */
static int negate_product(Select *s, const Ref *lanes, unsigned width, Ref *out) {
    const Ref *first = NULL;
    unsigned constants = 0;
    for (unsigned l = 0; l < width; ++l) {
        const Ref *r = lanes+l;
        if (r->of->kind == TERM_LITERAL) { ++constants; continue; }
        if (!first) first = r;
        if (r->of != first->of || !r->negative || r->absolute) return 0;
    }
    if (!constants || !first || first->of->kind != TERM_MUL || only_uniforms(first->of) || first->of->users.count) return 0;
    Term *y = NEW(s->cg,Term);
    *y = *first->of;
    y->in[0].negative ^= 1;
    for (unsigned l = 0; l < width; ++l) {
        out[l] = lanes[l];
        if (lanes[l].of->kind != TERM_LITERAL) { out[l].of = y; out[l].negative = 0; }
        else if (!(lanes[l].of->bits[lanes[l].lane]<<1)) out[l] = term_literal(s->p,lanes[l].of->base,0); /* it has the sign of the others */
    }
    return 1;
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
            for (unsigned l = 0; l < values; ++l) whole[l] = (Ref){u.of,u.lane[l],u.negative,u.absolute,0,0};
            lanes = whole;
        }
    }
    uint8_t constant[4];
    unsigned own = 0, zeros = 0, constants = 0;
    int row = 1;
    for (unsigned l = 0; l < width; ++l) {
        const Ref *r = lanes+l;
        if (r->of->kind == TERM_LITERAL) {
            int c = cg_constant_lane(r->of->bits[0]<<1 ? r->of->bits[0] : 0); /* a zero may have taken the sign of the others */
            if (c < 0) return NULL;
            constant[l] = (uint8_t)c;
            zeros += !(r->of->bits[0]<<1);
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
    int second = own == 3 && of->width == 1 && (of->kind == TERM_MUL || of->kind == TERM_ADD) ? row_operand(s,of) : 1;
    if (of->width == 1 && own > 1 && of->base == BASE_FLOAT && !first->negative && !lanes[0].of->bits[0] && lanes[0].of == of && (of->kind == TERM_MUL || of->kind == TERM_ADD) && second >= 0 && ((own == 3 && of->kind == TERM_ADD) || !of->in[!second].negative) && !of->in[second].negative && !of->in[0].absolute && !of->in[1].absolute) {
        /* the lane and the constants are computed together */
        Use u = {0};
        y = NEW(s->cg,Term);
        *y = *of;
        y->width = (uint8_t)width;
        y->live = y->taken = 1;
        for (unsigned l = own; l < width; ++l) {
            if (lanes[l].of->kind != TERM_LITERAL || (of->kind == TERM_ADD && constant[l] != LANE_1)) return NULL;
            y->in[0].lane[l] = (uint8_t)(of->kind == TERM_ADD ? LANE_0 : constant[l]);
            y->in[1].lane[l] = LANE_1;
            y->live |= (uint8_t)(1u<<l);
            u.lane[l] = (uint8_t)l;
        }
        for (unsigned k = 0; k < 2; ++k) y->in[k].unified = (uint8_t)(is_leaf(s,y->in[k].of) || (own == 3 && only_uniforms(y->in[k].of)));
        if (own == 3) {
            y->taken = 0;
            y->whole = 1;
            y->sparse = 4;
            y->replicated = 1;
            for (unsigned k = 0; k < 2; ++k) {
                y->in[k].lane[1] = y->in[k].lane[2] = LANE_NONE;
                if (y->in[k].of->kind != TERM_LITERAL) continue;
                Term *c = NEW(s->cg,Term); /* the selectors are taken */
                *c = *y->in[k].of;
                c->pooled = 1;
                y->in[k].of = c;
            }
        }
        if (!second) { Use x = y->in[0]; y->in[0] = y->in[1]; y->in[1] = x; }
        if (own == 3 && y->in[1].of->kind == TERM_INPUT && words_read(s,y->in[1].of) == 1) leaf_web(s,y->in[1].of)->even = 1;
        if (!second && of->kind == TERM_ADD) for (unsigned l = own; l < width; ++l) { y->in[0].lane[l] = LANE_0; y->in[1].lane[l] = LANE_1; }
        u.absolute = first->absolute;
        u.of = y;
        y = copy_of(s,&u,width);
        y->in[0].unified = 0;
        if (!u.absolute) make_color(y);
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
    Ref r = {u->of,u->lane[0],u->negative,u->absolute,0,0};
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
static void judge(const Select *s, Term *t, Search q) {
    if (is_leaf(s,t)) { t->judged = 1; return; }
    if (!enters(visit_of(t),q,0)) return;
    for (unsigned k = 0; k < t->count; ++k) if (t->width == 1 || is_leaf(s,t->in[k].of)) judge(s,t->in[k].of,q);
}
static void note_judged(const Select *s, Term *t) { judge(s,t,new_search(t)); }
/* The values of a selection belong to the blocks behind its condition. */
static void note_edge(Select *s, const Term *t) {
    uint32_t place = term_opens(s->p,t->place);
    if (place > s->edge) s->edge = place;
}
/* What a value reads that is computed in front of the statement that changes it is not new behind the statement. */
static void hold(Term *t, uint32_t body, int held, Search q) {
    if (term_is_leaf(t)) { if (held && !is_uniform(t)) t->judged = 1; return; }
    if (t->kind == TERM_GUARD) { if (held) hold(t->in[1].of,body,1,q); return; }
    held |= t->place && t->place < body;
    if (!enters(visit_of(t),q,(unsigned)held)) return;
    for (unsigned k = 0; k < t->count; ++k) hold(t->in[k].of,body,held,q);
}
static void note_held(Term *t, uint32_t body, int held) { hold(t,body,held,new_search(t)); }
static void note_bases(const Term *t) {
    if (!t->body) return;
    int base = t->kind == TERM_GUARD ? 1 : 2;
    if (!t->both || t->kind != TERM_GUARD || t->in[base].of->kind != TERM_COPY) note_held(t->in[base].of,t->body,!t->both);
    note_held(t->in[3-base].of,t->body,0);
}
static void note_bounded(Select *s, Term *t) {
    if (!is_block(s,t)) {
        if (t->kind == TERM_GUARD) note_bases(t);
        s->bounded += is_bounded(s,t);
        if (is_bounded(s,t)) { note_edge(s,t); note_bases(t); }
        s->near += term_is_choice(t) && t->width == 1 && (is_near_lane(t,1) || is_near_lane(t,2));
        if (term_is_choice(t) && t->width > 1 && t->base == BASE_HALF && !only_uniforms(t->in[0].of) && is_masked(s,t)) note_judged(s,t->in[0].of);
        if (term_is_choice(t) && t->width == 1 && t->base != BASE_HALF && (term_is_mask(t->in[0].of) || is_bounded(s,t)) && !only_uniforms(t->in[0].of)) note_judged(s,t->in[0].of);
        return;
    }
    ++s->blocks;
    note_bases(t);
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
static int finds_fresh(const Select *s, const Term *reader, unsigned k, Search q) {
    const Term *t = reader->in[k].of;
    if (t->kind == TERM_GUARD && t->jump && has_constant(reader->in+k,term_reads(reader))) return 1; /* the vector of its lanes and a constant is new */
    if (t->kind == TERM_QUERY && !t->tested && !t->judged && reader->count == 2 && reader->in[!k].of->kind == TERM_GUARD && reader->in[!k].of->body && t->place > reader->in[!k].of->body) return 1; /* the lookup is written behind the statement */
    if (t->tested || t->judged || is_uniform(t) || t->kind == TERM_QUERY || t->kind == TERM_GUARD || is_bounded(s,t)) return 0;
    if (term_is_leaf(t)) return !s->edge || reader->reread>>k & 1;
    if (t->kind == TERM_JOIN) for (unsigned k = 0; k < t->count; ++k) if (is_function(t->in[k].of)) return 1;
    if (s->blocks && t->width == 1 && is_before(s,t)) return 0;
    if (is_function(t) || t->kind == TERM_SAMPLE) return 1;
    if (s->p->tests.count && !s->blocks && t->base == BASE_FLOAT && t->kind != TERM_JOIN) for (unsigned k = 0; k < t->count; ++k) { /* computed from what has been computed behind the discard */
        const Term *x = t->in[k].of;
        if (!term_is_leaf(x) && !only_uniforms(x) && x->base == BASE_FLOAT && (term_is_pair(x) || x->kind == TERM_MAD || x->kind == TERM_DOT) && !x->tested && !x->judged && !is_bounded(s,x)) return 1;
    }
    if (!enters(issue_of(t),q,0)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (finds_fresh(s,t,k,q) || (s->edge && is_nested(s,t->in[k].of))) return 1;
    return 0;
}
static int is_fresh(const Select *s, const Term *reader, unsigned k) { return finds_fresh(s,reader,k,new_search(reader)); }
/* Behind a discard or a selection the result of an operation is a half only if one of its operands is new there. */
static int reads_old(const Select *s, const Term *t) {
    if ((!s->p->tests.count && s->bounded != 1 && !s->blocks) || t->base == BASE_HALF) return 0;
    if ((t->kind == TERM_MIN || t->kind == TERM_MAX) && t->in[1].of->kind == TERM_LITERAL && !t->in[1].of->bits[t->in[1].lane[0]]) return 0; /* zero is loaded */
    for (unsigned k = 0; k < t->count; ++k) if (is_fresh(s,t,k) || (holds_half(s,t->in[k].of) && t->in[k].of->kind != TERM_GUARD)) return 0;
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
    return !is_leaf(s,of) && has_half_form(of) && !only_uniforms(of) && (of->width == n ? in_order(u,n) : of->width == 1 && of->kind != TERM_DOT && !has_constant(u,n)) && !of->users.count && !u->absolute && (!u->negative || of->kind == TERM_MUL);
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
static int is_half_variable(const Term *t) { return (t->kind == TERM_INPUT || t->kind == TERM_UNIFORM) && t->base == BASE_HALF; }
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
        if (first == 3) { /* the lane beside it is written when nothing lies there */
            t->live = 8;
            t->loose = 1;
        }
    }
    y.of = t;
    for (unsigned l = 0; l < n; ++l) y.lane[l] = (uint8_t)(first+l);
    return y;
}
/* The lanes of a color are computed by the operations behind them when these have no other readers.
 * Texels are converted on their own, all other lanes together. */
/* Whether a selection of vectors by one lane is computed for t. */
static int finds_barrier(const Select *s, const Term *t, unsigned depth, Search q) {
    if (is_leaf(s,t) || !depth) return 0;
    if (t->kind == TERM_GUARD || is_block(s,t) || (s->bounded == 1 && is_bounded(s,t))) return 1;
    if (!enters(visit_of(t),q,depth)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (finds_barrier(s,t->in[k].of,depth-1,q)) return 1;
    return 0;
}
static int is_behind_block(const Select *s, const Term *t, unsigned depth) { return finds_barrier(s,t,depth,new_search(t)); }
/* The first three lanes are one operation on leaves that gives halves. */
static int is_simple_color(const Select *s, const Ref *lanes) {
    Use u = term_use(s->p,lanes,3);
    const Term *t = u.of;
    if (!ends_color(s,&u,3)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (!is_leaf(s,t->in[k].of) || (s->p->discards && t->in[k].of->kind == TERM_SAMPLE && !t->in[k].of->tested)) return 0;
    return 1;
}
static int keeps_halves(const Select *s, const Term *t, Search q) {
    if (is_leaf(s,t) || t->base != BASE_HALF) return t->base == BASE_HALF;
    if (!enters(visit_of(t),q,0)) return 1;
    for (unsigned k = 0; k < t->count; ++k) if (t->in[k].of->kind != TERM_LITERAL && !keeps_halves(s,t->in[k].of,q)) return 0;
    return 1;
}
static int is_all_half(const Select *s, const Term *t) { return keeps_halves(s,t,new_search(t)); }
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
static int reaches_texel(const Term *t, Search q) {
    int found = is_texel(t);
    if (!found && !enters(visit_of(t),q,0)) return 0;
    for (unsigned k = 0; k < t->count && !term_is_leaf(t) && !found; ++k) found = reaches_texel(t->in[k].of,q);
    return found;
}
static int reads_texel(const Term *t) { return reaches_texel(t,new_search(t)); }
/* A selection for the last lane loads another lane of the texel that provides the first three, so that they are loaded, too. */
static int takes_texel(const Ref *lanes) {
    const Term *t = lanes[3].of, *x = lanes->of;
    if (!term_is_choice(t) || t->width > 1 || t->base != BASE_FLOAT || only_uniforms(t) || !is_texel(x) || x->base != BASE_FLOAT) return 0;
    for (unsigned l = 0; l < 3; ++l) if (lanes[l].of != x || lanes[l].lane != l || lanes[l].negative || lanes[l].absolute) return 0;
    if (!term_is_mask(t->in[0].of) || only_uniforms(t->in[0].of)) { /* the condition is there */
        int same = 0, odd = 0;
        const Term *c = t->in[0].of;
        while (c->kind == TERM_COPY && !c->secondary && !term_is_leaf(c)) c = c->in[0].of;
        if (!term_is_leaf(c) && reads_texel(c)) return 0;
        for (unsigned k = 1; k < 3; ++k) if (t->in[k].of->kind == x->kind && t->in[k].of->leaf == x->leaf) { same = 1; odd |= t->in[k].lane[0] & 1; }
        return same ? odd : !(reads_texel(t->in[0].of) && t->in[1].of->kind == TERM_LITERAL && t->in[2].of->kind == TERM_LITERAL);
    }
    for (unsigned k = 1; k < 3; ++k) if (t->in[k].of->kind == x->kind && t->in[k].of->leaf == x->leaf && t->in[k].lane[0] & 1) return 1;
    return 0;
}
/* Registers that the variables behind t need at once. */
static unsigned measure_need(const Term *t, Search q) {
    unsigned most = 0, equal = 0;
    if (only_uniforms(t)) return 0;
    if (term_is_leaf(t) || t->kind == TERM_SAMPLE) return 1;
    if (is_visited(visit_of(t),q)) return visit_of(t)->depth;
    for (unsigned k = 0; k < t->count; ++k) {
        unsigned n = measure_need(t->in[k].of,q), seen = 0;
        for (unsigned j = 0; j < k; ++j) seen |= t->in[j].of == t->in[k].of;
        if (!n || seen) continue;
        equal = n == most;
        if (n > most) most = n;
        most += equal;
    }
    note_visit(visit_of(t),q,NULL,most);
    return most;
}
static unsigned register_need(const Term *t) { return measure_need(t,new_search(t)); }
static Term *add_part(Select *s, const Use *u, unsigned lanes, unsigned written, int unified, Term *after);
static int is_below(const Select *s, const Term *t, const Term *x, unsigned depth);
static int is_odd(const Select *s, const Use *u);
static int is_plain_condition(const Select *s, const Use *u);
/* All lanes of a color but the second one come from one texel of halves. The upper word goes through another register. */
static Term *add_outer(Select *s, const Ref *lanes) {
    const Term *half = lanes->of, *t = lanes[1].of;
    Use u = {0};
    if (half->kind != TERM_QUERY || half->base != BASE_HALF || half->tested || lanes->lane == LANE_Z || lanes->lane == LANE_W || t->kind == TERM_LITERAL || (t->kind == TERM_INPUT && t->base == BASE_FLOAT)) return NULL;
    for (unsigned l = 0; l < 4; ++l) if (l != 1) {
        if (lanes[l].of != half || lanes[l].negative || lanes[l].absolute) return NULL;
        u.lane[l] = lanes[l].lane;
    }
    if (t == half || lanes[1].negative || lanes[1].absolute || is_below(s,t,half,16)) return NULL;
    u.of = lanes->of;
    u.lane[1] = u.lane[0];
    s->p->color = s->color = leaf_web(s,lanes->of);
    s->color->result = s->color->used = 1;
    s->color->held |= (uint8_t)(lanes->lane == LANE_X ? 1 : 0);
    Term *y = add_part(s,&u,13,lanes->lane == LANE_X ? 0 : 3,1,NULL);
    for (uint32_t i = 0; i < s->tops.count; ++i) if (s->tops.items[i] == y || s->tops.items[i] == y->after) s->tops.items[i]->sparse = 2;
    return y;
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
    if (lanes == 13 && u->of->base == BASE_HALF && u->lane[2] == LANE_X && u->lane[3] == LANE_Y) { /* the lower word is copied as it is */
        after = add_lanes(s,u,12,after);
        after->moves = 2;
        written &= 3;
        if (!written) return after;
    } else if (lanes == 13) {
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
        } else if (l == LANE_Z && mask == 3 && held == 3 && r->of->base == BASE_FLOAT && r->of->width == 1 && !only_uniforms(r->of) && lanes[3].of->kind == TERM_LITERAL && !is_below(s,r->of,half,16)) { /* computed in front of a constant */
            value = r->of;
            x.of = r->of;
            x.lane[l] = LANE_X;
        } else return 0;
    }
    int joined = value && (value->kind == TERM_MUL || value->kind == TERM_ADD);
    if (joined && value->kind == TERM_ADD && x.lane[3] != LANE_1) joined = 0; /* a sum gives zero only with a second zero */
    for (unsigned k = 0; k < 2 && joined; ++k) joined = !value->in[k].lane[0] && !value->in[k].absolute && !(value->kind == TERM_MUL && value->in[k].negative) && !(value->in[k].of->kind == TERM_UNIFORM && value->in[k].of->width > 1);
    if (joined) { /* the operation gives the constant as well */
        if (x.lane[3] < LANE_0 || x.lane[3] > LANE_HALF || (value->kind == TERM_ADD && x.lane[3] != LANE_1)) return 0;
        Term *y = NEW(s->cg,Term);
        *y = *value;
        y->width = 4;
        y->live = 9;
        y->whole = 1;
        y->sparse = 4;
        for (unsigned k = 0; k < 2; ++k) {
            memset(y->in[k].lane,value->in[k].lane[0],4);
            y->in[k].lane[1] = y->in[k].lane[2] = LANE_NONE;
            y->in[k].unified = (uint8_t)is_leaf(s,y->in[k].of);
            if (y->in[k].of->kind == TERM_LITERAL) { /* the selectors are taken */
                Term *c = NEW(s->cg,Term);
                *c = *y->in[k].of;
                c->pooled = 1;
                y->in[k].of = c;
            }
            y->in[k].lane[3] = k || value->kind == TERM_ADD ? value->kind == TERM_ADD && !k ? LANE_0 : k && value->kind == TERM_ADD ? x.lane[3] : LANE_1 : x.lane[3];
        }
        x.of = y;
        x.lane[2] = LANE_X;
        x.lane[3] = LANE_W;
        constants = 0;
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
        if (mask == 1 || mask == 13) h.lane[1] = h.lane[0];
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

/* A multiply-add of halves writes two lanes, so t is a product with ones that puts its value behind the three lanes of u. */
static void close_mad(Select *s, Term *t, Term *mad, const Use *u) {
    for (unsigned k = 0; k < mad->count; ++k) if (mad->in[k].of->kind == TERM_LITERAL && mad->in[k].of->width == 1) { /* the last lane reads a literal from the upper half of its word */
        uint32_t bits[2] = {0,mad->in[k].of->bits[0]};
        mad->in[k].of = term_constants(s->p,BASE_HALF,bits,2);
        mad->in[k].lane[0] = LANE_Y;
    }
    t->kind = TERM_MUL;
    t->base = BASE_HALF;
    t->width = 4;
    t->count = 2;
    t->live = 15;
    t->in[0] = (Use){mad,{LANE_1,LANE_1,LANE_1,LANE_X},0,0,1,0,0,0,NULL,0,0};
    t->in[1] = *u;
    t->extended = 1;
}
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
    close_mad(s,t,lanes[3].of,&u);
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
    for (unsigned l = 0; l < count; ++l) lanes[l] = (Ref){of[base].of,(uint8_t)l,0,0,0,0};
    return t;
}
/* The same for lanes of several texels, some of which are looked up at computed coordinates. The second one joins the first
 * one, then the others follow in the order of their lanes. A single lane goes to the second texel when the lane behind it
 * lies there in its place. The second texel is fetched before the first one, the third one behind the first copy. */
static Term *gather_lookups(Select *s, Ref *lanes) {
    Use of[4] = {{0},{0},{0},{0}};
    unsigned mask[4] = {0,0,0,0}, owners = 0, count = 0, samples = 0, base = 0;
    for (unsigned l = 0; l < 4; ++l) {
        const Ref *r = lanes+l;
        unsigned k = 0;
        if (r->negative || r->absolute) return NULL;
        if (r->of->kind == TERM_LITERAL) {
            if (cg_constant_lane(r->of->bits[r->lane]) < 0) return NULL;
            continue;
        }
        if ((r->of->kind != TERM_QUERY && r->of->kind != TERM_SAMPLE) || r->of->base != BASE_HALF || r->of->tested || only_uniforms(r->of) || count != l) return NULL;
        while (k < owners && of[k].of != r->of) ++k;
        if (k == owners) { of[owners++].of = r->of; samples += r->of->kind == TERM_SAMPLE; }
        of[k].lane[l] = r->lane;
        mask[k] |= 1u<<l;
        ++count;
    }
    if (owners < 2 || (owners < 3 && !samples)) return NULL;
    Term *a = of[0].of, *b = of[1].of, *t = NULL;
    unsigned from = of[1].lane[1];
    if (mask[0] == 1 && mask[1] == 2) {
        if (owners == 2 || (!from && !of[0].lane[0])) {
            Use u = {0};
            if (of[0].lane[0] > 1) return NULL;
            u.of = b;
            u.lane[2] = (uint8_t)(from & 2);
            u.lane[3] = (uint8_t)(from | 1);
            t = gather_part(s,a,&u,12,1,NULL);
            lanes[1].lane = (uint8_t)(2+(from & 1));
            if (owners > 2) {
                Use x = {0};
                x.of = a;
                x.lane[0] = of[0].lane[0];
                x.lane[1] = lanes[1].lane;
                if (a->kind == TERM_SAMPLE) t->under = a;
                Term *y = copy_of(s,&x,4); /* a register of its own */
                y->live = 3;
                y->sparse = 2;
                y->in[0].unified = 1;
                y->half = y->formed = y->direct = y->whole = y->stored = y->split = 1;
                y->web = new_web(s,BANK_NONE,2,y);
                y->web->half = 1;
                y->after = t;
                add_root(s,y,0,0);
                of[0].of = t = y;
            }
        } else if (from == LANE_Y) {
            base = 1;
            t = gather_part(s,b,of,1,0,NULL);
        } else return NULL;
    } else {
        unsigned filled = mask[1], first = mask[1] & 2 ? 1 : mask[1] & 4 ? 2 : 3, word;
        for (unsigned l = 0; l < 4; ++l) if (mask[0]>>l & 1 && of[0].lane[l] != l) return NULL;
        if (count == 4 && owners == 2) return NULL; /* the color takes the register of one of them */
        if (!(mask[0]>>first)) for (unsigned l = first; l < 4; ++l) filled |= 1u<<l;
        if (mask[1] == 4 && filled == 12) of[1].lane[3] = of[1].lane[2];
        word = filled == 12 && of[1].lane[2]/2 == of[1].lane[3]/2 && !(of[1].lane[2] & 1);
        if (word) of[1].lane[3] = (uint8_t)(of[1].lane[2]+1);
        t = gather_part(s,a,of+1,filled,(int)word,NULL);
    }
    if (!t->after && of[base].of->kind == TERM_SAMPLE) t->under = of[base].of;
    if (!base && a->kind == TERM_SAMPLE && b->kind == TERM_SAMPLE) a->after = b;
    for (unsigned k = 2; k < owners; ++k) {
        unsigned filled = mask[k];
        if (filled == 4 && count == 3) { filled = 12; of[k].lane[3] = of[k].lane[2]; }
        t = gather_part(s,of[base].of,of+k,filled,0,t);
    }
    if (b->kind == TERM_QUERY) s->tail = b;
    if (count == 4) {
        s->p->color = s->color = leaf_web(s,of[base].of);
        s->color->result = s->color->used = 1;
        if (of[base].of->kind == TERM_SAMPLE) {
            s->p->color = NULL;
            s->color->bank = BANK_PA;
            of[base].of->direct = 1;
        }
    }
    for (unsigned l = 0; l < count; ++l) lanes[l] = (Ref){of[base].of,owners == 2 && count == 2 ? lanes[l].lane : (uint8_t)l,0,0,0,0};
    return t;
}
/* Constants in front of other values are put behind the first lanes, whose product with one gives all of them. */
static int fill_front(Select *s, const Ref *lanes, Ref *out) {
    unsigned values = 0, n;
    while (values < 4 && lanes[values].of->kind != TERM_LITERAL) ++values;
    for (n = values; n < 4 && lanes[n].of->kind == TERM_LITERAL; ++n) ;
    if (!values || n == 4 || !s->p->cg->fragment) return 0;
    for (unsigned l = 0; l < 4; ++l) if (lanes[l].of->base != BASE_FLOAT || (l < values ? only_uniforms(lanes[l].of) || term_is_choice(lanes[l].of) : l >= n && (lanes[l].of->kind == TERM_LITERAL || lanes[l].of == lanes->of))) return 0;
    Term *y = fill_constants(s,lanes,n);
    if (!y) return 0;
    if (y->kind == TERM_ONE) y->in[0].unified = 1;
    for (unsigned l = 0; l < 4; ++l) out[l] = l < n ? (Ref){y,(uint8_t)l,0,0,0,0} : lanes[l];
    return 1;
}
/* Whether another operation reads x. */
static int is_read(const Select *s, const Term *x) {
    for (uint32_t i = 0; i < s->p->terms.count; ++i) for (unsigned k = 0; k < s->p->terms.items[i]->count && s->p->terms.items[i]->kind != TERM_JOIN; ++k) if (s->p->terms.items[i]->in[k].of == x) return 1;
    return 0;
}
/* Values of the secondary program are computed in the lanes of the register pairs that the color reads, each pair on its own. */
static void place_computed(Select *s, Use *in, unsigned lanes) {
    Term *before = NULL;
    for (unsigned h = 0; h < 4; h += 2) for (unsigned l = h; l < h+2; ++l) {
        Term *x = in[l].of;
        unsigned count = l == h && lanes>>(l+1) & 1 && in[l+1].of == x ? 2 : 1, elsewhere = 0;
        if (!(lanes>>l & 1) || is_leaf(s,x) || !only_uniforms(x) || !(term_is_pair(x) || x->kind == TERM_MAD || (x->kind >= TERM_SQRT && x->kind <= TERM_EXP)) || is_read(s,x)) continue;
        for (unsigned k = 0; k < 4; ++k) elsewhere += k != l && in[k].of == x && in[k].lane[0] == in[l].lane[0];
        if (elsewhere || (count == 1 && x->width == 1 && l == h && !before)) continue;
        Term *y = NEW(s->cg,Term);
        *y = *x;
        y->width = (uint8_t)(l-h+count);
        y->live = (uint8_t)(count == 2 ? 3 : 1u<<(l-h));
        y->secondary = 1;
        y->kept = x->width > 1;
        y->turn = (uint8_t)(1+h/2);
        y->after = before;
        for (unsigned k = 0; k < 2; ++k) for (unsigned m = 2; m < 4; ++m) y->beyond[k][m-2] = (uint8_t)(k < x->count && in[m].of == x ? x->in[k].lane[in[m].lane[0]] : m); /* the lanes of the other register pair */
        for (unsigned k = 0; k < y->count; ++k) for (unsigned m = 0; m < y->width; ++m) y->in[k].lane[m] = x->in[k].lane[in[l-h+m < count ? l+m : l].lane[0]];
        if (y->kept && term_is_pair(y) && y->in[0].of->width == 1 && y->in[1].of->width > 1 && !y->in[0].negative && !y->in[1].negative) { /* the vector comes first */
            Use u = y->in[0];
            y->in[0] = y->in[1];
            y->in[1] = u;
            memcpy(y->beyond[0],y->beyond[1],sizeof y->beyond[0]);
        }
        y->aligned = y->kept ? 1 : 3;
        for (unsigned k = 0; k < count; ++k) { in[l+k] = plain_use(y); memset(in[l+k].lane,(int)(l-h+k),4); }
        before = y;
        l += count-1;
    }
}
/* The registers that the iterator writes for a varying: a color has four lanes, other ones as many as the program reads. */
static unsigned words_read(const Select *s, const Term *x) {
    const Program *p = s->p;
    unsigned lanes = 0;
    if (!cg_is_coordinate(p->graph->inputs.items[x->leaf].semantic)) return 4;
    for (uint32_t i = 0; i < p->results.count; ++i) for (unsigned l = 0; l < p->results.items[i].width; ++l) {
        const Ref *r = p->results.items[i].lane+l;
        if (r->of->kind == TERM_INPUT && r->of->leaf == x->leaf) lanes |= 1u<<r->lane;
    }
    for (uint32_t i = 0; i < p->terms.count; ++i) for (unsigned k = 0; k < p->terms.items[i]->count; ++k) {
        const Use *u = p->terms.items[i]->in+k;
        if (u->of->kind != TERM_INPUT || u->of->leaf != x->leaf) continue;
        for (unsigned l = 0; l < term_reads(p->terms.items[i]); ++l) if (u->lane[l] <= LANE_W) lanes |= 1u<<u->lane[l];
    }
    return lanes > 3 ? 4 : lanes > 1 ? 2 : 1;
}
/* A value of one lane that is put into a row reads a scalar in the way that a row does. */
static void align_value(Term *x) {
    const Use *u = x->in;
    if (x->width != 1 || x->aligned || !only_uniforms(x) || !u->of || u->of->width != 1) return;
    if (x->kind != TERM_FRACTION && (!term_is_pair(x) || (!u->negative && x->kind != TERM_MIN && x->kind != TERM_MAX))) return;
    x->aligned = 4;
    x->beyond[0][0] = x->kind == TERM_FRACTION ? LANE_X : LANE_W;
    x->beyond[0][1] = LANE_X;
}
/* A uniform with a sign as a value of its own. */
static Use signed_copy(Select *s, const Use *u) {
    Term *y = copy_of(s,u,1);
    y->secondary = 1;
    return plain_use(y);
}
/* Some lanes of the row that uniforms and constants give a color behind the lanes of a varying, multiplied by one. */
static Term *multiply_uniforms(Select *s, const Ref *lanes, unsigned mask, Use *in) {
    Use u = {0};
    unsigned width = 0;
    int zeros = 0; /* zeros lie behind a value that is not the first one of its row */
    for (unsigned l = 0; l < 4; ++l) {
        u.lane[l] = LANE_NONE;
        if (!(mask>>l & 1)) continue;
        const Ref *r = lanes+l;
        unsigned at = mask == 12 ? l-2 : l & 1;
        int literal = r->of->kind == TERM_LITERAL;
        if (!u.of || !literal) u.of = literal ? r->of : in[l].of;
        zeros = zeros || (!literal && mask == 12 && (!is_leaf(s,r->of) || r->of->kind == TERM_ONE || (lanes[1].of->kind == TERM_UNIFORM && lanes[1].of != r->of && r->of->width == 1 && r->of->leaf == lanes[1].of->leaf+1)));
        u.lane[at] = literal ? (uint8_t)cg_constant_lane(r->of->bits[r->lane]) : in[l].lane[0];
        if (!literal && mask == 12) align_value(in[l].of);
        width = at+1;
    }
    for (unsigned l = width; l < 4; ++l) u.lane[l] = LANE_NONE;
    if (mask != 12 && width == 2) u.lane[0] = LANE_NONE;
    Term *y = copy_of(s,&u,width);
    y->live = (uint8_t)(mask == 12 ? 3 : width);
    y->secondary = 1;
    y->taken = (uint8_t)(zeros ? 2 : 1);
    y->apart = (uint8_t)(1+(mask == 2));
    y->turn = mask == 2 ? 1 : 2;
    y->upper = (uint8_t)(mask != 12 && width == 2);
    for (unsigned l = 0; l < 4; ++l) if (mask>>l & 1) { in[l] = plain_use(y); memset(in[l].lane,(int)(mask == 12 ? l-2 : l & 1),4); }
    return y;
}
/* The main program computes the first two lanes of a color with one operation. */
static int is_front_pair(const Select *s, const Ref *lanes) {
    const Term *x = lanes->of;
    return !is_leaf(s,x) && !only_uniforms(x) && x->base == BASE_FLOAT && x->width == 2 && x->kind != TERM_JOIN && lanes[1].of == x && !lanes->lane && lanes[1].lane == LANE_Y && !lanes->negative && !lanes->absolute && !lanes[1].negative && !lanes[1].absolute;
}
/* A constant joins the last lane before it that the varying of the first lane does not give. When this is a uniform the
 * secondary program puts both together. */
static int join_uniforms(Select *s, const Ref *lanes, Ref *out) {
    Ref own[4];
    const Term *host = lanes->of;
    unsigned rest = 0, constants = 0;
    Use in[4];
    if (!s->p->cg->fragment || host->base != BASE_FLOAT || lanes->lane || lanes->negative || lanes->absolute) return 0;
    int computed = is_front_pair(s,lanes);
    if (host->kind != TERM_INPUT && !computed) return 0;
    if (computed && (!only_uniforms(lanes[2].of) || lanes[2].of->kind == TERM_LITERAL || lanes[3].of->kind != TERM_LITERAL || (host->kind == TERM_MUL && lanes[2].of->kind == TERM_UNIFORM && lanes[2].lane == LANE_Z))) return 0;
    for (unsigned l = 0; l < 4; ++l) {
        const Ref *r = lanes+l;
        in[l] = plain_use(r->of);
        memset(in[l].lane,r->lane,4);
        if (r->of->base != BASE_FLOAT) return 0;
        if (r->negative || r->absolute) { /* a sign beside a constant */
            if (l != 2 || rest || !only_uniforms(r->of) || r->of->kind == TERM_LITERAL || lanes[3].of->kind != TERM_LITERAL) return 0;
            in[l].negative = r->negative;
            in[l].absolute = r->absolute;
        }
        if (r->of == host) { if (r->lane != l) return 0; continue; }
        if (r->of->kind == TERM_LITERAL) {
            if (!rest || cg_constant_lane(r->of->bits[r->lane]) < 0) return 0;
            ++constants;
        } else if (!only_uniforms(r->of)) {
            if (r->of->kind != TERM_INPUT || rest || r->lane != l) return 0;
            continue;
        } else if (constants && l == 3 && !(lanes[1].of->kind != TERM_LITERAL && r->of == lanes[1].of && r->lane == lanes[1].lane)) return 0;
        rest |= 1u<<l;
    }
    int narrow = computed || (lanes[1].of == host && words_read(s,host) <= 2); /* no registers follow these lanes */
    if (!constants) { /* a computed row that lies in both register pairs */
        const Term *x = lanes[1].of;
        if (x != lanes[2].of || is_leaf(s,x) || !only_uniforms(x) || narrow) return 0;
    }
    if (in[2].negative || in[2].absolute) {
        memcpy(own,lanes,sizeof own);
        in[2] = signed_copy(s,in+2);
        own[2] = (Ref){in[2].of,0,0,0,0,0};
        lanes = own;
    }
    place_computed(s,in,rest);
    Term *last = NULL;
    for (unsigned l = 1; l < 4; ++l) if (in[l].of->after) last = in[l].of;
    int apart = rest & 2 && rest & 4 && lanes[1].of->kind != TERM_LITERAL && lanes[2].of->kind != TERM_LITERAL && is_leaf(s,lanes[1].of) != is_leaf(s,lanes[2].of); /* only values of one kind are one row */
    if (constants && rest & 2 && !apart) multiply_uniforms(s,lanes,2,in)->after = last;
    if (constants && rest & 12) multiply_uniforms(s,lanes,rest & 12,in);
    Term *y = term_make(s->p,TERM_JOIN,BASE_FLOAT,4,in,4,host->place);
    if (!narrow) y->sides = 2;
    for (unsigned l = 0; l < 4; ++l) out[l] = (Ref){y,(uint8_t)l,0,0,0,0};
    return 1;
}
/* Lanes of a texel that what discards has read as floats become halves before constants are put behind them. */
static int pack_tested(Select *s, const Ref *lanes, Ref *out) {
    Term *of = NULL;
    unsigned read = 0, count = 0;
    uint8_t at[4] = {0,0,0,0};
    for (unsigned l = 0; l < 4; ++l) {
        const Ref *r = lanes+l;
        if (r->negative || r->absolute) return 0;
        if (r->of->kind == TERM_LITERAL) {
            if (cg_constant_lane(r->of->bits[r->lane]) < 0) return 0;
            continue;
        }
        if ((of && r->of != of) || !is_texel(r->of) || !r->of->tested || r->of->base != BASE_FLOAT) return 0;
        of = r->of;
        read |= 1u<<r->lane;
    }
    if (!of || equal_run(s,lanes,4) == 4) return 0;
    Use u = {0};
    u.of = of;
    for (unsigned l = 0; l < 4; ++l) if (read>>l & 1) { at[l] = (uint8_t)count; u.lane[count++] = (uint8_t)l; }
    if (count > 3) return 0;
    for (unsigned l = count; l < 4; ++l) u.lane[l] = read>>3 ? LANE_X : u.lane[0];
    Term *y = copy_of(s,&u,count == 3 ? 4 : count); /* three lanes fill whole words */
    y->base = BASE_HALF;
    y->half = y->formed = 1;
    y->in[0].unified = 1;
    for (unsigned l = 0; l < 4; ++l) out[l] = lanes[l].of == of ? (Ref){y,at[lanes[l].lane],0,0,0,0} : lanes[l];
    return 1;
}
static int reads_ready(const Term *t, const Term *x, int *reads) {
    if (t == x) *reads = 1;
    if (t->kind == TERM_LITERAL || t->kind == TERM_UNIFORM) return 1;
    if (term_is_leaf(t) || t->kind == TERM_SAMPLE) return t->base == BASE_FLOAT && (is_texel(t) || t->tested);
    for (unsigned k = 0; k < t->count; ++k) if (!reads_ready(t->in[k].of,x,reads)) return 0;
    return 1;
}
/* Behind a discard the first word of a half texel is written to its own place when the last lane of the color is only copied. */
static int writes_again(const Select *s, const Ref *lanes) {
    const Term *of = lanes->of, *last = lanes[3].of;
    int reads = 0;
    if (!s->p->discards || of->kind != TERM_QUERY || of->base != BASE_HALF || last == of || last->kind == TERM_LITERAL || term_is_choice(last)) return 0;
    for (unsigned l = 0; l < 3; ++l) if (lanes[l].of != of || lanes[l].lane != l || lanes[l].negative || lanes[l].absolute) return 0;
    return is_leaf(s,last) || only_uniforms(last) || (last->base == BASE_FLOAT && last->width == 1 && reads_ready(last,NULL,&reads));
}
static void store_all(const Select *s, Term *t) {
    if (is_leaf(s,t) || only_uniforms(t)) return;
    t->stored = t->split = 1;
    for (unsigned k = 0; k < t->count; ++k) store_all(s,t->in[k].of);
}
/* A color of floats behind a discard: its last lane is computed from texels, uniforms and what tests have read, and the
 * texel that gives it the others belongs to these or is read by a test. */
static int stays_float(const Select *s, const Ref *lanes) {
    const Term *of = lanes->of, *t = lanes[3].of;
    int reads = 0;
    if (!s->p->cg->fragment || !s->p->discards || !is_texel(of) || of->base != BASE_FLOAT || is_leaf(s,t) || only_uniforms(t) || lanes[3].negative || lanes[3].absolute) return 0;
    for (unsigned l = 0; l < 3; ++l) if (lanes[l].of != of || lanes[l].lane != l || lanes[l].negative || lanes[l].absolute) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (!is_leaf(s,t->in[k].of) && !only_uniforms(t->in[k].of)) return 0;
    return (term_is_pair(t) || t->kind == TERM_MAD) && reads_ready(t,of,&reads) && (reads || of->tested);
}
static void add_color(Select *s, const Ref *lanes, unsigned width) {
    unsigned n = 1, whole = 0;
    Ref front[4];
    Ref together[4], packed[4];
    if (width == 4 && pack_tested(s,lanes,packed)) lanes = packed;
    if (width == 4 && !writes_again(s,lanes)) {
        memcpy(together,lanes,sizeof together);
        Term *last = gather_texels(s,together);
        if (!last) {
            memcpy(together,lanes,sizeof together);
            last = s->color ? NULL : gather_lookups(s,together);
            if (last && s->color) for (Term *x = last; x; x = x->after) if (x->web == s->color) { x->color = 1; x->web = NULL; }
        }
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
    if (width == 4 && !writes_again(s,lanes) && (add_mixed(s,lanes) || add_halves(s,lanes) || add_last_mad(s,lanes))) return;
    unsigned ahead = width == 4 ? moves_ahead(s,lanes) : 0;
    int covered = width == 4 && term_is_choice(lanes[0].of) && lanes[0].of->base == BASE_HALF && lanes[0].of->width == 3 && !only_uniforms(lanes[0].of) && (lanes[0].of->masked || is_masked(s,lanes[0].of)); /* it writes the last lane as well */
    if (width == 4 && equal_run(s,lanes,3) == 3 && lanes->of->kind == TERM_MAD) { /* a multiply-add of halves writes the fourth lane as well */
        Use u = term_use(s->p,lanes,3);
        whole = (unsigned)ends_color(s,&u,3);
    }
    for (unsigned i = 0; i < width && !s->color && !whole && !ahead && !covered; ++i) { /* halves that are in their place already */
        Term *of = lanes[i].of;
        if (of->kind == TERM_SAMPLE && of->base == BASE_HALF && lanes[i].lane == i) break;
        int there = 1; /* all its lanes */
        for (unsigned l = 0; l < width; ++l) {
            const Use *u = is_half_function(lanes[l].of) ? lanes[l].of->in : NULL; /* it reads the texel while the color is written */
            there = there && (lanes[l].of != of || lanes[l].lane == l) && !(u && u->of == of && u->lane[0] != l);
        }
        if (of->kind == TERM_INPUT && of->base == BASE_HALF && words_read(s,of) == 2) there = 0; /* one register word */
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
        t->in[0] = (Use){lanes[3].of,{LANE_1,LANE_1,LANE_1,LANE_W},0,0,1,0,0,0,NULL,0,0};
        t->in[1] = (Use){lanes[0].of,{lanes[0].lane,lanes[1].lane,lanes[2].lane,LANE_1},lanes->negative,lanes->absolute,1,0,0,0,NULL,0,0};
        t->extended = 1;
        make_color(t);
        t->direct = t->whole = 1;
        add_root(s,t,0,0);
        return;
    }
    if (width == 4 && lanes[3].of->kind == TERM_QUERY && lanes[3].of != lanes->of && !writes_again(s,lanes)) { /* the last lane counts first unless one operation is all that lies below it */
        const Term *t = lanes->of;
        int simple = !is_leaf(s,t) && term_is_pair(t) && equal_run(s,lanes,3) == 3 && lanes[3].lane == LANE_W;
        for (unsigned k = 0; k < t->count && simple; ++k) simple = is_leaf(s,t->in[k].of);
        if (!simple) s->tail = lanes[3].of;
    }
    Ref apart[4];
    if (width == 4 && join_uniforms(s,lanes,apart)) lanes = apart;
    else if (width == 4 && is_behind_constants(s,lanes)) { /* the lanes are put together */
        Use in[4];
        for (unsigned l = 0; l < 4; ++l) { in[l] = plain_use(lanes[l].of); memset(in[l].lane,lanes[l].lane,4); }
        Term *y = term_make(s->p,TERM_JOIN,BASE_FLOAT,4,in,4,lanes->of->place);
        for (unsigned l = 0; l < 4; ++l) apart[l] = (Ref){y,(uint8_t)l,0,0,0,0};
        lanes = apart;
    }
    Ref plain[4];
    if (s->p->cg->fragment && (negate_reciprocals(s,lanes,width,plain) || negate_product(s,lanes,width,plain))) lanes = plain;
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
    if (width == 4 && fill_front(s,lanes,front)) lanes = front;
    if (width == 4 && are_apart(s,lanes)) { /* two halves of two lanes each */
        for (unsigned h = 0; h < 4; h += 2) {
            Term *t = NEW(s->cg,Term);
            t->kind = TERM_COPY;
            make_color(t);
            t->width = t->count = 2;
            t->live = 3;
            t->direct = t->whole = 1;
            t->turn = 1+h/2;
            for (unsigned k = 0; k < 2; ++k) t->in[k] = (Use){lanes[h+k].of,{lanes[h+k].lane,lanes[h+k].lane,0,0},0,0,1,0,0,0,NULL,0,0};
            add_root(s,t,0,h);
        }
        return;
    }
    if (constant_color(s,lanes,width)) return;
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
    int outer = 0;
    Term *again = NULL;
    if (width == 4 && !part && (!s->color || (lanes->of->kind == TERM_QUERY && s->color == lanes->of->web)) && (part = add_outer(s,lanes))) {
        const Term *t = lanes[1].of;
        Term *first = part;
        while (first->after) first = first->after;
        outer = 1;
        if (term_is_choice(t) && !only_uniforms(t)) first->after = lanes[1].of;
        else if (!is_leaf(s,t) && !only_uniforms(t) && t->kind != TERM_MAD) for (unsigned k = 0; k < t->count; ++k) if (!is_leaf(s,t->in[k].of) && !only_uniforms(t->in[k].of)) first->after = t->in[k].of;
    }
    int variables = width == 4; /* halves are written where they belong unless constants are put behind them */
    for (unsigned l = 0; l < width; ++l) variables = variables && lanes[l].of->kind != TERM_LITERAL;
    int joined = width == 4 && (takes_texel(lanes) || stays_float(s,lanes)), mixed = 0; /* other lanes than those of half texels */
    for (unsigned l = 0; l < width; ++l) mixed = mixed || (!(halves && only_uniforms(lanes[l].of)) && (!is_texel(lanes[l].of) || lanes[l].of->base != BASE_HALF));
    for (unsigned i = outer ? 1 : ahead; i < (outer ? 2 : width); i += n) {
        const Ref *r = lanes+i;
        Term *of = r->of, *t;
        unsigned same = equal_run(s,r,outer ? 1 : width-i);
        n = same;
        if (joined) n = 4;
        if (!is_own_lane(s,of) && !(variables && is_half_variable(of)) && !outer) while (i+n < width && !is_own_lane(s,r[n].of) && !(variables && is_half_variable(r[n].of))) ++n;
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
        if (halves && of->base == BASE_FLOAT && !is_texel(of) && !of->alone_at) {
            u = packed_uniform(s,&u,i,n);
            if (outer) u.of->live = 2;
        }
        if (i == 3 && n == 1 && is_texel(of) && (s->p->discards || is_behind_block(s,lanes[0].of,8)) && of->base == BASE_FLOAT && !u.negative && !u.absolute && (!is_leaf(s,lanes[0].of) || (s->p->discards && lanes[0].of->kind == TERM_SAMPLE && !lanes[0].of->tested && lanes[0].of != of)) && !only_uniforms(lanes[0].of) && !is_simple_color(s,lanes)) { /* the texel becomes a half first */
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
        for (unsigned l = 0; l < n; ++l) there = there && r[l].of == of && r[l].lane == i+l && !r[l].negative && !r[l].absolute;
        if (there) {
            s->color->held |= (uint8_t)(((1u<<n)-1)<<i);
            s->color->lanes |= (uint8_t)(((1u<<n)-1)<<i); /* nothing else may read them */
            if (!i && n == 3 && width == 4 && !part && writes_again(s,lanes)) {
                Use x = plain_use(of);
                part = again = gather_part(s,of,&x,3,0,NULL);
                again->rewrites = 1;
            }
            continue;
        }
        if (same < n && !(u.of == of && u.negative && !u.absolute && of->base == BASE_FLOAT)) t = copy_of(s,&u,n);
        else if (again && !is_leaf(s,of) && !only_uniforms(of) && !u.negative && !u.absolute) { /* the value lies in a register then */
            store_all(s,of);
            again->after = of;
            t = copy_of(s,&u,n);
        }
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
                if (n == 3 && (term_is_pair(t) || t->kind == TERM_MAD)) t->widened = 3;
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
                u = (Use){plain,{0,1,2,3},0,0,0,0,0,0,NULL,0,0};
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
        return of->of->kind != TERM_INPUT || !t->owned || t->inside || t->own ? -1 : word_of(&(Use){of->of,{of->lane[u->lane[0]]},of->negative,of->absolute,0,0,0,0,NULL,0,0});
    }
    if ((t->kind != TERM_INPUT && t->kind != TERM_QUERY) || t->base != BASE_FLOAT || u->negative || u->absolute || u->lane[0] > LANE_W) return -1;
    if (t->web->bank != BANK_PA) return -1; /* a texel that the program looks up itself has no register yet */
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
/* Whether the register w is read below t. */
static int finds_web(const Select *s, const Term *t, const Web *w, Search q) {
    if (is_register(s,t)) return t->web == w;
    if (!enters(visit_of(t),q,0)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (finds_web(s,t->in[k].of,w,q)) return 1;
    return 0;
}
/* The lanes of a varying from which the given lanes of a value are computed, all of them when that is hard to tell. */
static unsigned lanes_behind(const Select *s, const Term *t, unsigned lanes, const Web *w, unsigned depth) {
    unsigned out = 0;
    if (is_register(s,t)) return t->web == w ? lanes : 0;
    if (!depth) return finds_web(s,t,w,new_search(t)) ? 15 : 0;
    for (unsigned k = 0; k < t->count; ++k) {
        unsigned mask = 0;
        for (unsigned l = 0; l < term_reads(t); ++l) if ((t->kind == TERM_DOT || t->width == 1 || lanes>>l & 1) && t->in[k].lane[l] <= LANE_W) mask |= 1u<<t->in[k].lane[l];
        out |= lanes_behind(s,t->in[k].of,mask,w,depth-1);
    }
    return out;
}
/* Whether a single value is only read by the operation for the last lane of an internal color. */
static int ends_vector(const Select *s, const Term *t) {
    if (!s->p->cg->fragment || s->early || t->users.count != 1) return 0;
    const Term *x = t->users.items[0];
    if (x->width != 1 || is_half(x) || x->bytes || x->secondary || term_is_choice(x) || x->users.count != 1) return 0;
    const Term *join = x->users.items[0];
    return join->kind == TERM_JOIN && join->width == 4 && join->inside && !join->direct && !join->split && join->in[3].of == x && !is_leaf(s,join->in[0].of) && same_source(join,0) == 7;
}
/* Whether a lane is read behind the instruction that overwrites it. */
/* Whether a dot product below t reads that variable itself. */
static int dots_variable(const Term *t, const Term *x, unsigned depth) {
    if (term_is_leaf(t) || !depth) return 0;
    for (unsigned k = 0; k < t->count; ++k) if ((t->kind == TERM_DOT && t->in[k].of == x) || dots_variable(t->in[k].of,x,depth-1)) return 1;
    return 0;
}
static int overwrites(const Select *s, const Term *join, int base, unsigned covered) {
    int gray = join->width == 4 && join->in[1].lane[0] == LANE_NONE && join->in[2].lane[0] == LANE_NONE; /* one lane is written */
    for (uint32_t i = 0; i < s->p->webs.count; ++i) {
        const Web *w = s->p->webs.items[i];
        int apart = base-(int)w->index;
        if (w->bank != BANK_PA || w->half || !w->term || !is_leaf(s,w->term) || apart >= (int)w->words || -apart >= (int)join->width) continue;
        if (gray && dots_variable(join->in[0].of,w->term,8)) return 1;
        for (unsigned l = 0; l < join->width && !gray; ++l) if (!(covered>>l & 1)) {
            const Use *u = join->in+l;
            unsigned behind = lanes_behind(s,u->of,1u<<u->lane[0],w,12), before = 0;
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
static int reads_leaf(const Select *s, const Term *t, const Term *x);
/* Whether another operation of a join or one below it reads a variable, which is loaded for both then. A texel is read where it lies. */
static int shares_leaf(const Select *s, const Term *join, const Term *x, const Term *leaf) {
    if (leaf->kind == TERM_LITERAL || (s->p->cg->fragment && is_texel(leaf) && leaf->base == BASE_FLOAT)) return 0;
    for (unsigned l = 0; l < join->width; ++l) {
        const Term *y = join->in[l].of;
        if (s->p->cg->fragment && !s->early && join->width == 4 && l == 3 && y == leaf && y != x && same_source(join,0) == 7 && (leaf->width < 4 || join->in[l].lane[0] != LANE_W)) return 1; /* the last lane takes it from the copy */
        if (y == x || is_leaf(s,y)) continue;
        if (reads_leaf(s,y,leaf)) return 1;
    }
    return 0;
}
/* Three lanes from a texel and two single lanes. One copy of the texel is enough for a whole operation. */
static int is_scaled_texel(const Select *s, const Term *t) {
    const Term *x = t->in[0].of;
    int constants = 0;
    if (!s->p->cg->fragment || t->kind != TERM_MAD || t->width != 3 || is_half(t) || !is_texel(x) || x->base != BASE_FLOAT || !is_leaf(s,x)) return 0;
    for (unsigned k = 1; k < 3; ++k) constants += t->in[k].of->kind == TERM_LITERAL && is_hardware_constant(t->in[k].of->bits[t->in[k].lane[0]]);
    return constants < 2 && in_order(t->in,3) && is_even(t->in+1,3) && is_even(t->in+2,3);
}
/* A sum of three lanes with a product of halves, which has a float as its result only in an internal register. */
static int adds_halves(const Term *x) {
    return x->kind == TERM_MAD && x->width == 3 && x->base == BASE_FLOAT && is_half(x) && x->in[2].of->base == BASE_FLOAT;
}
/* Whether an operand in front of k reads the same lanes of the same value, which is loaded once. */
static int reads_before(const Term *x, unsigned k) {
    for (unsigned j = 0; j < k; ++j) if (x->in[j].of == x->in[k].of && equal_uses(x->in+j,x->in+k,x->width)) return 1;
    return 0;
}
/* A color that is put together takes the register of a varying which has lanes in the right places. Otherwise it is internal when an instruction computes lanes of both halves. */
static void place_join(Select *s, Term *join, unsigned words) {
    if (s->p->cg->fragment && !s->early && join->width == 4 && join->base == BASE_FLOAT && same_source(join,0) == 7 && adds_halves(join->in[0].of)) { join->inside = 1; return; }
    if (s->alpha && join->width == 4 && join->in[3].of == s->alpha) { join->inside = 0; return; } /* the alpha has its place in it already */
    unsigned n = join->width, best = 0, covered = 0, wide = 0, integer = 0, soft = 0;
    Web *over = NULL;
    int base = 0;
    for (unsigned l = 0; l < n; ++l) {
        int at = word_of(join->in+l)-(int)l;
        unsigned same = 0;
        if (word_of(join->in+l) < 0 || at < 0 || at & 1 || (unsigned)at+n > words) continue;
        for (unsigned k = 0; k < n; ++k) same |= (unsigned)(word_of(join->in+k) == at+(int)k)<<k;
        if (lane_total(same) < best || (lane_total(same) == best && over && !(covered & ~3u) && join->in[0].of->kind == TERM_GUARD)) continue;
        if (s->p->cg->fragment && over && join->in[0].of->kind != TERM_GUARD) break; /* the first lane that lies in its place decides */
        best = lane_total(same);
        covered = same;
        over = join->in[l].of->kind == TERM_GUARD ? join->in[l].of->in[1].of->in[0].of->web : join->in[l].of->web;
        base = at;
    }
    for (unsigned l = 0; l < n; ++l) if (join->in[l].of->kind == TERM_GUARD && !join->in[l].of->own && word_of(join->in+l) < 0 && (join->in[l].of->width > 2 || (join->in[l].of->width == 1 && has_place(join->in[l].of)))) { /* it is computed whole */
        join->inside = 1;
        return;
    }
    for (unsigned l = 0; l < n && s->p->cg->fragment; ++l) for (unsigned k = 0; k < n; ++k) { /* a dot product takes the lanes of the statement from an internal register, where the vector is then put together */
        const Term *x = join->in[l].of, *g = join->in[k].of;
        if (x->kind != TERM_DOT || g->kind != TERM_GUARD || g->stored || is_leaf(s,x) || (x->in[0].of != g && x->in[1].of != g)) continue;
        join->inside = 1;
        return;
    }
    for (unsigned l = 0; l < n; ++l) {
        const Use *u = join->in+l;
        const Term *x = u->of;
        unsigned mask = same_source(join,l), leaves = 0;
        int copy = is_leaf(s,x), sign = u->negative || u->absolute;
        int turned = 0; /* lanes in another order are read together */
        for (unsigned k = 0; !copy && s->p->cg->fragment && x->kind == TERM_MAD && x->width == 3 && k < x->count; ++k) turned |= is_leaf(s,x->in[k].of) && !is_even(x->in+k,3) && !in_order(x->in+k,3);
        for (unsigned k = 0; !copy && x->kind == TERM_MAD && k < x->count; ++k) leaves += (unsigned)is_leaf(s,x->in[k].of) && (!shares_leaf(s,join,x,x->in[k].of) || (!k && s->p->cg->fragment && x->in[0].negative != x->in[1].negative)) && !(s->p->cg->fragment && reads_before(x,k));
        if (crosses(mask) && (leaves < 3 || turned || is_scaled_texel(s,x))) wide = 1;
        if (!(covered>>l & 1) && !(l & 1) && lane_total(mask) == 1 && word_of(u) >= 0 && !(word_of(u) & 1)) integer |= 1u<<l;
        if (!l) soft = copy ? !(integer & 1) : sign ? !crosses(mask) : term_is_scalar(x) || (x->kind == TERM_FRACTION && (n < 3 || crosses(mask) || lane_total(mask) == 1));
    }
    if (over && !(covered & 1) && soft && wide && join->sides != 2) over = NULL;
    if (over && covered & 1 && crosses(same_source(join,0)) && same_source(join,0) & ~covered) over = NULL;
    for (unsigned l = 0; over && n == 4 && l < n; ++l) if (is_leaf(s,join->in[l].of) && lane_total(same_source(join,l)) == 3 && lane_total(covered) < 3 && !(integer & 1) && join->sides != 2) over = NULL; /* one instruction loads the lanes of the varying */
    if (over && overwrites(s,join,base,covered)) over = NULL;
    for (unsigned l = 0; over && l < n; ++l) { /* a first value that is copied there overwrites what the operation reads */
        const Term *x = join->in[l].of;
        if (x->kind != TERM_GUARD || word_of(join->in+l) >= 0) continue;
        unsigned lanes = lanes_behind(s,x->in[2].of,(1u<<x->width)-1,over,5);
        int apart = base-(int)over->index;
        if ((apart >= 0 ? lanes>>apart : lanes<<-apart) & ((1u<<x->width)-1)<<l) over = NULL;
    }
    if (over && n == 4 && s->p->cg->fragment && s->p->discards && is_texel(join->in[0].of) && covered == 7 && !is_leaf(s,join->in[3].of)) { /* the texel is copied together */
        join->inside = 1;
        return;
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
        while (l+n < join->width && mask>>(l+n) & 1 && (!n || join->in[l+n].lane[0] != LANE_NONE)) ++n;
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
            if (x->width > 1 || n < 2 || !(term_is_pair(x) || term_is_scalar(x) || x->kind == TERM_DOT || (x->kind == TERM_MAD && n == 3 && join->width == 4 && s->p->cg->fragment && !s->early && !x->users.count))) continue;
            y = NEW(s->cg,Term);
            *y = *x;
            y->width = (uint8_t)n;
            y->live = (uint8_t)((1u<<n)-1);
            if (x->kind == TERM_MIN || x->kind == TERM_MAX || x->kind == TERM_MAD) y->widened = (uint8_t)n;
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
    if (l == LANE_Y) { /* it is computed in a register pair */
        y->width = z->width = 2;
        y->stored = y->split = z->stored = z->split = 1;
        join->in[l] = u;
        return;
    }
    y = copy_of(s,&u,l == LANE_Z ? 1 : 2);
    y->live = l == LANE_Z ? 1 : 2;
    y->secondary = 1;
    join->in[l] = plain_use(y);
    join->in[l].lane[0] = l == LANE_Z ? LANE_X : LANE_Y;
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
/* The second lane is the only one that is selected. */
static int is_second_choice(const Select *s, const Term *join) {
    if (!s->p->cg->fragment || s->early || join->width < 2 || join->base != BASE_FLOAT) return 0;
    for (unsigned l = 0; l < join->width; ++l) {
        const Term *x = join->in[l].of;
        if ((l == LANE_Y) != (!is_leaf(s,x) && term_is_choice(x) && x->width == 1 && !only_uniforms(x)) || is_block(s,x) || x->kind == TERM_GUARD) return 0;
    }
    return 1;
}
/* The first three lanes are one operation on variables. */
static int is_one_operation(const Select *s, const Term *join) {
    const Term *x = join->in[0].of;
    if (is_leaf(s,x) || x->width != 3 || only_uniforms(x) || !(term_is_pair(x) || x->kind == TERM_MAD)) return 0;
    for (unsigned l = 0; l < 3; ++l) if (join->in[l].of != x || join->in[l].lane[0] != l || join->in[l].negative || join->in[l].absolute) return 0;
    for (unsigned k = 0; k < x->count; ++k) if (!is_leaf(s,x->in[k].of)) return 0;
    return 1;
}
/* The conditions of selections lie in the lane that gets the value. */
static int has_choice(Select *s, Term *join) {
    int found = 0, second = is_second_choice(s,join);
    for (unsigned l = 0; l < join->width; ++l) {
        Term *x = join->in[l].of;
        if (l && (l == LANE_W || join->base == BASE_FLOAT) && term_is_choice(x) && x->width == 1 && only_uniforms(x)) { choose_early(s,join,l); continue; }
        if (is_leaf(s,x) || !term_is_choice(x) || only_uniforms(x)) continue;
        if (x->width > 1) continue;
        if (join->in[l].negative || join->in[l].absolute || is_half(x)) cg_fail(s->cg,NULL,"this selection is not supported");
        found = 1;
        if (!l) continue;
        Term *c = x->in[0].of, *v = join->in[0].of, *y, *z = NEW(s->cg,Term);
        int early = only_uniforms(c), base = 1, lent = 0, same = 0;
        *z = *x;
        for (unsigned k = 0; k < l; ++k) base = base && is_leaf(s,join->in[k].of) && !join->in[k].negative && !join->in[k].absolute && join->in[k].of->kind != TERM_LITERAL && !is_uniform(join->in[k].of);
        for (unsigned k = 0; k < l && base; ++k) lent += join->in[k].of == v && join->in[k].lane[0] == k;
        c->bytes = 0; /* it is copied as a word */
        if (early && (second || (l == LANE_W && (base || is_one_operation(s,join))))) {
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
        } else if (early && l == LANE_Z && base && c->kind == TERM_COPY && c->moves == 2 && !c->secondary) { /* an even register is read directly */
            y = copy_of(s,c->in,4);
            if (!is_leaf(s,c->in[0].of) || is_odd(s,c->in)) { /* in a register of its own, or in the lower one */
                Term *r = copy_of(s,c->in,1);
                r->moves = r->secondary = 1;
                y->in[0] = plain_use(r);
            }
            memset(y->in[0].lane,y->in[0].lane[0],4);
            y->in[0].unified = 1;
        } else y = copy_of(s,x->in,4);
        for (unsigned k = 1; k < 3 && early && y->in[0].of->secondary; ++k) if (x->in[k].of->secondary) x->in[k].of->after = y->in[0].of;
        if (early && second) y->upper = 1;
        y->moves = 1;
        y->live = (uint8_t)(1u<<l);
        if (!early) memset(y->in[0].lane,x->in[0].lane[0],4);
        if (!term_is_mask(c) || c->mask_lane != l+1) {
            z->in[0] = (Use){0};
            z->in[0].of = y;
            z->in[0].lane[0] = (uint8_t)l;
        }
        join->in[l].of = z;
        for (unsigned k = 1; k < 3; ++k) if (z->in[k].of->ghost == x) z->in[k].of->ghost = z;
        if (is_plain_condition(s,x->in)) {
            unsigned at = x->in[0].lane[0];
            if (second && (c->web->index+at) & 1) {
                z->in[0] = x->in[0];
                memset(z->in[0].lane,(int)at,4);
                z->in[0].unified = 1;
            } else for (unsigned k = 0; k < join->width; ++k) if (join->in[k].of == c && !second) y->in[0].unified = 0, same = 1; /* it reads the copy */
            if (!second && at == l) same = 1;
        }
        if (second) { /* in the registers of the color */
            if (z->in[0].of == y) { y->width = 2; y->stored = y->split = 1; }
            continue;
        }
        Term *texel = NULL;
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
/* A color stays one vector in the registers of a varying that has its next lanes in their place, behind a row that the
 * secondary program computed, or whose first lane begins it before others that uniforms give. */
static int is_plain_uniform(const Select *s, const Use *u) { return is_leaf(s,u->of) && is_uniform(u->of) && u->of->kind != TERM_LITERAL && !u->negative && !u->absolute; }
static int stays_whole(const Select *s, const Term *join) {
    const Use *first = join->in;
    unsigned n = 1;
    if (!s->p->cg->fragment || s->early || join->width != 4 || join->base != BASE_FLOAT || join->gathered || join->sides || first->negative || first->absolute) return 0;
    if (first->of->kind == TERM_INPUT) return word_of(first) >= 0 && (join->in[1].of != first->of || words_read(s,first->of) > 2) && first->lane[0] == LANE_X && ((is_leaf_pair(s,join,2) && is_uniform(join->in[2].of)) || (is_plain_uniform(s,join->in+1) && is_plain_uniform(s,join->in+2) && is_plain_uniform(s,join->in+3)));
    if (!only_uniforms(first->of) || !(term_is_pair(first->of) || first->of->kind == TERM_MAD || first->of->kind == TERM_DOT) || first->lane[0]) return 0;
    while (n < 4 && join->in[n].of == first->of && join->in[n].lane[0] == n) ++n;
    return n == first->of->width && n < 4 && join->in[n].of->kind == TERM_INPUT && word_of(join->in+n) >= 0 && join->in[n].of->width > n && join->in[n].lane[0] == n;
}
/* A selection of the first two lanes, before others that are not selected, is computed where the color is packed from. */
static int is_front_choice(const Select *s, const Term *join) {
    const Term *x = join->in[0].of;
    if (!s->p->cg->fragment || s->early || join->width != 4 || join->base != BASE_FLOAT || !is_block(s,x) || x->width != 2 || same_source(join,0) != 3 || join->in[0].lane[0] || join->in[1].lane[0] != LANE_Y || join->in[0].negative || join->in[0].absolute) return 0;
    for (unsigned l = 2; l < 4; ++l) if (is_block(s,join->in[l].of) || term_is_choice(join->in[l].of) || join->in[l].of->kind == TERM_GUARD) return 0;
    return 1;
}
/* Whether an operation below t reads a product or a sum of four lanes as a value of its own. A sum would take the product in. */
static int reads_result(const Term *t, const Term *of, unsigned depth) {
    if (term_is_leaf(t) || t == of || !depth) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (t->in[k].of == of ? t->kind != TERM_ADD || of->kind != TERM_MUL : reads_result(t->in[k].of,of,depth-1)) return 1;
    return 0;
}
/* One number for the first three lanes beside the alpha of a vector that is there: it takes one lane of the register, which the color
 * reads three times. */
static int is_gray(const Select *s, const Term *join) {
    const Term *x = join->in[0].of;
    const Use *last = join->in+3;
    if (!s->p->cg->fragment || s->early || join->width != 4 || join->base != BASE_FLOAT || join->gathered || join->sides || same_source(join,0) != 7 || is_leaf(s,x) || x->width != 1 || x->base != BASE_FLOAT || only_uniforms(x)) return 0;
    for (unsigned l = 0; l < 4; ++l) if (join->in[l].negative || join->in[l].absolute) return 0;
    if (!term_is_pair(x) && x->kind != TERM_MAD && x->kind != TERM_MIN && x->kind != TERM_MAX) return 0;
    return last->lane[0] == LANE_W && last->of->width == 4 && last->of->base == BASE_FLOAT && (is_leaf(s,last->of) ? last->of->kind == TERM_INPUT : term_is_pair(last->of) && !only_uniforms(last->of) && reads_result(x,last->of,8));
}
static void arrange_color(Select *s, Term *t, unsigned words) {
    Term *join = t->in[0].of;
    if (t->color && !is_leaf(s,join) && join->kind == TERM_ONE && !is_leaf(s,join->in[0].of) && join->in[0].of->kind == TERM_JOIN) {
        join = join->in[0].of;
        join_guards(join,words);
        if (s->p->cg->fragment && !s->early && has_choice(s,join) && !is_second_choice(s,join)) {
            join_lanes(s,join);
            join->inside = 1;
            return;
        }
        place_join(s,join,words);
        join_lanes(s,join);
        join->outside = !join->inside;
        return;
    }
    if (!t->color || t->kind != TERM_COPY || is_leaf(s,join) || join->kind != TERM_JOIN || t->in[0].negative || t->in[0].absolute || !in_order(t->in,t->width) || join->width != t->width) return;
    unsigned n = join->width, most = 0;
    int block = 0;
    if (is_gray(s,join)) for (unsigned l = 1; l < 3; ++l) {
        t->in[0].lane[l] = LANE_X;
        join->in[l].lane[0] = LANE_NONE;
    }
    join_guards(join,words);
    for (unsigned l = 0; l < n; ++l) block = block || is_block(s,join->in[l].of);
    if ((has_choice(s,join) || block) && !is_front_choice(s,join) && !is_second_choice(s,join)) {
        join_lanes(s,join);
        join->inside = 1;
        return;
    }
    for (unsigned l = 0; l < n; ++l) {
        unsigned same = 0;
        for (unsigned k = 0; k < n; ++k) same += join->in[k].of == join->in[l].of && word_of(join->in+l) >= 0 && word_of(join->in+k)-(int)k == word_of(join->in+l)-(int)l;
        if (same > most) most = same;
    }
    if (is_front_choice(s,join) || (n == 4 && !join->sides && s->p->cg->fragment && !s->early && join->base == BASE_FLOAT && term_is_choice(join->in[0].of) && join->in[0].of->width == 2 && same_source(join,0) == 3 && is_leaf_pair(s,join,2) && is_varying(join->in[2].of))) {
        place_join(s,join,words);
        join_lanes(s,join);
        return;
    }
    if (join->sides == 2 || is_second_choice(s,join) || stays_whole(s,join)) {
        Term *upper = join->width == 4 && join->in[2].of == join->in[3].of ? join->in[2].of : NULL;
        if (upper && only_uniforms(upper) && upper->width == 2 && term_is_pair(upper) && !upper->aligned && !join->in[2].lane[0]) upper->kept = 1, upper->aligned = 2; /* its operands stay in the order of the source */
        join->sides = 2;
        place_join(s,join,words);
        join->inside = 0;
        join_lanes(s,join);
        return;
    }
    int low = is_leaf_pair(s,join,0), high = n == 4 && is_leaf_pair(s,join,2) && join->in[0].of->kind != TERM_GUARD;
    for (unsigned l = 0; l < n && n == 4 && !join->sides; ++l) if (low+high == 1 && is_varying(join->in[l].of) && lane_total(same_source(join,l)) == 3 && most < 3) low = high = 0;
    if (n == 4 && (join->sides == 1 || (low && high) || (most < 3 && ((low && !join->in[0].lane[0]) || (high && join->in[2].lane[0] == LANE_Z))))) {
        Use half[2];
        for (unsigned h = 0; h < 2; ++h) {
            Ref r[2];
            for (unsigned l = 0; l < 2; ++l) r[l] = (Ref){join->in[2*h+l].of,join->in[2*h+l].lane[0],join->in[2*h+l].negative,join->in[2*h+l].absolute,0,0};
            half[h] = term_use(s->p,r,2);
            if (h && high && s->p->cg->fragment && is_uniform(half[1].of) && !is_uniform(join->in[0].of) && (is_leaf(s,join->in[0].of) || join->in[0].of != join->in[1].of || term_is_choice(join->in[0].of))) { /* the second pair of a pack is no secondary register then */
                Term *c = copy_of(s,half+h,2);
                c->in[0].unified = c->stored = c->split = 1;
                half[h] = (Use){c,{LANE_X,LANE_Y,LANE_X,LANE_Y},0,0,0,0,0,0,NULL,0,0};
                continue;
            }
            if (h ? high : low) { half[h].lane[2] = half[h].lane[0]; half[h].lane[3] = half[h].lane[1]; continue; }
            if (has_constant(half+h,2)) return;
            if (half[h].negative || half[h].absolute || is_leaf(s,half[h].of) || (half[h].of->kind != TERM_JOIN && !in_order(half+h,2))) {
                Term *c = copy_of(s,half+h,2);
                c->in[0].unified = (uint8_t)is_leaf(s,c->in[0].of);
                if (s->p->cg->fragment && c->kind == TERM_COPY && c->in[0].unified) c->stored = c->split = 1;
                half[h] = (Use){0};
                half[h].of = c;
            } else if (half[h].of->kind == TERM_JOIN) {
                Term *y = half[h].of;
                if (h) y->behind = join->behind;
                place_join(s,y,words);
                join_lanes(s,y);
                if (h) {
                    y->integers = (is_varying(y->in[0].of) || !is_varying(join->in[0].of)) && is_integer_copy(s,y,y->in,0);
                    y->sides = 3;
                }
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

/* The texel itself, or a term that stands for some of its lanes and is loaded apart from the others. */
static Term *view_of(Select *s, Term *x, unsigned lanes) {
    if (x->view[lanes]) return x->view[lanes];
    Term *y = x->view[lanes] = NEW(s->cg,Term);
    y->kind = TERM_QUERY;
    y->base = x->base;
    y->width = x->width;
    y->live = 15;
    y->place = x->place;
    y->leaf = x->leaf;
    y->web = leaf_web(s,x);
    y->texel = x;
    if (x->kind == TERM_SAMPLE) y->viewed = x;
    x->users.count = 0; /* they are counted again */
    return y;
}
/* The only operation that computes lanes of a vector, or NULL. */
static Term *only_part(const Select *s, const Term *join) {
    Term *part = NULL;
    for (unsigned l = 0; l < join->width; ++l) {
        Term *x = join->in[l].of;
        if (is_leaf(s,x)) continue;
        if (part && part != x) return NULL;
        part = x;
    }
    return part;
}
static int is_color(const Term *t) {
    for (uint32_t i = 0; i < t->users.count; ++i) if (t->users.items[i]->color && t->users.items[i]->kind == TERM_COPY) return 1;
    return t->rooted || t->color;
}
/* The operation of a vector writes to the copy of the texel x that has the other lanes: a multiply-add whenever it reads
 * that texel, another one when it comes first and replaces the lanes that it reads. Returns the lanes of the copy. */
static unsigned shared_lanes(const Select *s, const Term *join, const Term *x) {
    if (join->kind != TERM_JOIN || join->width < 3 || join->base != BASE_FLOAT || join->gathered || is_color(join)) return 0;
    const Term *part = only_part(s,join);
    if (!part || part->kind == TERM_JOIN || part->kind == TERM_ONE || part->kind == TERM_COPY || term_is_choice(part) || is_half(part)) return 0;
    unsigned read = 0, copied = 0, written = 0;
    int there = part == join->in[0].of;
    for (uint32_t i = 0; i < x->users.count; ++i) if (x->users.items[i] != part && x->users.items[i] != join) { /* another operation has a copy of these lanes */
        const Term *y = x->users.items[i];
        unsigned mine = 0, others = 0;
        for (unsigned j = 0; j < part->count; ++j) for (unsigned l = 0; l < term_reads(part) && part->in[j].of == x; ++l) if (part->in[j].lane[l] <= LANE_W) mine |= 1u<<part->in[j].lane[l];
        for (unsigned j = 0; j < y->count; ++j) for (unsigned l = 0; l < term_reads(y) && y->in[j].of == x; ++l) if (y->in[j].lane[l] <= LANE_W) others |= 1u<<y->in[j].lane[l];
        if (mine == others) return 0;
    }
    for (unsigned j = 0; j < part->count; ++j) for (unsigned l = 0; l < term_reads(part) && part->in[j].of == x; ++l) if (part->in[j].lane[l] <= LANE_W) read |= 1u<<part->in[j].lane[l];
    for (unsigned l = 0; l < join->width; ++l) {
        if (join->in[l].of == part && join->in[l].lane[0] != LANE_NONE) written |= 1u<<l;
        if (join->in[l].of != x) continue;
        copied |= 1u<<join->in[l].lane[0];
        there = there && join->in[l].lane[0] == l;
    }
    return read && copied && (part->kind == TERM_MAD || (there && (part->kind == TERM_DOT || read == written))) ? read|copied : 0;
}
static void share_view(Select *s, Term *join) {
    Term *part = only_part(s,join);
    for (unsigned k = 0; part && k < part->count; ++k) {
        Term *x = part->in[k].of;
        unsigned lanes = is_texel(x) && x->base == BASE_FLOAT && !x->viewed && !x->texel ? shared_lanes(s,join,x) : 0;
        if (!lanes) continue;
        Term *y = view_of(s,x,lanes);
        for (unsigned j = 0; j < part->count; ++j) if (part->in[j].of == x) part->in[j].of = y;
        for (unsigned l = 0; l < join->width; ++l) if (join->in[l].of == x) join->in[l].of = y;
    }
}
/* Such a vector is no reader of its own when the textures are numbered. */
static int joins_reader(const Select *s, const Term *join, const Term *x) {
    if (!is_texel(x) || !shared_lanes(s,join,x)) return 0;
    const Term *part = only_part(s,join);
    for (unsigned k = 0; k < part->count && x->base == BASE_FLOAT; ++k) if (is_texel(part->in[k].of) && part->in[k].of->base == BASE_HALF) return 0;
    return 1;
}
/* An operation of halves that is one on floats loads a texel of halves. */
static void note_widened(Select *s, Term *t) {
    if (is_register(s,t) || t->base != BASE_HALF || t->secondary || !(term_is_pair(t) || t->kind == TERM_MAD || t->kind == TERM_DOT)) return;
    choose_format(s,t);
    for (unsigned k = 0; k < t->count && !t->half; ++k) if (is_texel(t->in[k].of) && t->in[k].of->base == BASE_HALF) t->in[k].of->widens = 1;
}
/* Operations that read different lanes of a texel load them apart from each other. */
static void view_lanes(Select *s, Term *t) {
    if (is_register(s,t) || t->kind == TERM_SAMPLE) return;
    if (t->kind == TERM_JOIN) share_view(s,t);
    for (unsigned k = 0; k < t->count; ++k) {
        Use *u = t->in+k;
        Term *x = u->of;
        unsigned lanes = 0;
        if (!is_texel(x) || (x->base != BASE_FLOAT && (!x->widens || t->base != BASE_HALF)) || x->viewed || x->texel || (t->kind == TERM_GUARD && x->target == t)) continue;
        for (unsigned j = 0; j < t->count; ++j) if (j == k || (((t->kind == TERM_JOIN && !t->gathered) || x->base == BASE_HALF) && t->in[j].of == x)) /* the lanes of a join are loaded together */
            for (unsigned l = 0; l < term_reads(t); ++l) if (t->in[j].lane[l] <= LANE_W && (!term_is_lanewise(t) || t->live>>l & 1)) lanes |= 1u<<t->in[j].lane[l];
        if (!lanes || lanes == 15) continue;
        if (t->kind == TERM_JOIN && t->width == 4 && k < 3 && term_is_choice(t->in[3].of) && t->in[0].of == x && t->in[1].of == x && t->in[2].of == x) continue; /* they are loaded together */
        u->of = view_of(s,x,lanes);
        for (unsigned j = k+1; j < t->count && ((t->kind == TERM_JOIN && !t->gathered) || x->base == BASE_HALF); ++j) if (t->in[j].of == x) t->in[j].of = u->of;
    }
}

/* Swizzles of a result go into the operation that computes it when nothing else reads it. */
static int equal_operand(const Use *u, unsigned a, unsigned b) {
    uint32_t x, y;
    if (u->lane[a] == u->lane[b]) return 1;
    return term_constant(u,a,&x) && term_constant(u,b,&y) && x == y;
}
/* A value whose three lanes the color takes in another order is computed in that order, as long as nothing else reads it. */
static void turn_part(Select *s, Result *r) {
    for (unsigned l = 0; r->width == 4 && l < 2; ++l) {
        Term *x = r->lane[l].of;
        uint8_t to[4] = {0,1,2,3};
        unsigned seen = 0, turned = 0;
        if (is_leaf(s,x) || x->users.count || x->width != 3 || x->live != 7 || x->base != BASE_FLOAT || only_uniforms(x) || !(term_is_pair(x) || x->kind == TERM_MAD)) continue;
        for (unsigned n = 0; n < 3; ++n) {
            const Ref *y = r->lane+l+n;
            if (y->of != x || y->negative || y->absolute || y->lane > LANE_Z) return;
            to[n] = y->lane;
            seen |= 1u<<y->lane;
            turned |= y->lane != n;
        }
        if (seen != 7 || !turned || r->lane[l ? 0 : 3].of == x) return;
        for (uint32_t i = 0; i < s->p->results.count; ++i) for (unsigned k = 0; k < s->p->results.items[i].width; ++k)
            if (s->p->results.items+i != r && s->p->results.items[i].lane[k].of == x) return;
        for (unsigned k = 0; k < x->count; ++k) x->in[k] = term_pick(x->in+k,to,3);
        for (unsigned n = 0; n < 3; ++n) r->lane[l+n].lane = (uint8_t)n;
        return;
    }
}
/* Whether an output of a vertex program has one number in three lanes that nothing else reads, and another value in the last one. */
static int repeats_beside(const Select *s, const Result *r) {
    const Term *t = r->lane[0].of;
    if (s->p->cg->fragment || r->width != 4 || r->first || term_is_leaf(t) || t->width != 1 || t->base != BASE_FLOAT || t->users.count || only_uniforms(t) || !(t->kind == TERM_DOT || t->kind == TERM_MAD || term_is_pair(t))) return 0;
    if (r->lane[3].of == t || is_selector(r->lane+3)) return 0;
    for (unsigned l = 0; l < 3; ++l) if (r->lane[l].of != t || r->lane[l].negative || r->lane[l].absolute) return 0;
    for (uint32_t i = 0; i < s->p->results.count; ++i) for (unsigned k = 0; k < s->p->results.items[i].width; ++k)
        if (s->p->results.items+i != r && s->p->results.items[i].lane[k].of == t) return 0;
    return 1;
}
/* It is computed beside the last lane of a variable, which stays where it is, and copied from there. A dot product is rather repeated. */
static int goes_up(const Select *s, const Result *r) {
    Use last = {0};
    last.of = r->lane[3].of;
    last.lane[0] = r->lane[3].lane;
    last.negative = r->lane[3].negative;
    last.absolute = r->lane[3].absolute;
    return r->lane[0].of->kind != TERM_DOT && stays_in_lane(s,&last,1,3);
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
            for (unsigned i = 0; i < r->width; ++i) r->lane[i] = (Ref){y,map[i],0,0,0,0};
            return;
        }
    }
    if (term_is_leaf(t) || t->kind == TERM_SAMPLE || t->kind == TERM_JOIN || t->kind == TERM_GUARD || term_is_scalar(t)) return;
    if (repeats_beside(s,r)) {
        t->lifts = (uint8_t)goes_up(s,r);
        if (t->lifts) return;
        Term *n = NEW(s->cg,Term);
        *n = *t;
        n->width = 3;
        n->live = 7;
        if (term_is_pair(t)) n->widened = 3;
        for (unsigned k = 0; k < t->count && t->kind != TERM_DOT; ++k) memset(n->in[k].lane,t->in[k].lane[0],3);
        for (unsigned i = 0; i < 3; ++i) r->lane[i] = (Ref){n,(uint8_t)i,0,0,0,0};
        return;
    }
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
    if (t->width == 1 && r->width == 3 && !s->p->cg->fragment && term_is_pair(t)) n->widened = 3;
    if (t->kind != TERM_DOT) {
        uint8_t lane[4];
        for (unsigned i = 0; i < r->width; ++i) lane[i] = r->lane[i].lane;
        for (unsigned k = 0; k < t->count; ++k) n->in[k] = term_pick(t->in+k,lane,r->width);
    }
    for (unsigned i = 0; i < r->width; ++i) r->lane[i] = (Ref){n,(uint8_t)i,0,0,0,0};
}

/* Graph -------------------------------------------------------------------- */

typedef void (*Walk)(Select *s, Term *t);

static void gather(Select *s, Term *t) {
    if (t->issued) return;
    t->issued = 1;
    *PUSH(s->cg,s->found) = t;
    if (t->viewed) gather(s,t->viewed);
    if (t->under) gather(s,t->under);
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
    if (t->under) add_user(s,t->under,t);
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
static int leads_product(const Select *s, const Use *u);
/* The sign of a product with one user moves into its first factor. */
static void move_sign(Select *s, Term *t) {
    if (is_register(s,t) || t->kind == TERM_SAMPLE) return;
    if (s->p->cg->fragment && !s->early && t->kind == TERM_MAD && t->width == 3 && t->base == BASE_FLOAT && t->in[2].negative && t->in[1].negative && !t->in[0].negative && !t->in[0].absolute && !t->in[1].absolute && !t->in[2].absolute && !only_uniforms(t)) { /* the factor with the sign comes first beside another one */
        Use x = t->in[0];
        t->in[0] = t->in[1];
        t->in[1] = x;
        return;
    }
    for (unsigned k = 0; k < t->count; ++k) {
        Use *u = t->in+k;
        if ((t->color && k == 2 && u->of->width == 1) || (term_is_mask(t) && !k) || u->of->aside) continue;
        if (!u->negative || u->absolute || has_constant(u,term_reads(t)) || u->of->kind != TERM_MUL || uses(u->of) != 1 || u->of->rooted || is_fused(s,u->of)) continue;
        if (s->p->cg->fragment && !s->early && t->kind == TERM_ADD && t->width == 3 && t->base == BASE_FLOAT && u->of->base == BASE_HALF && leads_product(s,t->in+!k)) continue; /* a product of halves keeps it outside */
        Use *other = t->in+!k;
        if (s->p->cg->fragment && !s->early && t->kind == TERM_MAD && k < 2 && t->width > 1 && t->base == BASE_FLOAT && u->of->width == 1 && !only_uniforms(u->of) && is_leaf(s,other->of) && other->of->kind != TERM_LITERAL && !other->negative && !other->absolute && other->lane[0] != other->lane[1]) {
            other->negative = 1; /* the vector that a value scales takes it */
            u->negative = 0;
            continue;
        }
        u->of->in[0].negative ^= 1;
        u->negative = 0;
    }
}

/* A sum with a product becomes a mad. Of two products the one without other uses is taken, then the second. */
/* The first three lanes of a product of floats of which the last one is read as well. A product of halves is added to them. */
static int leads_product(const Select *s, const Use *u) {
    const Term *x = u->of;
    return x->kind == TERM_MUL && x->width == 4 && x->base == BASE_FLOAT && !x->firm && !is_leaf(s,x) && !only_uniforms(x) && !u->negative && !u->absolute && is_plain(u,3) && !is_even(u,3);
}
/* The operand of a sum whose product becomes a part of it, or -1. */
static int fused_operand(const Select *s, const Term *t) {
    int best = -1, alone = 0;
    if (is_register(s,t) || t->kind != TERM_ADD || t->unfused) return -1;
    for (int k = 0; k < 2; ++k) {
        const Use *u = t->in+k;
        if (u->of->kind != TERM_MUL || u->of->firm || is_leaf(s,u->of) || u->absolute || has_constant(u,t->width) || ((is_half(t) || is_half(u->of)) && has_constant(t->in+!k,t->width)) || (is_half(t) && !is_half(u->of) && uses(u->of) > 1 && !(t->base == BASE_FLOAT && t->width == 3 && leads_product(s,u))) || !term_same_block(s->p,u->of->place,t->place)) continue;
        if (s->p->cg->fragment && !s->early && t->base == BASE_FLOAT && t->width == 3 && u->of->base == BASE_HALF && leads_product(s,t->in+!k)) continue;
        int single = uses(u->of) == 1 && !u->of->rooted;
        if (!s->p->cg->fragment && !s->early && !single && u->of->width > 2 && term_keeps_lanes(u->of)) continue; /* the other lanes are read from there */
        if (!single && u->of->width == 1 && t->width > 1 && !is_half(t) && s->p->cg->fragment && !s->early) continue; /* one lane for a vector is not computed again */
        if (best >= 0 && single < alone) continue;
        best = k;
        alone = single;
    }
    return best;
}
static void fuse(Select *s, Term *t) {
    int best = fused_operand(s,t);
    if (best < 0) return;
    Use product = t->in[best], rest = t->in[1-best];
    Term *m = product.of;
    Use f = term_pick(m->in,product.lane,t->width), g = term_pick(m->in+1,product.lane,t->width);
    f.negative ^= product.negative;
    if (t->base == BASE_FLOAT && t->width == 3 && is_half(t) && !is_half(m) && s->p->cg->fragment && !s->early && leads_product(s,&product)) t->half = 0;
    t->kind = TERM_MAD;
    t->count = 3;
    if (!m->secondary) t->product = m->place;
    t->minus = m->minus;
    m->doubles = (uint8_t)(uses(m) > 1 || m->rooted);
    if (t->added && !(t->added & 1) && f.negative && !g.negative && !f.absolute && !g.absolute) { /* in the second lane of a pair of uniforms the factors stay in their order */
        f.negative = 0;
        g.negative = 1;
    }
    /* Absolute values exchange the factors. */
    int turn = f.absolute || g.absolute || rest.absolute;
    t->in[0] = turn ? g : f;
    t->in[1] = turn ? f : g;
    t->in[2] = rest;
    if (s->p->cg->fragment && !s->early && !t->secondary && t->base == BASE_FLOAT && t->formed && !t->half && !t->color) { /* a factor of halves counts now */
        unsigned halves = 0, floats = 0;
        for (unsigned k = 0; k < 2; ++k) {
            const Term *x = t->in[k].of;
            if (x->kind == TERM_LITERAL) continue;
            halves += (unsigned)holds_half(s,x);
            floats += is_leaf(s,x) && x->base == BASE_FLOAT;
        }
        if (t->width == 1 && halves && !floats) t->half = t->formed = 1;
    }
    if (s->p->cg->fragment && !s->early) view_lanes(s,t); /* the sum reads its lanes apart from the product that remains */
    count_users(s);
}

/* The product with one that gives a sum its constant lanes reads the one that the sum adds. */
static void share_one(Select *s, Term *t) {
    Term *x = t->in[0].of;
    if (!s->p->cg->fragment || s->early || is_register(s,t) || t->kind != TERM_ONE || t->width != 4 || is_half(t) || !has_constant(t->in,4)) return;
    if (is_register(s,x) || x->kind != TERM_MAD || x->width != 3 || is_half(x) || x->users.count != 1 || x->in[2].of->kind != TERM_LITERAL || x->in[2].negative || !is_even(x->in+2,3)) return;
    x->shares = x->in[2].of->bits[x->in[2].lane[0]] == 0x3f800000u;
}

/* A clamp reads its constant from the literal pool. That is not the one of the hardware which a multiply-add reads. */
static void part_literal(Select *s, Term *t) {
    if (!s->p->cg->fragment || s->early || is_register(s,t) || t->secondary || (t->kind != TERM_MIN && t->kind != TERM_MAX) || t->width > 2) return;
    for (unsigned k = 0; k < 2; ++k) {
        Term *x = t->in[k].of;
        int other = 0;
        if (x->kind != TERM_LITERAL || x->pooled || x->width != 1 || x->base != BASE_FLOAT || !x->bits[0] || !is_hardware_constant(x->bits[0])) continue;
        for (uint32_t i = 0; i < x->users.count; ++i) other |= x->users.items[i]->kind == TERM_MAD && x->users.items[i]->in[2].of == x && x->users.items[i]->width > 2;
        if (!other) continue;
        uint32_t i = 0;
        while (i < s->parted.count && s->parted.items[i]->bits[0] != x->bits[0]) ++i;
        if (i == s->parted.count) {
            Term *y = NEW(s->cg,Term);
            *y = *x;
            y->pooled = 1;
            y->users.items = NULL;
            y->users.count = 0;
            *PUSH(s->cg,s->parted) = y;
        }
        t->in[k].of = s->parted.items[i];
    }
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
        t->in[0] = (Use){m,{LANE_X,LANE_X,LANE_X,LANE_X},0,0,0,0,0,0,NULL,0,0};
        if (m->in[0].negative != m->in[1].negative) t->in[0].negative = 1;
        m->in[0].negative = m->in[1].negative = 0;
        t->in[1] = t->in[2];
        count_users(s);
    }
    if (t->kind != TERM_ADD) return;
    for (unsigned k = 0; k < 2; ++k) {
        Term *m = t->in[k].of, *other = t->in[1-k].of;
        if (!m->secondary || m->base == BASE_HALF || m->kind != TERM_MUL || m->rooted || uses(m) != 1 || t->in[k].absolute || has_constant(t->in+k,4)) continue;
        if (m->width == 1 || m->widened) continue; /* one lane is multiplied in the secondary program */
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
static int is_other_lane(const Use *u) { return u->of->width > 1 && u->lane[0] != LANE_X && (!u->of->paired || u->of->paired == 3); }
static unsigned spread_width(const Term *t);
static void order_single(Term *t) {
    Use *a = t->in, *b = t->in+1, x;
    int first = a->of->kind == TERM_MUL, second = b->of->kind == TERM_MUL, turn = t->kind == TERM_ADD && a->negative && !b->negative;
    if (t->base == BASE_HALF && !t->half && !t->secondary) { /* a varying that is read where it lies comes first, what is converted for it second */
        int read = a->of->kind == TERM_INPUT && a->of->base == BASE_FLOAT;
        if (read && b->of->secondary) return;
    }
    if (turn) { x = *a; *a = *b; *b = x; t->reversed ^= 1; }
    if (t->half && (!term_is_leaf(a->of) || !term_is_leaf(b->of) || a->of->kind == TERM_LITERAL || b->of->kind == TERM_LITERAL)) return;
    turn = t->kind == TERM_ADD && first != second ? a->of->kind == TERM_MUL : (t->half || t->sampled || t->placed || is_guarded(t) || spread_width(t) == 1) && !t->kept && !(t->alike && t->secondary) && is_other_lane(a) && !is_other_lane(b);
    if (turn) { x = *a; *a = *b; *b = x; }
}
/* Two selections by one computed lane that a color combines, such as those of its sign, leave the first internal register to it. */
static void note_sign(const Term *t) {
    const Term *a = t->in[0].of, *b = t->in[1].of;
    if (!t->rooted || t->width != 4 || t->base == BASE_HALF || !term_is_pair(t) || !term_is_choice(a) || !term_is_choice(b) || a->width != 1 || b->width != 1) return;
    Term *x = a->in[0].of;
    if (b->in[0].of != x || x->width != 1 || x->base != BASE_FLOAT || x->users.count != 2 || term_is_leaf(x) || x->secondary) return;
    if (x->kind != TERM_COPY || !is_texel(x->in[0].of)) x->shadow = 1;
}
/* One lane that arithmetic takes for all lanes of a vector, beside no selection. */
static int scales_colors(const Term *t) {
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if (!term_is_pair(y) && y->kind != TERM_MAD) return 0;
        for (unsigned k = 0; k < y->count; ++k) if (term_is_choice(y->in[k].of) || y->in[k].of->kind == TERM_GUARD) return 0;
    }
    return t->users.count != 0;
}
/* One lane that arithmetic takes for all lanes of a row and that something else reads as well. */
/* Whether t is one number that is computed for three lanes at once. */
static int is_spread_number(const Term *t) {
    if (t->width != 3 || is_half(t) || (!term_is_pair(t) && t->kind != TERM_MAD)) return 0;
    for (unsigned k = 0; k < t->count; ++k) for (unsigned l = 1; l < 3; ++l) if (t->in[k].lane[l] != t->in[k].lane[0]) return 0;
    return 1;
}
/* A number that several others are computed from, of which one is spread like that. */
static int feeds_spread_number(const Term *t) {
    for (uint32_t i = 0; i < t->users.count && t->users.count > 1; ++i) if (is_spread_number(t->users.items[i])) return 1;
    return 0;
}
static int is_shared_factor(const Term *t) {
    int scales = 0;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if (term_is_choice(y) || y->kind == TERM_GUARD) return 0;
        scales |= y->width > 2 && (term_is_pair(y) || y->kind == TERM_MAD) && !is_spread_number(y);
    }
    return scales && t->users.count > 1;
}
/* The operand that is printed first. */
static unsigned first_operand(const Term *t) { return t->width == 1 && term_is_pair(t) && t->in[1].negative && !t->in[0].negative; }

static unsigned tests_before(const Select *s, uint32_t end);
static int finds_below(const Term *t, const Term *on, Search q) {
    if (t == on || t->viewed == on) return 1;
    if (t->viewed) return finds_below(t->viewed,on,q);
    if (term_is_leaf(t) || !enters(visit_of(t),q,0)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (finds_below(t->in[k].of,on,q)) return 1;
    return 0;
}
static int depends_on(const Term *t, const Term *on) { return !on || finds_below(t,on,new_search(on)); }
/* Whether a value is still needed behind the first of some operations. */
static int is_read_after(Term *const *order, uint32_t count, const Term *t) {
    for (uint32_t i = 1; i < count; ++i) for (unsigned k = 0; k < order[i]->count; ++k) if (order[i]->in[k].of == t) return 1;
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
        int common = t->width > 2 && t->half && t->base == BASE_HALF && term_is_pair(t) && !s->early; /* halves of a variable that is loaded once */
        if ((t->width > 2 && !common) || (t->width == 2 && (is_half(t) || s->early || !s->p->cg->fragment)) || !term_is_pair(t) || (is_guarded(t) && is_other_lane(t->in+1))) continue;
        for (uint32_t k = i; k-- > 0;) {
            const Term *y = order[k];
            if (y->width == 1 && t->width > 2 && y->kind == t->kind && t->half && y->base == BASE_HALF && ((t->in[0].of->common && y->in[1].of == t->in[0].of) || (t->in[1].of->common && y->in[0].of == t->in[1].of)) && !t->in[0].negative && !t->in[1].negative && !depends_on(t,y)) {
                Use x = t->in[0]; t->in[0] = t->in[1]; t->in[1] = x;
                break;
            }
            if (common || y->kind != t->kind || (y->width != t->width && !(y->paired && t->width == 1)) || depends_on(t,y)) continue;
            int match = (t->in[0].of == y->in[0].of)+(t->in[1].of == y->in[1].of)-(t->in[0].of == y->in[1].of)-(t->in[1].of == y->in[0].of);
            if (!match) continue;
            if ((t->paired || y->width != t->width) && !is_read_after(order+i,s->order.count-i,y)) break;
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
/* The lanes that anything reads, once every lane l of the value is computed in place to[l]. */
static void move_live(Term *t, const uint8_t *to) {
    unsigned live = t->live & ~((1u<<t->width)-1);
    for (unsigned l = 0; l < t->width; ++l) if (t->live>>l & 1) live |= 1u<<to[l];
    t->live = (uint8_t)live;
}
/* The second operand of a fraction reads its lanes in ascending order, and the readers exchange them. */
static int turn_fraction(const Select *s, Term *t) {
    uint8_t place[4] = {0,1,2,3}, to[4];
    Use *u = t->in+1;
    int turned = 0;
    if (!s->p->cg->fragment || t->kind != TERM_FRACTION || t->width < 2 || is_leaf(s,t) || t->rooted || t->secondary || t->paired || is_coordinate(t)) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) for (unsigned k = 0; k < t->users.items[i]->count; ++k) if (t->users.items[i]->in[k].of == t && t->users.items[i]->kind == TERM_JOIN) return 0;
    if (cg_swizzle(cg_second_swizzles,u->lane,t->width)) return 0;
    for (unsigned i = 1; i < t->width; ++i) for (unsigned l = i; l && u->lane[place[l]] <= u->lane[place[l-1]]; --l) {
        uint8_t first = place[l];
        if (u->lane[first] == u->lane[place[l-1]]) return 0;
        place[l] = place[l-1];
        place[l-1] = first;
        turned = 1;
    }
    if (!turned || u->lane[place[t->width-1]] > LANE_W) return 0;
    for (unsigned k = 0; k < 2; ++k) t->in[k] = term_pick(t->in+k,place,t->width);
    for (unsigned l = 0; l < t->width; ++l) to[place[l]] = (uint8_t)l;
    move_live(t,to);
    for (uint32_t i = 0; i < t->users.count; ++i) {
        Term *y = t->users.items[i];
        for (unsigned j = 0; j < y->count; ++j) if (y->in[j].of == t) for (unsigned l = 0; l < 4; ++l) if (y->in[j].lane[l] < t->width) y->in[j].lane[l] = to[y->in[j].lane[l]];
    }
    t->exchanged = 1;
    return 1;
}
/* A texel of halves is copied for the second operand of a fraction that cannot select its lanes. */
static void copy_fraction(Select *s, Term *t) {
    Use *u = t->in+1;
    if (!s->p->cg->fragment || t->kind != TERM_FRACTION || t->secondary || u->negative || u->absolute || u->of != t->in[0].of || u->of->base != BASE_HALF || !is_texel(u->of) || cg_swizzle(cg_second_swizzles,u->lane,t->width)) return;
    Term *y = copy_of(s,u,t->width);
    y->base = BASE_HALF;
    y->half = y->formed = 1;
    y->in[0].unified = 1;
    *u = plain_use(y);
}
/* Operands that all have the same permutation of lanes are read in order, and the readers exchange the lanes. */
static void pull_swizzle(Select *s, Term *t) {
    const Use *first = NULL;
    unsigned vectors = 0, seen = 0, plain = t->kind != TERM_MAD;
    if (!s->p->cg->fragment || s->early || t->width < 3 || t->base != BASE_FLOAT || is_register(s,t) || t->rooted || t->secondary || t->paired || (!term_is_pair(t) && t->kind != TERM_MAD) || is_coordinate(t)) return;
    for (unsigned k = 0; k < t->count; ++k) {
        const Use *u = t->in+k;
        plain = plain && is_leaf(s,u->of) && !u->negative && !u->absolute;
        if (is_even(u,t->width)) continue;
        if (u->of->kind == TERM_LITERAL || (first && memcmp(first->lane,u->lane,t->width))) return;
        first = u;
        ++vectors;
    }
    if (plain || !first || (vectors < 2 && t->kind != TERM_MAD) || cg_swizzle(cg_second_swizzles,first->lane,t->width)) return;
    for (unsigned l = 0; l < t->width; ++l) if (first->lane[l] <= LANE_W) seen |= 1u<<first->lane[l];
    if (seen != (1u<<t->width)-1) return;
    for (uint32_t i = 0; i < t->users.count; ++i) if (t->users.items[i]->kind == TERM_JOIN || t->users.items[i]->kind == TERM_GUARD || term_is_choice(t->users.items[i])) return;
    uint8_t to[4];
    memcpy(to,first->lane,4);
    move_live(t,to);
    for (unsigned k = 0; k < t->count; ++k) if (!is_even(t->in+k,t->width)) for (unsigned l = 0; l < t->width; ++l) t->in[k].lane[l] = (uint8_t)l;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        Term *y = t->users.items[i];
        for (unsigned j = 0; j < y->count; ++j) if (y->in[j].of == t) for (unsigned l = 0; l < 4; ++l) if (y->in[j].lane[l] < t->width) y->in[j].lane[l] = to[y->in[j].lane[l]];
    }
}
/* Calls visit for the operands of a term before the term itself. */
static void walk_up(Select *s, Walk visit) {
    uint32_t first = s->found.count;
    for (uint32_t i = 0; i < s->tops.count; ++i) gather(s,s->tops.items[i]);
    uint32_t end = s->found.count;
    for (uint32_t i = first; i < end; ++i) s->found.items[i]->issued = 0;
    for (uint32_t i = end; i-- > first;) visit(s,s->found.items[i]);
    s->found.count = first;
}
/* A computed operand whose lanes the operation cannot select is copied. */
static int loads_swizzled(const Term *t, unsigned k);
static void copy_swizzled(Select *s, Term *t) {
    if (!s->p->cg->fragment || s->early || t->width < 3 || is_register(s,t) || t->secondary || !(term_is_pair(t) || t->kind == TERM_MAD || t->kind == TERM_FRACTION)) return;
    for (unsigned k = 0; k < 2 && t->kind == TERM_ADD && t->width == 4 && t->base == BASE_FLOAT; ++k) { /* the other operand needs the first source for its sign, so a product with one selects the constant */
        Use *u = t->in+k, x = *u;
        if (!t->in[!k].negative || u->negative || u->absolute || term_is_leaf(u->of) || u->of->secondary || !has_constant(u,4) || fits(cg_second_swizzles,u,15)) continue;
        *u = plain_use(copy_of(s,&x,4));
        u->of->in[0].unified = 0;
        return;
    }
    for (unsigned k = 0; k < t->count; ++k) {
        Use *u = t->in+k;
        if (term_is_leaf(u->of) || u->of->secondary || u->of->base != BASE_FLOAT || u->of->kind == TERM_JOIN || u->of->kind == TERM_COPY || has_constant(u,t->width) || !loads_swizzled(t,k)) continue;
        if (k < 2 && t->kind != TERM_FRACTION && !t->in[1-k].absolute) { /* the operands can be exchanged */
            Term x = *t;
            x.in[0] = t->in[1];
            x.in[1] = t->in[0];
            if ((is_leaf(s,t->in[1-k].of) || !loads_swizzled(&x,k)) && !loads_swizzled(&x,1-k) && (k || !x.in[1].negative) && (t->kind == TERM_MAD || !x.in[1].negative)) continue;
        }
        Use x = *u;
        x.negative = x.absolute = 0;
        Term *y = copy_of(s,&x,t->width);
        y->moves = 1;
        for (unsigned l = 0; l < t->width; ++l) u->lane[l] = (uint8_t)l;
        u->of = y;
        for (unsigned j = k+1; j < t->count; ++j) if (t->in[j].of == x.of && !memcmp(t->in[j].lane,x.lane,t->width)) { t->in[j].of = y; memcpy(t->in[j].lane,u->lane,4); }
    }
}
static void move_swizzle(Select *s, Term *t) {
    static const uint8_t exchanged[4] = {1,0,2,3};
    if (turn_fraction(s,t)) return;
    unsigned at = is_leaf(s,t) || t->rooted || t->secondary ? t->count : find_exchanged(t);
    if (t->kind == TERM_FRACTION && t->paired && t->width == 2 && !s->samples && t->in[0].lane[0] == LANE_Y && t->in[0].lane[1] == LANE_X && t->in[1].of == t->in[0].of) at = 0;
    if (at < t->count && ((t->kind == TERM_FRACTION && t->paired && !s->samples) || (s->samples && is_leaf(s,t->in[at].of) && !is_coordinate(t)))) { /* the readers exchange the lanes */
        for (unsigned k = 0; k < t->count; ++k) if (k == at || t->kind == TERM_FRACTION) { t->in[k].lane[0] = LANE_X; t->in[k].lane[1] = LANE_Y; t->in[k].moved = 1; }
        move_live(t,exchanged);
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
        move_live(t,exchanged);
        for (uint32_t i = 0; i < t->users.count; ++i) {
            Term *y = t->users.items[i];
            for (unsigned j = 0; j < y->count; ++j) if (y->in[j].of == t) for (unsigned l = 0; l < 4; ++l) if (y->in[j].lane[l] < 2) y->in[j].lane[l] ^= 1;
        }
        return;
    }
    if (is_leaf(s,t) || !term_is_pair(t) || t->rooted || t->width == 3 || t->width == 1 || t->in[0].negative || t->in[1].negative || t->in[0].absolute || t->in[1].absolute) return;
    unsigned k = is_permutation(t->in+1,t->width) ? 1 : t->width == 2 && is_permutation(t->in,2) ? 0 : 2;
    if (k == 2 || !is_leaf(s,t->in[0].of) || !is_leaf(s,t->in[1].of)) return;
    if (is_guarded(t)) { /* what it writes over takes no other order of lanes */
        if (k == 1 && !fits(cg_second_swizzles,t->in+1,(1u<<t->width)-1)) { Use x = t->in[0]; t->in[0] = t->in[1]; t->in[1] = x; }
        return;
    }
    if (k == 1 && t->width > 2 && s->p->cg->fragment && t->in[0].of->kind != TERM_LITERAL && is_even(t->in,t->width)) { /* one value can be the second operand */
        Use x = t->in[0];
        t->in[0] = t->in[1];
        t->in[1] = x;
        return;
    }
    if (!k && (s->samples || t->paired == 3) && t->in[1].lane[0] == t->in[1].lane[1]) return;
    if (!k && t->paired && t->paired < 3 && !s->samples) {
        if (t->base == BASE_HALF) return;
        for (uint32_t i = 0; i < t->users.count; ++i) if (term_reads(t->users.items[i]) > 1) for (unsigned j = 0; j < t->users.items[i]->count; ++j)
            if (t->users.items[i]->in[j].of == t && t->users.items[i]->in[j].lane[0] == t->users.items[i]->in[j].lane[1]) return; /* it takes one lane for a whole vector */
    } else if (!k && t->paired && is_uniform(t->in[1].of)) return;
    if (!k && s->samples && t->in[1].of->kind == TERM_LITERAL) return;
    uint8_t to[4], lane[4];
    memcpy(to,t->in[k].lane,4);
    move_live(t,to);
    for (unsigned i = 0; i < t->width; ++i) lane[to[i]] = t->in[1-k].lane[i];
    t->in[1-k].moved = 1;
    for (unsigned i = 0; i < t->width; ++i) { t->in[1-k].lane[i] = lane[i]; t->in[k].lane[i] = (uint8_t)i; }
    for (uint32_t i = 0; i < t->users.count; ++i) {
        Term *y = t->users.items[i];
        for (unsigned j = 0; j < y->count; ++j) if (y->in[j].of == t && (y->in[j].moved = 1))
            for (unsigned l = 0; l < 4; ++l) if (y->in[j].lane[l] < t->width) y->in[j].lane[l] = to[y->in[j].lane[l]];
        if (y->kind == TERM_FRACTION && y->paired) move_swizzle(s,y);
    }
    if (k) return;
    Use x = t->in[0];
    t->in[0] = t->in[1];
    t->in[1] = x;
}

/* A single lane of such an operation counts as a whole vector. */
static int was_mad(const Term *t);
/* One of two numbers that are clamped together. */
static int is_pair_lane(const Use *u) { return u->of->width == 2 && (u->of->paired == 1 || u->of->paired == 2) && u->of->base == BASE_FLOAT && (u->of->kind == TERM_MIN || u->of->kind == TERM_MAX) && !u->of->secondary && u->lane[0] <= LANE_Y && u->lane[0] == u->lane[1]; }
static int is_spread(const Use *u) { return u->of->width == 1 && !u->of->single && !u->absolute && term_is_pair(u->of) && !was_mad(u->of); }
/* A sum was a mad before its product moved to the secondary program. */
static int was_mad(const Term *t) {
    for (unsigned k = 0; k < 2 && t->kind == TERM_ADD; ++k) if (t->in[k].of->kind == TERM_MUL && t->in[k].of->secondary) return 1;
    return 0;
}
/* A sum that adds one lane to three others and to zero in the last lane: at first both parts of a color have read that lane. */
static int adds_last_lane(const Term *t) {
    if (t->kind != TERM_ADD || !t->unfused || t->width != 4) return 0;
    for (unsigned k = 0; k < 2; ++k) if (t->in[k].of->width == 1 && t->in[!k].lane[3] == LANE_0) return 1;
    return 0;
}
/* The number of lanes that the readers make of the single lane t. */
/* Whether y adds to one lane of a product of t that another reader computes as a whole. */
static int computes_again(const Term *t, const Term *y) {
    if (y->kind != TERM_MAD || y->width != 1 || !y->product) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *x = t->users.items[i];
        if (x->kind == TERM_MUL && x->width > 1 && x->place == y->product) return 1;
    }
    return 0;
}
static unsigned spread_width(const Term *t) {
    if (t->lifts) return 3; /* an output repeats it */
    unsigned width = 0, last = 0;
    if (t->placed || was_mad(t)) return 1;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if ((t->kind == TERM_MIN || t->kind == TERM_MAX) && computes_again(t,y)) continue;
        if (y->torn >= 2 && t->users.count > 1) { /* the vector had this lane as well */
            last |= y->torn == 3;
            continue;
        }
        if (y->kind == TERM_JOIN && y->abreast) return 1;
        if (y->torn == 5) return 1;
        if (y->set_aside && t->users.count > 1) continue;
        if (is_function(y) || y->triple) return 1;
        for (unsigned k = 0; k < y->count && (t->kind == TERM_MIN || t->kind == TERM_MAX) && (y->kind == TERM_ONE || y->kind == TERM_MUL || y->kind == TERM_JOIN); ++k) if (y->in[k].of == t && y->in[k].negative) return 1; /* the sign is taken from one lane */
        if (y->sparse && y->kind == TERM_MAD) return 1;
        if (y->kind == TERM_COPY && y->secondary && y->spread) return 1;
        if (adds_last_lane(y)) return 1;
        if (y->numeric && (y->in[0].of == t || y->in[1].of == t)) return 1;
        if (y->kind == TERM_JOIN && y->width == 2 && y->secondary && t->width == 1 && y->in[0].of != y->in[1].of) return 1;
        for (unsigned k = 0; k < y->count; ++k) if (y->in[k].of == t) {
            unsigned n = 0;
            for (unsigned l = 0; l < y->width; ++l) n += y->in[k].lane[l] <= LANE_W;
            n += y->torn == 1;
            if (y->kind == TERM_JOIN && y->width == 4 && !k && t->width == 1 && same_source(y,0) == 7) return i || t->users.count > 1 ? 1 : 3; /* it is computed for these lanes */
            if (y->kind == TERM_DOT || y->widened || (y->moves && y->moves != 3) || (width && n != width)) return 1;
            width = n;
        }
    }
    return width ? width+last : 1;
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
        *b = (Use){n,{LANE_X,LANE_Y,LANE_X,LANE_X},0,0,0,0,0,0,NULL,0,0};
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
/* The lane that an operation gives to the vector that reads it. */
static unsigned lane_in_vector(const Term *t) {
    const Term *y = t->users.count ? t->users.items[0] : NULL;
    for (unsigned l = 0; y && y->kind == TERM_JOIN && l < y->count; ++l) if (y->in[l].of == t) return l;
    return 0;
}
static int is_uniform_product(const Term *t) { return t->kind == TERM_MUL && t->secondary && t->base == BASE_FLOAT && t->width == 1; }
static void note_added(Select *s, Term *t) {
    (void)s;
    if (t->kind == TERM_JOIN && t->base == BASE_FLOAT) for (unsigned l = 0; l < t->count; ++l) {
        Term *x = t->in[l].of;
        if (!x->secondary || term_is_leaf(x) || term_is_choice(x) || x->width != 1 || x->base != BASE_FLOAT || x->users.count != 1 || (x->kind == TERM_COPY && x->taken)) continue;
        x->added = (uint8_t)(1+l);
    }
    if (t->width != 1 || (t->kind != TERM_ADD && t->kind != TERM_MAD && t->kind != TERM_MUL) || t->base != BASE_FLOAT) return;
    if (t->users.count == 1 && t->users.items[0]->kind == TERM_JOIN && t->users.items[0]->inside && is_texel(t->users.items[0]->in[0].of) && s->p->discards) return; /* the texel gives the color its lanes */
    for (unsigned k = t->kind == TERM_MAD ? 2 : 0; k < t->count; ++k) if (is_uniform_product(t->in[k].of) && t->in[k].of->users.count == 1 && (t->kind != TERM_MUL || (t->in[k].of->raised && t->users.count && t->users.items[0]->kind == TERM_JOIN))) t->in[k].of->added = (uint8_t)(1+lane_in_vector(t));
}
/* Whether the factors of a sum change places. Beside a product of uniforms they stand like those of a product that is not
 * added. One of the others is a texel: they change places in the second lane of a vector when the other one is
 * a variable, never in the lanes behind it, otherwise when a texel is added, or a value is subtracted and the texel was first
 * or has a sign as well. Two texels change places only in the lanes behind the second one. */
static int exchanges_texel(const Select *s, const Term *t) {
    if (t->kind != TERM_MAD || t->width > 2 || t->base != BASE_FLOAT || s->early || t->secondary || !s->p->cg->fragment) return 0;
    const Use *other = t->in+is_texel(t->in[0].of), *rest = t->in+2;
    if (t->width == 1 && is_uniform_product(rest->of)) return is_other_lane(t->in) && !is_other_lane(t->in+1);
    unsigned lane = lane_in_vector(t);
    if (!is_texel(t->in[0].of) && !is_texel(t->in[1].of)) return 0;
    if (is_texel(other->of)) return lane > 1;
    if (is_uniform(other->of) || lane > 1) return 0;
    int subtracted = rest->negative;
    if (t->in[1].negative) return subtracted && !lane;
    return (lane && is_leaf(s,other->of)) || is_texel(rest->of) || (subtracted && other == t->in+1);
}
/* The sum of single numbers of which one is a lane of a computed vector. */
static int reads_vector_lane(const Select *s, const Term *t) {
    if (is_leaf(s,t) || t->kind != TERM_ADD || t->width != 1 || t->base != BASE_FLOAT) return 0;
    for (unsigned k = 0; k < 2; ++k) if (!is_leaf(s,t->in[k].of) && t->in[k].of->width > 1 && !t->in[k].of->secondary) return 1;
    return 0;
}
static int loads_row(const Select *s, const Term *t);
static int is_unsigned(const Use *u) { return !u->negative && !u->absolute; }
static void order_operands(Select *s, Term *t) {
    if (is_register(s,t) || (s->torn && (t == s->torn || t == s->alpha)) || (!s->p->cg->fragment && t->kept && t->width == 1)) return;
    choose_format(s,t);
    Use *a = t->in, *b = t->in+1, x;
    if (t->kind == TERM_MAD && t->width > 2 && !is_half(t)) {
        const char *const *split = SPLIT_MAD[t->width-3];
        if (!listed(split[1],b,t->width) && listed(split[0],b,t->width) && fits(HALF_MAD[0],b,(1u<<t->width)-1) && !fits(ANY,b,(1u<<t->width)-1)) {
            x = *a; *a = *b; *b = x;
        }
    }
    if (t->kind == TERM_MAD && is_half(t) && t->color && t->width > 2 && s->p->cg->fragment && is_even(a,t->width) && is_even(b,t->width) && reads_vector_lane(s,a->of) && !reads_vector_lane(s,b->of) && b->of->width == 1 && !a->negative && !b->negative && !a->absolute && !b->absolute) {
        x = *a;
        *a = *b;
        *b = x;
        return;
    }
    if (exchanges_texel(s,t)) {
        x = *a;
        *a = *b;
        *b = x;
        b->negative = a->negative;
        a->negative = x.negative;
    }
    if (t->kind == TERM_DOT) { /* the internal operand comes second, best without a swizzle */
        int first = 1, second = 1;
        for (unsigned i = 0; i < t->lanes; ++i) { first = first && a->lane[i] == i; second = second && b->lane[i] == i; }
        int loaded = second && !t->half && !t->narrow && s->p->cg->fragment && is_texel(a->of) && a->of->base == BASE_FLOAT && is_leaf(s,a->of) && is_leaf(s,b->of) && !is_texel(b->of) &&
            b->of->users.count == 1 && !a->negative && !a->absolute && !is_spread(a) && fits(cg_second_swizzles,a,(1u<<t->lanes)-1); /* a texel is copied before a variable */
        t->reversed_dot = (uint8_t)loaded;
        if (loaded || (first && !second && (!has_constant(b,t->lanes) || (t->lanes == 4 && !fits(cg_second_swizzles,b,15))))) { x = *a; *a = *b; *b = x; }
        if (t->narrow) t->reversed = 1; /* the half of the sine comes first */
        return;
    }
    if (t->kind == TERM_FRACTION && b->negative) { /* the second operand has no sign */
        Term *n = copy_of(s,b,t->width);
        n->place = t->place;
        *b = (Use){n,{0,1,2,3},0,0,0,0,0,0,NULL,0,0};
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
    if (t->half && t->base == BASE_HALF && t->width > 2 && (b->of->kind == TERM_INPUT || b->of->kind == TERM_UNIFORM) && in_order(b,t->width) && !b->negative && !b->absolute && !a->negative && !a->absolute &&
        a->of->width == 1 && is_even(a,t->width) && a->of->kind != TERM_LITERAL && !is_texel(a->of)) return; /* one value for all lanes stays in front of a whole variable */
    if (b->of->flips) return; /* a row of signs is the second factor */
    if (t->width == 1 && !(a->negative && b->negative)) {
        order_single(t);
        if (s->p->cg->fragment && !s->early && t->users.count == 1 && t->users.items[0]->kind == TERM_JOIN && t->users.items[0]->web && t->users.items[0]->web->over && is_texel(b->of) && (b->of->texel ? b->of->texel : b->of)->tested && !is_texel(a->of) && is_leaf(s,a->of) && !a->negative && !a->absolute && !b->negative && !b->absolute) { /* a texel that a test has read comes before the variable */
            x = *a;
            *a = *b;
            *b = x;
        }
        return;
    }
    if (b->negative) {
        if (!a->negative) { turn = 1; t->reversed ^= 1; } /* the second operand has no sign */
        else {
            Term *n = copy_of(s,b,t->width);
            n->place = t->place;
            *b = (Use){n,{0,1,2,3},0,0,0,0,0,0,NULL,0,0};
        }
    } else if (t->half && t->base == BASE_HALF && t->width > 1 && (t->kind == TERM_MUL || t->kind == TERM_ADD) && a->absolute != b->absolute && !is_even(a->absolute ? a : b,t->width)) { /* the first operand has the sign, unless the other one needs the place */
        const Use *plain = a->absolute ? b : a;
        int other = (plain->of->kind != TERM_LITERAL && ((is_uniform(plain->of) || plain->of->secondary) && is_leaf(s,(a->absolute ? a : b)->of))) || is_even(plain,t->width) || (plain->of->kind == TERM_MUL && !is_leaf(s,plain->of) && is_leaf(s,(a->absolute ? a : b)->of));
        turn = a->absolute ? other && !is_even(a,t->width) : !other;
    } else if (a->absolute && (b->absolute || (t->width > 1 && a->lane[0] == a->lane[1]))) {
        turn = 1;
        if (b->absolute && s->p->cg->fragment && !s->early) t->reversed ^= 1; /* they are still computed in their order */
    }
    else if (t->rooted && !s->early && t->width == 4 && s->p->cg->fragment && t->base != BASE_HALF && !a->negative && !a->absolute && is_even(a,4) && is_even(b,4)) turn = is_leaf(s,a->of) && is_leaf(s,b->of) && is_other_lane(a) && !is_other_lane(b); /* one value for all lanes */
    else if (t->width == 2 && t->widened && s->p->cg->fragment && !a->negative && !a->absolute && is_leaf(s,a->of) && is_leaf(s,b->of) && is_even(a,2) && is_even(b,2) && is_other_lane(a) != is_other_lane(b)) turn = is_other_lane(a); /* two lanes of a coordinate */
    else if (!a->negative && !a->absolute && t->width > 1) {
        unsigned mask = t->sparse == 3 ? t->live : (1u<<t->width)-1;
        int beside = s->early && s->p->cg->fragment && t->kind == TERM_MUL && t->width == 4 && a->of->width == 1 && is_even(a,4) && a->of->kind != TERM_LITERAL && is_unsigned(a) && is_unsigned(b) &&
            b->of->width == 1 && b->lane[0] == LANE_X && b->lane[1] == LANE_X && b->lane[2] == LANE_X && b->lane[3] == LANE_1; /* the first three lanes are one product of two numbers */
        turn = beside ? 0 : s->early && s->p->cg->fragment && t->half && is_packed_leaf(s,a->of) && is_packed_leaf(s,b->of) ? 0 : /* they change places later */
            !fits(cg_second_swizzles,b,mask) ? (t->reversed ^= loads_row(s,a->of) && fits(cg_second_swizzles,a,mask), fits(cg_second_swizzles,a,mask)) || (t->width == 2 && a->lane[0] == LANE_Y && a->lane[1] == LANE_X && has_constant(b,2)) :
            t->unfused && is_scalar_pair(a->of) ? is_leaf(s,b->of) && !b->of->secondary && fits(cg_second_swizzles,a,mask) :
            t->unfused && is_scalar_pair(b->of) ? 0 :
            t->paired == 3 && is_scalar_pair(a->of) ? b->of->width > 2 :
            is_scalar_pair(b->of) && !t->paired && !a->of->secondary && !t->nested ? 1 :
            (t->kind == TERM_MIN || t->kind == TERM_MAX) && b->of->kind == TERM_SAMPLE && b->of->base == BASE_HALF && !is_texel(a->of) ? 1 :
            t->half && t->kind == TERM_MUL && a->of->kind == TERM_JOIN && a->of->half && is_uniform(b->of) && b->of->kind != TERM_LITERAL ? 1 : /* the exponent of a power of halves */
            t->half && t->base == BASE_HALF && (t->kind == TERM_MUL || t->kind == TERM_MIN || t->kind == TERM_MAX) && is_even(a,t->width) && is_leaf(s,a->of) && (a->of->kind != TERM_LITERAL || t->kind == TERM_MUL) && (!is_leaf(s,b->of) || (t->kind == TERM_MUL && a->of->secondary)) ? 0 :
            !t->kept && !(t->nested && is_leaf(s,b->of)) && listed(SWAPPED,a,t->width) && !listed(SWAPPED,b,t->width) && ((!is_spread(a) && !is_pair_lane(a)) || (a->of->users.count > 1 && !is_half(a->of) && spread_width(a->of) == 1) || ((a->of->half || a->of->lifted) && is_leaf(s,b->of))) && !(a->of->kind == TERM_MAD && a->of->fused && !a->of->half) && (is_even(a,t->width) || is_leaf(s,a->of) || !holds_half(s,a->of));
    }
    if (!s->p->cg->fragment && !s->early && t->kind == TERM_MUL && is_even(a,t->width) && a->of->width == 2 && a->of->paired && a->of->kind == TERM_MAX && !a->negative && !b->negative) turn = 0; /* the clamped number comes first */
    if (turn) { x = *a; *a = *b; *b = x; }
}

static const Term *related(const Term *t, unsigned v);
/* A product of a texel and a varying that both have to be read from the source, or NULL for the other one. */
static int is_tinted_texel(const Select *s, const Term *t, const Term **texel, const Term **varying) {
    if ((t->kind != TERM_MUL && t->kind != TERM_MAD) || t->base != BASE_FLOAT || t->half || t->secondary) return 0;
    for (unsigned k = 0; k < 2; ++k) {
        const Term *a = t->in[k].of, *b = t->in[!k].of;
        if (is_leaf(s,a) && a->kind == TERM_QUERY && a->base == BASE_FLOAT && (b->kind == TERM_INPUT || b->kind == TERM_UNIFORM) && b->base == BASE_FLOAT && !t->in[0].negative && !t->in[1].negative && !t->in[0].absolute && !t->in[1].absolute) {
            *texel = related(a,0);
            *varying = b;
            return 1;
        }
    }
    return 0;
}
/* Three lanes of such a product and a single one of the same variables, in either order: the varying is loaded for both. */
static void match_single(Select *s, Term *t) {
    const Term *texel, *varying, *a, *b;
    if (!s->p->cg->fragment || s->early || t->width != 1 || !is_tinted_texel(s,t,&texel,&varying)) return;
    for (uint32_t i = 0; i < varying->users.count; ++i) {
        Term *y = varying->users.items[i];
        if (y == t || y->width != 3 || !in_order(y->in,3) || !in_order(y->in+1,3) || !is_tinted_texel(s,y,&a,&b) || a != texel || b != varying) continue;
        for (unsigned k = 0; k < 2; ++k) {
            Term *z = k ? y : t;
            if (z->in[0].of != varying) continue;
            Use x = z->in[0]; z->in[0] = z->in[1]; z->in[1] = x;
        }
    }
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
/* A sum or product of uniforms that is subtracted from a product is computed for all lanes, unless functions read these one by one. */
static int is_subtracted(const Term *t, unsigned k) {
    const Term *x = t->in[k].of;
    if (t->kind != TERM_MAD || k != 2 || !t->in[k].negative || t->in[k].absolute || !term_is_pair(x) || x->narrow || x->single || !only_uniforms(x)) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) if (t->users.items[i]->width == 1) return 0;
    return 1;
}
/* An operation on uniform halves that only scales vectors. A sum of a product does that inside other sums. */
static int scales_vectors(const Term *t) {
    if ((t->kind != TERM_MAD && !term_is_pair(t)) || t->width != 1 || !t->users.count) return 0;
    if (t->base != BASE_HALF) {
        const Term *a = t->in[0].of, *b = t->in[1].of;
        int product = t->kind == TERM_ADD && ((a->kind == TERM_MUL && a->users.count == 1 && only_uniforms(a)) || (b->kind == TERM_MUL && b->users.count == 1 && only_uniforms(b))); /* one that does not join the sum */
        if (t->kind == TERM_MAD ? !only_uniforms(t) : !product || only_uniforms(t)) return 0;
        for (uint32_t i = 0; i < t->users.count; ++i) if (t->users.items[i]->kind != TERM_MAD || t->users.items[i]->width < 2 || (t->users.items[i]->in[0].of == t) == (t->users.items[i]->in[1].of == t) ||
            t->users.items[i]->in[2].of == t || t->users.items[i]->widened || is_even(t->users.items[i]->in+(t->users.items[i]->in[0].of == t),t->users.items[i]->width)) return 0;
        return 1;
    }
    if (!only_uniforms(t)) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if ((y->kind != TERM_MAD && (y->kind != TERM_MUL || t->kind == TERM_MAD)) || y->width != 4 || (y->in[0].of == t) == (y->in[1].of == t) || (y->kind == TERM_MAD && y->in[2].of == t)) return 0;
        if (is_even(y->in+(y->in[0].of == t),4)) return 0;
    }
    return 1;
}
/* A vector with the product of two numbers, which stays one of single lanes. */
static int adds_number(const Select *s, const Term *t) {
    return s->p->cg->fragment && t->kind == TERM_MAD && t->width > 2 && t->base == BASE_FLOAT && is_even(t->in,t->width) && is_even(t->in+1,t->width) && !is_even(t->in+2,t->width) && t->in[0].of != t->in[1].of;
}
/* A dot product or an operation on uniforms that is only read as a vector writes all lanes of it. */
static void widen(Select *s, Term *t) {
    unsigned width = 0;
    int added = t->kind == TERM_MAD && s->p->cg->fragment && only_uniforms(t); /* to a product of varyings */
    for (uint32_t i = 0; i < t->users.count && added; ++i) added = t->users.items[i]->kind == TERM_MAD && t->users.items[i]->in[2].of == t && t->users.items[i]->in[0].of != t && t->users.items[i]->in[1].of != t;
    if (s->p->cg->fragment && scales_vectors(t)) added = 1;
    for (uint32_t i = 0; i < s->p->results.count && s->p->cg->fragment && t->width == 1; ++i) /* the color repeats a lane of the secondary program */
        for (unsigned l = 0; l < s->p->results.items[i].width; ++l) if (s->p->results.items[i].lane[l].of == t && only_uniforms(t)) return;
    for (uint32_t i = 0; i < t->users.count && s->p->cg->fragment && t->kind == TERM_DOT; ++i) if (term_stays(s->p,t->place)) return;
    if (t->width != 1 || t->narrow || (t->single && t->kind != TERM_DOT) || !(t->kind == TERM_DOT || (term_is_pair(t) && only_uniforms(t)) || added)) return;
    if (t->summed && s->p->cg->fragment) for (unsigned k = 0; k < 2; ++k) if (t->in[k].of->kind != TERM_LITERAL && !in_order(t->in+k,t->lanes)) return;
    if (t->users.count == 1 && s->p->cg->fragment && adds_last_lane(t->users.items[0])) return;
    for (int change = 0; change < 2; ++change) {
        for (uint32_t i = 0; i < t->users.count; ++i) {
            Term *y = t->users.items[i];
            if (y->triple) return; /* only the last operation fills the three lanes */
            if (y->kind == TERM_JOIN && y->width > 2 && y->base == t->base && t->kind == TERM_DOT && s->p->cg->fragment) { /* it writes all these lanes of the vector */
                unsigned n = 0, first = 0;
                while (y->in[first].of != t) ++first;
                for (; first+n < y->width && y->in[first+n].of == t && !y->in[first+n].negative && !y->in[first+n].absolute; ++n) if (change) y->in[first+n].lane[0] = (uint8_t)n;
                for (unsigned l = first+n; l < y->width; ++l) if (y->in[l].of == t) return;
                if (n < 2 || (width && n != width)) return;
                width = n;
                continue;
            }
            for (unsigned k = 0; k < y->count; ++k) if (y->in[k].of == t) {
                if (y->kind == TERM_MAD && y->width > 2 && k < 2 && s->p->cg->fragment && (t->kind != TERM_DOT || adds_number(s,y)) && is_even(y->in+1-k,y->width)) return; /* a product of single lanes */
                int factor = k < 2 && y->kind == TERM_MAD && t->kind == TERM_DOT && t->base == BASE_HALF && y->width == 4 && s->p->cg->fragment && y->in[1-k].of->base == BASE_HALF; /* of the color */
                unsigned n = y->kind == TERM_JOIN || y->kind == TERM_DOT || y->widened || (y->base != t->base && !factor) || (t->kind != TERM_DOT && !added && !term_is_spread(y,k) && !is_subtracted(y,k)) ? 0 : repeated_lanes(t,y->in+k,y->width);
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
    for (unsigned k = 0; k < t->count; ++k) {
        Term *x = t->in[k].of;
        memset(t->in[k].lane,t->in[k].lane[0],width);
        if (t->base == BASE_HALF || only_uniforms(t) || x->kind != TERM_MUL || !only_uniforms(x) || x->width != 1) continue;
        x->width = x->widened = (uint8_t)width; /* and with it the product that it adds */
        x->live = t->live;
        for (unsigned l = 0; l < width; ++l) t->in[k].lane[l] = (uint8_t)l;
        for (unsigned j = 0; j < x->count; ++j) memset(x->in[j].lane,x->in[j].lane[0],width);
    }
}

static int has_uniforms(const Term *t, Search q) {
    if (is_uniform(t)) return 1;
    if (term_is_leaf(t) || t->kind == TERM_GUARD || is_switch(t)) return 0;
    if (!enters(plain_of(t),q,0)) return 1;
    /* The lanes of a value are not moved for their own sake. */
    if (t->kind == TERM_JOIN) for (unsigned k = 0; k < t->count; ++k) if (term_is_leaf(t->in[k].of) || t->in[k].of->width > 1) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (!has_uniforms(t->in[k].of,q)) return 0;
    return 1;
}
static int only_uniforms(const Term *t) { return has_uniforms(t,new_search(t)); }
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
    for (unsigned k = 0; k < t->count; ++k) while (t->in[k].of->kind == TERM_JOIN && !t->in[k].of->abreast && t->in[k].lane[0] <= LANE_W && !(term_is_scalar(t) && is_mapped(t->in[k].of))) {
        Use u = t->in[k], v = u.of->in[u.lane[0]];
        t->in[k].of = v.of;
        t->in[k].lane[0] = v.lane[0];
        t->in[k].negative = (uint8_t)(u.negative ^ (u.absolute ? 0 : v.negative));
        t->in[k].absolute = u.absolute | v.absolute;
    }
}
/* Operations on uniforms move to the secondary program. */
/* Hardware constants between the lanes of a vector are written together with the first variable. */
static void merge_constants(Select *s, Term *t) {
    unsigned constants = 0, lanes = 0, first = 0, end, singles = 0;
    if (t->kind != TERM_JOIN || t->width != 4 || t->base != BASE_FLOAT || t->gathered || !t->users.count) return;
    for (uint32_t i = 0; i < s->tops.count; ++i) if (s->tops.items[i] == t) return;
    for (unsigned l = 0; l < 4; ++l) {
        const Use *u = t->in+l;
        if (u->of->kind == TERM_LITERAL && !u->negative && !u->absolute && cg_constant_lane(u->of->bits[u->lane[0]]) >= 0) constants |= 1u<<l;
    }
    while (first < 4 && constants>>first & 1) ++first;
    if (!constants || first == 4) return;
    const Use *x = t->in+first;
    if (!is_register(s,x->of) || is_uniform(x->of) || x->of->base != BASE_FLOAT) return;
    for (unsigned l = 0; l < 4; ++l) if (t->in[l].of == x->of) { if (t->in[l].negative || t->in[l].absolute) return; lanes |= 1u<<l; }
    for (end = first; end < 4 && (constants | lanes)>>end & 1; ++end) {}
    if (end == 4 || !(constants & ((1u<<end)-1))) return;
    for (unsigned l = 0; l < 4; ++l) singles += !(constants>>l & 1) && is_register(s,t->in[l].of) && lane_total(same_source(t,l)) == 1;
    if (first && singles == 2 && lane_total(constants) == 2) return; /* one copy moves both variables */
    Use u = *x;
    for (unsigned l = 0; l < 4; ++l) u.lane[l] = constants>>l & 1 ? (uint8_t)cg_constant_lane(t->in[l].of->bits[t->in[l].lane[0]]) : lanes>>l & 1 ? t->in[l].lane[0] : (uint8_t)LANE_NONE;
    Term *y = copy_of(s,&u,4);
    y->live = (uint8_t)(constants | lanes);
    y->merged = 1;
    for (unsigned l = 0; l < 4; ++l) if (y->live>>l & 1) { t->in[l] = plain_use(y); t->in[l].lane[0] = (uint8_t)l; }
}
/* Whether a multiply-add selects the one behind the first three lanes of a vector itself. The last one of a color
 * cannot, it has halves. */
static int selects_one(const Select *s, const Term *y, const Use *u, const Term *t, unsigned n) {
    if (n != 3 || t->in[3].of->bits[t->in[3].lane[0]] != 0x3f800000u) return 0;
    for (uint32_t i = 0; i < s->tops.count; ++i) if (s->tops.items[i] == y) return 0;
    for (unsigned l = 0; l < 4; ++l) if (u->lane[l] != l) return 0;
    return 1;
}
/* Constants at the end of a vector are selected by the operations that read it. */
static void split_constants(Select *s, Term *t) {
    unsigned n = 4;
    if (t->kind != TERM_JOIN || t->width != 4 || t->base != BASE_FLOAT || t->gathered || !t->users.count) return;
    for (uint32_t i = 0; i < s->tops.count; ++i) if (s->tops.items[i] == t) return;
    while (n > 0 && t->in[n-1].of->kind == TERM_LITERAL && !t->in[n-1].negative && !t->in[n-1].absolute && cg_constant_lane(t->in[n-1].of->bits[t->in[n-1].lane[0]]) >= 0) --n;
    if (n < 2 || n > 3) return;
    int uniform = 1;
    for (unsigned l = 0; l < n; ++l) {
        uniform = uniform && t->in[l].of->kind == TERM_UNIFORM && !t->in[l].negative && !t->in[l].absolute;
        if (t->in[l].of->kind == TERM_LITERAL && cg_constant_lane(t->in[l].of->bits[t->in[l].lane[0]]) >= 0) return;
    }
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if (y->kind == TERM_DOT ? y->lanes != 4 : (!term_is_pair(y) && y->kind != TERM_MAD) || y->width != 4) return;
        for (unsigned k = 0; k < y->count && !uniform && term_is_pair(y); ++k) if (y->in[k].of != t && (y->in[k].of->kind == TERM_JOIN || has_constant(y->in+k,4) || !fits(cg_second_swizzles,y->in+k,15))) return;
        if (!uniform && y->in[0].of == y->in[1].of) return;
    }
    Term *copy = NULL;
    for (uint32_t i = 0; i < t->users.count; ++i) for (unsigned k = 0; k < t->users.items[i]->count; ++k) {
        Term *y = t->users.items[i];
        Use *u = y->in+k;
        if (u->of != t) continue;
        if (!uniform && y->kind == TERM_MAD && !selects_one(s,y,u,t,n)) { /* it reads a copy that has the constants */
            if (!copy) {
                Use x = plain_use(t);
                for (unsigned l = n; l < 4; ++l) x.lane[l] = (uint8_t)cg_constant_lane(t->in[l].of->bits[t->in[l].lane[0]]);
                copy = copy_of(s,&x,4);
            }
            u->of = copy;
            continue;
        }
        for (unsigned l = 0; l < 4; ++l) if (u->lane[l] <= LANE_W && u->lane[l] >= n) u->lane[l] = (uint8_t)cg_constant_lane(t->in[u->lane[l]].of->bits[t->in[u->lane[l]].lane[0]]);
    }
    t->width = t->count = (uint8_t)n;
    t->live = (uint8_t)((1u<<n)-1);
}
/* The constants behind a computed operand of a multiply-add are written with it, or with a copy of it. Only the ones
 * behind three lanes can be selected, and not by the last operation of a color. */
static void fill_factors(Select *s, Term *t) {
    int last = 0, computed = 0;
    if (is_register(s,t) || t->kind != TERM_MAD || t->width != 4 || t->base != BASE_FLOAT || only_uniforms(t)) return;
    for (uint32_t i = 0; i < s->tops.count; ++i) last |= s->tops.items[i] == t;
    for (unsigned k = 0; k < 3 && last; ++k) computed |= !is_register(s,t->in[k].of) && has_constant(t->in+k,4);
    for (unsigned k = 0; k < 3; ++k) {
        Use *u = t->in+k, x = *u;
        unsigned n = 0, constants = 0;
        if ((is_register(s,u->of) && !(is_uniform(u->of) ? !last || u->of->kind == TERM_LITERAL : computed)) || u->of->kind == TERM_JOIN || u->absolute || !has_constant(u,4) || (!last && listed("xyz1",u,4))) continue;
        while (n < 4 && u->lane[n] == n) ++n;
        while (constants < 4 && u->lane[3-constants] > LANE_W) ++constants;
        x.negative = 0;
        Term *y = n == u->of->width && n+constants == 4 && u->of->users.count == 1 && !is_register(s,u->of) ? absorb(s,u->of,u->lane,4) : NULL;
        if (!y) {
            y = copy_of(s,&x,4);
            y->secondary = (uint8_t)only_uniforms(u->of);
        }
        int negative = u->negative;
        *u = plain_use(y);
        u->negative = (uint8_t)negative;
    }
}
/* An operation of one lane that a vector repeats writes all of these lanes when it begins the vector. When other lanes
 * are there before, it writes one of them and the readers of the vector repeat it. */
static int reads_source(const Select *s, const Term *t, const Term *x);
static int reads_result(const Term *t, const Term *of, unsigned depth);
static void repeat_lane(Term *join, unsigned first, unsigned n) {
    for (uint32_t i = 0; i < join->users.count; ++i) for (unsigned k = 0; k < join->users.items[i]->count; ++k) {
        Use *u = join->users.items[i]->in+k;
        for (unsigned l = 0; l < 4 && u->of == join; ++l) if (u->lane[l] > first && u->lane[l] < first+n) u->lane[l] = (uint8_t)first;
    }
}
/* A product or sum in the first n lanes computes the other lanes as well when these belong to one of its operands. */
static int absorb_lanes(Term *join, unsigned n) {
    const Term *t = join->in[0].of, *x = join->in[n].of;
    unsigned k = 0;
    if ((t->kind != TERM_MUL && t->kind != TERM_ADD) || join->width != 4) return 0;
    for (unsigned l = n; l < 4; ++l) if (join->in[l].of != x || join->in[l].negative || join->in[l].absolute) return 0;
    while (k < 2 && (t->in[k].of != x || t->in[k].negative || t->in[k].absolute)) ++k;
    if (k == 2 || t->in[!k].of == x) return 0;
    Use whole = t->in[k], other = t->in[!k];
    int sum = t->kind == TERM_ADD, even = sum && n == 3 && whole.lane[0] == join->in[3].lane[0] && whole.lane[0] != LANE_W;
    for (unsigned l = n; l < 4 && !even; ++l) if (join->in[l].lane[0] != l) return 0;
    if (!even && (x->width != 4 || (is_texel(x) && whole.lane[0] == LANE_W && !sum))) return 0;
    for (unsigned l = 1; l < 4; ++l) {
        whole.lane[l] = l < n ? even ? whole.lane[0] : l : join->in[l].lane[0];
        other.lane[l] = l < n ? other.lane[0] : sum ? LANE_0 : LANE_1;
    }
    join->kind = t->kind;
    join->count = 2;
    if (t->place > join->place) join->place = t->place;
    join->in[0] = sum ? other : whole;
    join->in[1] = sum ? whole : other;
    if (even) return 1;
    join->sparse = 3;
    join->live = (uint8_t)(1u | (15u<<n & 15u));
    repeat_lane(join,0,n);
    return 1;
}
/* Operations that cannot repeat the lane themselves read a copy of the vector. */
static void copy_repeated(Select *s, Term *join) {
    Term *copy = NULL;
    for (uint32_t i = 0; i < join->users.count; ++i) {
        Term *t = join->users.items[i];
        for (unsigned k = 0; k < t->count; ++k) {
            Use *u = t->in+k;
            if (u->of != join || t->width != 4 || fits(cg_second_swizzles,u,15)) continue;
            if (t->kind != TERM_MAD && !(term_is_pair(t) && t->in[!k].negative)) continue;
            if (!copy) {
                Use x = *u;
                x.negative = x.absolute = 0;
                copy = copy_of(s,&x,4);
                copy->direct = 1;
            }
            for (unsigned l = 0; l < 4; ++l) u->lane[l] = (uint8_t)l;
            u->of = copy;
        }
    }
}
/* The alpha of a texel is a value of its own behind a discard. The vector takes it from the register of the texel. */
static void leave_alpha(Select *s, Term *join) {
    if (!s->p->cg->fragment || s->early || !s->p->discards || join->kind != TERM_JOIN || join->width != 4 || join->base != BASE_FLOAT || join->gathered) return;
    Use *u = join->in+3;
    if (!(is_texel(u->of) || u->of->kind == TERM_SAMPLE) || u->of->base != BASE_FLOAT || u->lane[0] != LANE_W || u->negative || u->absolute || join->in[0].of == u->of) return;
    u->unified = 1;
}
static void order_operands(Select *s, Term *t);
/* A product whose last lane a discard reads and the color keeps: this lane is computed in the place that it has in the color,
 * and the operation behind the discard is written around it. */
static Term *tested_color(const Select *s, const Result *r) {
    const Ref *a = r->lane;
    Term *y = a[3].of, *x = a->of;
    if (!s->p->cg->fragment || s->early || !s->p->discards || s->cg->hints.unsplit || r->test || r->width != 4) return NULL;
    if (y->kind != TERM_MUL || !y->firm || y->width != 4 || y->base != BASE_FLOAT || a[3].lane != LANE_W || a[3].negative || a[3].absolute || only_uniforms(y)) return NULL;
    if (x == y || x->width != 3 || x->base != BASE_FLOAT || only_uniforms(x) || !(term_is_pair(x) || x->kind == TERM_MAD)) return NULL;
    if (x->kind == TERM_MAD && x->in[2].of == y && x->in[0].of->base == BASE_HALF && x->in[1].of->base == BASE_HALF) return NULL; /* a product of halves is added in an internal register, see adds_halves */
    for (unsigned l = 0; l < 3; ++l) if (a[l].of != x || a[l].lane != l || a[l].negative || a[l].absolute) return NULL;
    return y;
}
static void read_alpha(Select *s, Term *t) {
    for (unsigned k = 0; k < t->count && t != s->alpha && t->kind != TERM_JOIN; ++k) if (t->in[k].of == s->torn && t->in[k].lane[0] == LANE_W && is_even(t->in+k,term_reads(t))) { /* in all places */
        t->in[k].of = s->alpha;
        memset(t->in[k].lane,LANE_X,term_reads(t));
    }
}
static void split_tested(Select *s, Result *r) {
    Term *y = tested_color(s,r);
    if (!y) return;
    order_operands(s,y);
    Term *x = NEW(s->cg,Term);
    *x = *y;
    x->width = x->live = 1;
    x->users.count = 0;
    x->users.items = NULL;
    for (unsigned k = 0; k < x->count; ++k) x->in[k] = term_pick(y->in+k,(uint8_t[4]){LANE_W},1);
    *PUSH(s->cg,s->p->terms) = x;
    s->torn = y;
    s->alpha = x;
    walk(s,read_alpha);
    for (uint32_t i = 0; i < s->p->results.count; ++i) for (unsigned l = 0; l < s->p->results.items[i].width; ++l) {
        Ref *a = s->p->results.items[i].lane+l;
        if (s->p->results.items[i].test && a->of == y && a->lane == LANE_W) { a->of = x; a->lane = LANE_X; }
    }
    r->lane[3].of = x;
    r->lane[3].lane = LANE_X;
    y->width = 3;
    y->live = 7;
}
/* Whether another output than this one has lanes of the value. */
static int written_beside(const Select *s, const Term *t, const Result *but) {
    for (uint32_t i = 0; i < s->p->results.count; ++i) for (unsigned l = 0; l < s->p->results.items[i].width; ++l) if (s->p->results.items[i].lane[l].of == t && s->p->results.items+i != but) return 1;
    return 0;
}
/* A variable whose lanes are all read with the sign that they have, or one of them for all. */
static int is_plain_fill(const Use *u, unsigned width) {
    return (u->of->kind == TERM_INPUT || u->of->kind == TERM_UNIFORM) && !u->negative && !u->absolute && (is_even(u,width) || (u->of->width >= width && in_order(u,width)));
}
/* The last lane takes part in an operation on the others with a constant that leaves it as it is. */
static void fill_lane(Result *r, Term *x, Use *own, Use *fill, unsigned first, unsigned count) {
    for (unsigned l = 0; l < 4; ++l) if (l < first || l >= first+count) fill->lane[l] = x->kind == TERM_ADD ? LANE_0 : LANE_1;
    for (unsigned l = 0; l < 4; ++l) own->lane[l] = (uint8_t)(own->of->width == 1 ? 0 : l);
    x->width = 4;
    x->live = 15;
    x->torn = 4;
    for (unsigned l = 0; l < 4; ++l) { r->lane[l].of = x; r->lane[l].lane = (uint8_t)l; }
}
/* Only the last lane of a vector changes. */
static int changes_last(Select *s, Result *r) {
    const Ref *a = r->lane;
    Term *x = a[3].of, *y = a->of;
    if (r->width != 4 || r->test || !term_is_pair(x) || (x->kind != TERM_MUL && x->kind != TERM_ADD) || x->width != 1 || x->base != BASE_FLOAT || is_leaf(s,x) || a[3].negative || a[3].absolute || written_beside(s,x,r)) return 0;
    for (unsigned l = 0; l < 3; ++l) if (a[l].of != y || a[l].lane != l || a[l].negative || a[l].absolute) return 0;
    unsigned k = x->in[1].of == y;
    Use *own = x->in+k, *fill = x->in+!k;
    if (own->of != y || fill->of == y || own->lane[0] != LANE_W || own->negative || own->absolute || y->width != 4 || y->base != BASE_FLOAT || is_leaf(s,y) || only_uniforms(y) || y->users.count != 1 || written_beside(s,y,r) || !is_plain_fill(fill,1)) return 0;
    if (!(term_is_pair(y) || y->kind == TERM_MAD || y->kind == TERM_DOT)) return 0;
    for (unsigned j = 0; j < 2 && x->kind == TERM_MUL && y->kind == TERM_MUL && is_uniform(fill->of); ++j) if (is_uniform(y->in[j].of)) return 0; /* the secondary program multiplies the uniforms */
    fill->lane[3] = fill->lane[0];
    fill_lane(r,x,own,fill,3,1);
    return 1;
}
/* A multiply-add of an attribute and a vector that lies in an internal register. */
static int leads_pair(const Select *s, const Term *t) {
    const Term *x = t->in[1].of;
    return t->kind == TERM_MAD && t->in[0].of->kind == TERM_INPUT && !is_leaf(s,x) && x->width == 4 && (x->kind == TERM_DOT || term_is_pair(x));
}
/* A color whose first three lanes a vertex program changes after all four are computed: its last lane is an operation of its own. When the
 * sum reads the others from a register, they are computed by parts and the last lane comes between them. */
static void split_color(Select *s, Result *r) {
    const Ref *a = r->lane;
    Term *y = r->width == 4 ? a[3].of : NULL, *x = a->of;
    if (changes_last(s,r)) return;
    int number = y && y->width == 1; /* for all lanes */
    if (!y || r->test || x == y || (!number && y->width != 4) || y->base != BASE_FLOAT || a[3].lane != (number ? LANE_X : LANE_W) || a[3].negative || a[3].absolute || is_leaf(s,y) || only_uniforms(y) || !(term_is_pair(y) || y->kind == TERM_MAD || y->kind == TERM_DOT)) return;
    if (number && y->users.count > 1 && !written_beside(s,y,r)) { /* several operations read it: the color gets a copy */
        for (uint32_t i = 0; i < y->users.count; ++i) if (y->users.items[i]->width != 3) return;
        Use u = plain_use(y);
        r->lane[3].of = copy_of(s,&u,1);
        return;
    }
    if (x->width != 3 || x->base != BASE_FLOAT || (x->kind != TERM_ADD && x->kind != TERM_MUL && x->kind != TERM_MAD) || y->users.count != 1 || y->users.items[0] != x || written_beside(s,y,r) || written_beside(s,x,r)) return;
    unsigned k = 0;
    for (unsigned l = 0; l < 3; ++l) if (a[l].of != x || a[l].lane != l || a[l].negative || a[l].absolute) return;
    while (k < x->count && x->in[k].of != y) ++k;
    for (unsigned j = k+1; j < x->count; ++j) if (x->in[j].of == y) return;
    for (unsigned l = 0; l < 3; ++l) if (x->in[k].lane[l] != (number ? LANE_X : l)) return;
    const Term *other = x->in[!k].of;
    Use *own = x->in+k, *fill = x->in+!k;
    int dot = number && y->kind == TERM_DOT; /* which computes as many equal lanes as are read */
    int filled = term_is_pair(x) && !(x->kind == TERM_ADD && y->kind == TERM_MUL) && !own->negative && !own->absolute && is_plain_fill(fill,3) && (!number || (!is_even(fill,3) && (dot || y->kind == TERM_MIN || y->kind == TERM_MAX)));
    if (dot && (filled || x->kind == TERM_MAD)) {
        y->width = 4;
        y->live = 15;
        for (unsigned l = 0; l < 4; ++l) own->lane[l] = (uint8_t)l;
        r->lane[3].lane = LANE_W;
        number = 0;
    }
    if (filled) {
        fill_lane(r,x,own,fill,0,3);
        return;
    }
    const Use *product = x->kind == TERM_MAD && k == 2 ? x->in : x->kind == TERM_ADD && other->kind == TERM_MUL && !is_leaf(s,other) ? other->in : NULL;
    if (number && term_is_pair(y) && !own->negative && !own->absolute && product && !(is_even(product,3) && is_even(product+1,3))) {
        /* both halves of the vector are equal: they are computed once, in the last two lanes of the color, and read from there */
        y->width = 2;
        y->live = 3;
        y->torn = 5;
        for (unsigned j = 0; j < y->count; ++j) memset(y->in[j].lane,y->in[j].lane[0],4);
        own->lane[1] = LANE_Y;
        r->lane[3].lane = LANE_Y;
        return;
    }
    if (number) {
        if (x->kind == TERM_MAD || is_even(fill,3)) { /* it is copied behind the last operation that reads it */
            Use u = plain_use(y);
            Term *copy = copy_of(s,&u,1);
            r->lane[3].of = copy;
        }
        return;
    }
    int fused = x->kind == TERM_ADD && y->kind == TERM_MUL && !x->unfused && !x->in[k].absolute && !(other->kind == TERM_MUL && !is_leaf(s,other) && other->users.count == 1);
    if (!fused && (term_is_pair(y) || y->kind == TERM_MAD) && !is_leaf(s,y->in[0].of) && is_leaf(s,y->in[1].of)) { /* the variable is the first operand */
        Use u = y->in[0];
        y->in[0] = y->in[1];
        y->in[1] = u;
    }
    if (x->kind == TERM_MUL) return;
    Term *z = NEW(s->cg,Term);
    *z = *y;
    z->width = z->live = 1;
    z->kept = 1;
    z->users.count = 0;
    z->users.items = NULL;
    Term whole = *y; /* whose operands have their order */
    if (fused && is_even(whole.in,4) != is_even(whole.in+1,4)) { /* a number is the second operand */
        if (is_even(whole.in,4)) { whole.in[0] = y->in[1]; whole.in[1] = y->in[0]; }
    } else if (fused) order_operands(s,&whole);
    for (unsigned j = 0; j < z->count; ++j) if (y->kind != TERM_DOT) z->in[j] = term_pick(whole.in+j,(uint8_t[4]){LANE_W},1);
    if (!fused && leads_pair(s,z)) {
        Use u = z->in[0];
        z->in[0] = z->in[1];
        z->in[1] = u;
    }
    *PUSH(s->cg,s->p->terms) = z;
    r->lane[3].of = z;
    r->lane[3].lane = LANE_X;
    y->width = 3;
    y->live = 7;
    z->torn = 3;
    if (fused || s->torn || s->cg->hints.unsplit) return;
    z->sequence = 0;
    s->torn = y;
    s->alpha = z;
    y->torn = 1;
    z->torn = 2;
}
/* Whether another operation reads the texel x of a vector as well. */
static int read_elsewhere(const Term *join, const Term *x) {
    for (unsigned v = 0; v < 16; ++v) {
        const Term *y = related(x,v);
        for (uint32_t i = 0; y && i < y->users.count; ++i) if (y->users.items[i] != join) return 1;
    }
    return 0;
}
static void settle_repeated(Select *s, Term *join) {
    unsigned first = 0, n = 1;
    if (join->kind != TERM_JOIN || join->width < 3 || join->base != BASE_FLOAT || join->gathered || !join->users.count) return;
    for (uint32_t i = 0; i < s->tops.count; ++i) if (s->tops.items[i] == join) return;
    while (first < join->width && is_register(s,join->in[first].of)) ++first;
    if (first == join->width) return;
    Term *t = join->in[first].of;
    while (first+n < join->width && join->in[first+n].of == t) ++n;
    if (n < 2 || t->width != 1 || t->base != BASE_FLOAT || t->users.count != 1 || !(term_is_pair(t) || t->kind == TERM_MAD || t->kind == TERM_FRACTION || is_function(t))) return;
    for (unsigned l = 0; l < join->width; ++l) {
        const Term *x = join->in[l].of;
        int computed = !first && n == 3 && l == 3 && join->width == 4 && s->p->cg->fragment && !s->early && t->kind != TERM_FRACTION && !is_function(t) && !join->in[3].negative && !join->in[3].absolute && join->in[3].lane[0] == LANE_W && x->width == 4 && x->base == BASE_FLOAT && !only_uniforms(x) && (x->kind == TERM_SAMPLE || term_is_pair(x));
        if (l >= first && l < first+n ? join->in[l].negative || join->in[l].absolute : !is_register(s,x) && !computed) return;
    }
    if (!first && first+n < join->width && absorb_lanes(join,n)) { copy_repeated(s,join); return; }
    int opened = first > 0;
    if (!first && !is_function(t) && t->kind != TERM_FRACTION && first+n < join->width) {
        const Use *u = join->in+n;
        opened = u->of->width > 2 && (is_texel(u->of) || u->of->kind == TERM_SAMPLE ? reads_source(s,t,u->of) || read_elsewhere(join,u->of) : is_register(s,u->of) ? u->of->kind != TERM_LITERAL : reads_result(t,u->of,8));
        for (unsigned l = n; l < join->width; ++l) opened = opened && (join->in[l].of != u->of || join->in[l].lane[0] == l);
    }
    if (!opened || only_uniforms(t)) {
        t->width = (uint8_t)n;
        t->live = (uint8_t)((1u<<n)-1);
        if (t->kind != TERM_DOT) t->widened = (uint8_t)n;
        for (unsigned k = 0; k < t->count; ++k) memset(t->in[k].lane,t->in[k].lane[0],n);
        for (unsigned l = 0; l < n; ++l) join->in[first+l].lane[0] = (uint8_t)l;
        return;
    }
    repeat_lane(join,first,n);
    copy_repeated(s,join);
    for (unsigned l = 1; l < n; ++l) join->in[first+l].lane[0] = LANE_NONE;
}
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

static int finds(const Term *t, const Term *of, Search q) {
    if (t == of) return 1;
    if (!enters(visit_of(t),q,0)) return 0;
    if (t->under && finds(t->under,of,q)) return 1;
    for (unsigned k = 0; k < t->count && !term_is_leaf(t); ++k) if (finds(t->in[k].of,of,q)) return 1;
    return 0;
}
static int reaches(const Term *t, const Term *of) { return of && finds(t,of,new_search(of)); }
/* Two neighbouring lanes that one register pair of a uniform holds, or two uniforms of one lane. */
static int is_uniform_pair(const Use *u) {
    return u->of->kind == TERM_UNIFORM && u->of == u[1].of && u->of->width > 1 && !(u->lane[0] & 1) && u[1].lane[0] == u->lane[0]+1u;
}
/* A row whose halves the main program loads from different registers. */
static void read_twin(Select *s, Term *t) {
    t->secondary = 1;
    t->web = new_web(s,BANK_SA,4,t);
    t->web->covered = 15;
    for (unsigned h = 0; h < 2; ++h) {
        t->web->twin[h] = leaf_web(s,t->in[2*h].of);
        t->web->twin_at[h] = t->in[2*h].lane[0];
    }
}
/* Half of a row is put together in registers of its own. */
static void gather_half(Select *s, Term *t, unsigned at) {
    if (at+1 == t->width) { /* a single lane, which may turn out to lie well */
        Use u = t->in[at];
        memset(u.lane,u.lane[0],4);
        Term *x = copy_of(s,&u,2);
        x->live = 1;
        x->secondary = x->direct = 1;
        x->place = t->place;
        x->web = new_web(s,BANK_NONE,1,x);
        t->in[at] = plain_use(x);
        return;
    }
    Term *y = NEW(s->cg,Term);
    y->kind = TERM_JOIN;
    y->base = t->base;
    y->width = y->count = 2;
    y->live = 3;
    y->place = t->place;
    y->secondary = 1;
    y->web = new_web(s,BANK_NONE,2,y);
    y->web->part = at ? 2 : 1;
    for (unsigned l = 0; l < 2; ++l) {
        y->in[l] = t->in[at+l];
        t->in[at+l] = (Use){y,{(uint8_t)l,0,0,0},0,0,0,0,0,0,NULL,0,0};
    }
}
/* A row that has one half of a uniform where it belongs keeps it there, and only the other half is built. The main
 * program loads both at once. */
static int change_uniform(Select *s, Term *t) {
    const Term *x = t->in[0].of;
    unsigned same = 0;
    if (t->base != BASE_FLOAT || x->kind != TERM_UNIFORM || x->width < 2 || t->in[0].lane[0]) return 0;
    for (unsigned l = 0; l < t->width; ++l) {
        if (t->in[l].of->kind != TERM_UNIFORM) return 0;
        same |= (unsigned)(t->in[l].of == x && t->in[l].lane[0] == l)<<l;
    }
    if ((same & 11) == 11) return 0;
    if ((same & 3) == 3) {
        if (t->width == 3 ? t->in[2].of->width < 2 || t->in[2].lane[0] & 1 : !is_uniform_pair(t->in+2)) gather_half(s,t,2);
    } else if (same>>2 == 3) gather_half(s,t,0);
    else return 0;
    read_twin(s,t);
    return 1;
}
static void gather_row(Select *s, Term *t);
/* Neighbouring uniform lanes of a vector with other lanes are a vector of their own. */
static void gather_uniforms(Select *s, Term *t) {
    if (!s->p->cg->fragment || t->base != BASE_FLOAT || t->width < 3 || t->gathered) return;
    for (unsigned first = 0, n; first < t->width; first += n) {
        const Use *u = t->in+first;
        unsigned alone = 1, whole = 1, plain = 1, high = 0;
        for (n = 0; first+n < t->width && only_uniforms(u[n].of) && !u[n].negative && !u[n].absolute; ++n) {
            alone = alone && u[n].of == u->of;
            whole = whole && u[n].of == u->of && !(u->lane[0] & 1) && u[n].lane[0] == u->lane[0]+n;
            plain = plain && u[n].of->kind == TERM_UNIFORM;
            high = high || u[n].lane[0] > LANE_Y;
        }
        if (!n) { n = 1; continue; }
        if (n < 2 || n == t->width || !plain || whole || (first && (alone || high || n > 2))) continue;
        Term *y = NEW(s->cg,Term);
        y->kind = TERM_JOIN;
        y->base = t->base;
        y->width = y->count = (uint8_t)n;
        y->live = (uint8_t)((1u<<n)-1);
        y->place = t->place;
        for (unsigned l = 0; l < n; ++l) {
            y->in[l] = u[l];
            t->in[first+l] = (Use){y,{(uint8_t)l,0,0,0},0,0,0,0,0,0,NULL,0,0};
        }
        gather_row(s,y);
    }
}
/* A lane of the secondary program that another register pair needs, in the first or the second register of a pair. */
static Use lane_aside(Select *s, const Use *u, unsigned at) {
    Use x = *u;
    memset(x.lane,x.lane[0],4);
    Term *y = copy_of(s,&x,at+1);
    y->live = (uint8_t)(1u<<at);
    y->secondary = 1;
    y->upper = (uint8_t)at;
    y->stored = u->of->kind == TERM_LITERAL && u->of->width == 1 && cg_constant_lane(u->of->bits[0]) >= 0;
    x = plain_use(y);
    memset(x.lane,(int)at,4);
    return x;
}
static int is_same_variable(const Use *a, const Use *b) { return a->of == b->of || (a->of->kind == TERM_LITERAL && b->of->kind == TERM_LITERAL); }
static uint32_t literal_lane(const Use *u) { return u->of->bits[u->lane[0]]; }
/* The given lanes of a vector as a product with one, if they are lanes of one uniform and constants of the hardware. Two equal constants of which one comes first are moved. */
static int multiply_lanes(Select *s, Term *t, unsigned lanes) {
    const Use *u = NULL;
    const uint32_t *value = NULL;
    Use x = {0};
    unsigned numbers = 0, width = 0;
    int equal = 1;
    for (unsigned l = 0; l < 4; ++l) {
        const Use *v = t->in+l;
        x.lane[l] = LANE_NONE;
        if (!(lanes>>l & 1)) continue;
        width = l+1;
        if (v->of->kind == TERM_LITERAL) {
            int lane = cg_constant_lane(literal_lane(v));
            if (lane < 0) return 0;
            x.lane[l] = (uint8_t)lane;
            if (value && *value != literal_lane(v)) equal = 0;
            if (!value) value = v->of->bits+v->lane[0];
            ++numbers;
            continue;
        }
        if (u && u->of != v->of) return 0;
        if (!numbers) equal = 0;
        u = v;
        x.lane[l] = v->lane[0];
    }
    if (!u && lanes == 3 && !equal) { /* two constants that no instruction loads at once */
        uint32_t bits[2] = {literal_lane(t->in),literal_lane(t->in+1)};
        unsigned slot;
        uint8_t lane[2];
        if (cg_constant_pair(bits,&slot,lane)) return 0;
        u = t->in;
    }
    if (!u || !numbers || (equal && numbers > 1)) return 0;
    x.of = u->of;
    Term *y = copy_of(s,&x,width);
    y->live = (uint8_t)lanes;
    y->secondary = 1;
    y->sides = 4;
    y->turn = lanes & 1 ? 1 : 2;
    for (unsigned l = 0; l < 4; ++l) if (lanes>>l & 1) { t->in[l] = plain_use(y); memset(t->in[l].lane,(int)l,4); }
    return 1;
}
/* The literals of a vector lie in the pool, those of the pair together. */
static void pool_lanes(Select *s, Term *t, Use *pair) {
    uint32_t bits[4];
    unsigned place[4] = {0}, found = 0;
    for (unsigned l = 0; l < 4; ++l) {
        unsigned k = 0;
        if (t->in[l].of->kind != TERM_LITERAL) continue;
        while (k < found && bits[k] != literal_lane(t->in+l)) ++k;
        if (k == found) bits[found++] = literal_lane(t->in+l);
        place[l] = k;
    }
    if (found > 2) {
        for (unsigned l = 0; l < 2; ++l) bits[l] = literal_lane(pair+l);
        Term *row = term_constants(s->p,BASE_FLOAT,bits,2);
        for (unsigned l = 0; l < 2; ++l) { pair[l] = plain_use(row); memset(pair[l].lane,(int)l,4); }
        return;
    }
    Term *row = term_constants(s->p,BASE_FLOAT,bits,found);
    for (unsigned l = 0; l < 4; ++l) if (t->in[l].of->kind == TERM_LITERAL) { t->in[l] = plain_use(row); memset(t->in[l].lane,(int)place[l],4); }
}
static Term *join_pair(Select *s, const Term *t, Use *pair) {
    Term *y = NEW(s->cg,Term);
    y->kind = TERM_JOIN;
    y->base = t->base;
    y->width = y->count = 2;
    y->live = 3;
    y->place = t->place;
    y->secondary = 1;
    for (unsigned l = 0; l < 2; ++l) { y->in[l] = pair[l]; pair[l] = plain_use(y); memset(pair[l].lane,(int)l,4); }
    return y;
}
/* A variable that a product shares with the one for the other lanes is the same factor in both. */
static void follow_product(Term *t, const Term *first) {
    if (t->kind != TERM_MUL || t->width != 1 || first->kind != TERM_MUL || first->width != 3) return;
    for (unsigned k = 0; k < 2; ++k) {
        const Term *x = t->in[k].of;
        if (x->kind != TERM_INPUT && x->kind != TERM_UNIFORM) continue;
        if ((first->in[0].of == x) == (first->in[1].of == x)) continue;
        t->like = x;
        t->before = first;
        t->like_at = first->in[0].of == x ? 1 : 2;
        return;
    }
}
/* The constants beside the last lane of a sum that does not join its products are a row of the secondary program, which the
 * main program loads at once. */
static void gather_constants(Select *s, Term *t) {
    if (!s->p->cg->fragment || t->kind != TERM_ADD || t->width != 4 || t->base != BASE_FLOAT) return;
    for (unsigned k = 0; k < 2; ++k) {
        Use *u = t->in+k, last;
        const Term *other = t->in[1-k].of;
        uint32_t bits[4], value;
        unsigned place[3], found = 0, hard = 0;
        if (u->negative || u->absolute) continue;
        if (u->of->kind == TERM_JOIN && u->of->width == 4 && in_order(u,4) && u->of->users.count == 1) {
            last = u->of->in[3];
            for (unsigned l = 0; l < 3; ++l) hard += 4*(u->of->in[l].of->kind != TERM_LITERAL || u->of->in[l].negative || u->of->in[l].absolute);
        } else if (u->lane[0] >= LANE_0 && u->lane[1] >= LANE_0 && u->lane[2] >= LANE_0 && u->lane[3] <= LANE_W && u->lane[0] < LANE_NONE && u->lane[1] < LANE_NONE && u->lane[2] < LANE_NONE) {
            last = *u;
            memset(last.lane,u->lane[3],4);
        } else continue;
        if (hard || only_uniforms(last.of)) continue;
        for (unsigned l = 0; l < 3; ++l) {
            if (u->of->kind == TERM_JOIN && u->of->width == 4) value = literal_lane(u->of->in+l);
            else term_constant(u,l,&value);
            hard += cg_constant_lane(value) >= 0;
            for (place[l] = 0; place[l] < found && bits[place[l]] != value;) ++place[l];
            if (place[l] == found) bits[found++] = value;
        }
        if (hard == 3 && term_is_leaf(last.of)) continue;
        Term *row = term_constants(s->p,BASE_FLOAT,bits,found);
        Term *join = NEW(s->cg,Term);
        join->kind = TERM_JOIN;
        join->base = t->base;
        join->width = join->count = 4;
        join->live = 15;
        join->place = t->place;
        for (unsigned l = 0; l < 3; ++l) { join->in[l] = plain_use(row); memset(join->in[l].lane,(int)place[l],4); }
        if (found < 3 || hard == 3) {
            Term *y = NEW(s->cg,Term);
            y->kind = TERM_JOIN;
            y->base = t->base;
            y->width = y->count = 3;
            y->live = 7;
            y->place = t->place;
            y->secondary = 1;
            y->sides = hard == 3 ? 4 : 6;
            for (unsigned l = 0; l < 3; ++l) { y->in[l] = hard == 3 ? plain_use(term_constants(s->p,BASE_FLOAT,bits+place[l],1)) : join->in[l]; join->in[l] = plain_use(y); memset(join->in[l].lane,(int)l,4); }
        }
        join->in[3] = last;
        *u = plain_use(join);
        t->unfused = 1;
        if (other->kind != TERM_JOIN || same_source(other,0) != 7) continue;
        follow_product(last.of,other->in[0].of);
        if (last.of->kind == TERM_MUL) for (unsigned l = 0; l < 2; ++l) follow_product(last.of->in[l].of,other->in[0].of);
    }
}
/* So does a sum of two such rows that begin with whole variables or operations, one of which computes its last lane. */
static void note_rows(Select *s, Term *t) {
    unsigned computed = 0;
    if (!s->p->cg->fragment || t->kind != TERM_ADD || t->width != 4 || t->base != BASE_FLOAT || t->unfused) return;
    for (unsigned k = 0; k < 2; ++k) {
        const Use *u = t->in+k;
        const Term *x = u->of;
        if (u->negative || u->absolute || x->kind != TERM_JOIN || x->width != 4 || !in_order(u,4) || x->users.count != 1 || x->secondary) return;
        if (same_source(x,0) != 7 || x->in[0].negative || x->in[0].absolute || x->in[3].negative || x->in[3].absolute || x->in[0].of->kind == TERM_LITERAL) return;
        computed += !term_is_leaf(x->in[3].of) && !only_uniforms(x->in[3].of);
    }
    if (computed == 1) t->unfused = 1;
}
static void lead_factor(Term *t) {
    if (!t->like_at || t->before->at >= t->at || t->in[t->like_at-1].of == t->like || t->in[2-t->like_at].of != t->like) return;
    Use x = t->in[0];
    t->in[0] = t->in[1];
    t->in[1] = x;
}
/* A color of which an operation computes one lane and uniforms or constants give the others. The secondary program puts the
 * other register pair together, and the color is packed from both pairs. It is one vector when a variable of its first lanes
 * is in the last one too, or when the last pair is not that of the first lane. */
static int gather_sides(Select *s, Term *t) {
    unsigned at = 4, varying = 0, numbers = 0, hard = 0;
    if (!s->p->cg->fragment || t->kind != TERM_JOIN || t->width != 4 || t->base != BASE_FLOAT || t->gathered || t->users.count != 1 || !t->users.items[0]->color) return 0;
    for (unsigned l = 0; l < 4; ++l) {
        const Use *u = t->in+l;
        const Term *x = u->of;
        if (u->negative || u->absolute) return 0;
        if (x->kind == TERM_LITERAL) { ++numbers; hard += cg_constant_lane(literal_lane(u)) >= 0; }
        else if (x->kind == TERM_INPUT || x->kind == TERM_QUERY) { if (x->base != BASE_FLOAT) return 0; varying |= 1u<<l; }
        else if (x->kind != TERM_UNIFORM) {
            if (at < 4 || x->width != 1 || x->kind < TERM_MUL || x->kind > TERM_MAD || only_uniforms(x) || x->users.count != 1) return 0;
            at = l;
        }
    }
    if (at == 4) return 0;
    if (!at) { /* its other lanes are a row of their own */
        if (varying || numbers == 3 || !numbers) {
            if (varying || numbers < 3 || numbers == hard) return 0;
            uint32_t bits[4];
            unsigned found = 0, place[4];
            for (unsigned l = 1; l < 4; ++l) {
                for (place[l] = 0; place[l] < found && bits[place[l]] != literal_lane(t->in+l);) ++place[l];
                if (place[l] == found) bits[found++] = literal_lane(t->in+l);
            }
            Term *row = term_constants(s->p,BASE_FLOAT,bits,found);
            for (unsigned l = 1; l < 4; ++l) { t->in[l] = plain_use(row); memset(t->in[l].lane,(int)place[l],4); }
            return 1;
        }
        const Use *u = t->in+1;
        if (numbers != hard || u->of->kind != TERM_UNIFORM || (u->lane[0] == 1 && u->of->width == 4)) return 0;
        if (t->in[3].of->kind == TERM_LITERAL) return multiply_lanes(s,t,14);
        return t->in[2].of->kind == TERM_LITERAL && t->in[3].of != u->of && multiply_lanes(s,t,6);
    }
    unsigned first = at < 2 ? 2 : 0, beside = at^1;
    Use *pair = t->in+first, *other = t->in+beside;
    int hardware = numbers == hard, uniform = !(varying>>beside & 1), literal = other->of->kind == TERM_LITERAL;
    if (at == 3 && varying>>beside & 1 && hardware && numbers == 2 && literal_lane(pair) != literal_lane(pair+1)) return 0;
    if (varying>>first & 3) {
        if (first && uniform) {
            if (other->lane[0] & 1 || (literal && hardware)) *other = lane_aside(s,other,0);
            t->integers = 1;
        }
        return first && uniform;
    }
    int shared = uniform && at == 2 && (is_same_variable(other,pair) || is_same_variable(other,pair+1));
    if (hardware && first && !literal && (pair[0].of->kind == TERM_LITERAL || pair[1].of->kind == TERM_LITERAL)) return 0;
    if (hardware && literal && at == 2 && !shared) return 0;
    if (!first && (multiply_lanes(s,t,3u|(uniform && (shared || at == 3) ? 1u<<beside : 0)) || (!shared && hardware && !literal && multiply_lanes(s,t,3)))) {
        t->sides = shared ? 2 : 1;
        t->integers = shared ? 8 : 0;
        if (other->of->kind == TERM_UNIFORM && at == 3 && (leaf_web(s,other->of)->index+other->lane[0]) & 1) { *other = lane_aside(s,other,0); other->of->turn = 2; }
        return 1;
    }
    if (numbers && !hardware) pool_lanes(s,t,pair);
    int same = is_same_variable(pair,pair+1), direct = !first || (same && is_same_variable(pair,other)), whole = first ? !direct : shared, one = pair[0].of == pair[1].of && pair[0].lane[0] == pair[1].lane[0];
    unsigned integers = first && uniform;
    if (whole && first) for (unsigned l = 2; l < 4 && uniform; ++l) if (!same && is_same_variable(t->in+l,other)) integers |= 1u<<l;
    if (whole && !first) integers = 8;
    int natural = pair[0].of == pair[1].of && !(pair[0].lane[0] & 1) && pair[1].lane[0] == pair[0].lane[0]+1 && !(hardware && pair->of->kind == TERM_LITERAL);
    int row = !natural && !(first && whole && (same || integers > 1));
    if (row && !one && !first && uniform && !(hardware && pair[0].of->kind == TERM_LITERAL && pair[1].of->kind == TERM_LITERAL)) for (unsigned k = 0; k < 2; ++k) if (k == (beside & 1) && pair[k].of == other->of && pair[k].lane[0] == other->lane[0]) { /* the row has it in the right place */
        if (hardware) join_pair(s,t,pair)->sides = 4;
        else join_pair(s,t,pair)->sides = 6;
        *other = pair[k];
        t->sides = whole ? 2 : 1;
        t->integers = (uint8_t)integers;
        return 1;
    }
    int behind = first || (!one && row && uniform && is_same_variable(pair,other) && !(hardware && literal)); /* the row replaces lanes of what is moved */
    if (!first && at == 3 && uniform && ((leaf_web(s,other->of)->index+other->lane[0]) & 1 || (hardware && literal))) { *other = lane_aside(s,other,0); other->of->turn = behind ? 1 : 2; }
    Use moved[4];
    for (unsigned l = 0; l < 4; ++l) if (integers>>l & 1 && ((t->in[l].lane[0]^l) & 1 || (hardware && t->in[l].of->kind == TERM_LITERAL))) {
        unsigned k = l & 1;
        moved[l] = t->in[l];
        while (k < l && !(integers>>k & 1 && t->in[k].of->sides == 5 && moved[k].of->kind == TERM_LITERAL && moved[l].of->kind == TERM_LITERAL && literal_lane(moved+k) == literal_lane(moved+l))) k += 2;
        if (k < l) { t->in[l] = t->in[k]; continue; }
        t->in[l] = lane_aside(s,t->in+l,l & 1);
        t->in[l].of->turn = behind ? 1 : 2;
        t->in[l].of->sides = 5;
    }
    if (row) {
        Term *y = join_pair(s,t,pair);
        y->taken = one && numbers && !hardware;
        y->sides = hardware ? 4 : 6;
        y->turn = behind ? 2 : 1;
    }
    t->sides = whole ? 2 : 1;
    t->integers = (uint8_t)integers;
    return 1;
}
/* A uniform beside a product or sum with it, or with the neighbouring lane, is an operation with one or zero itself. */
static Term *merge_pair(Select *s, const Term *t, unsigned at) {
    const Use *u = t->in+at;
    const Term *x = t->in[1-at].of;
    if ((x->kind != TERM_MUL && x->kind != TERM_ADD) || x->width != 1 || x->users.count != 1 || !term_is_leaf(u->of) || u->negative || u->absolute || t->in[1-at].negative || t->in[1-at].absolute) return NULL;
    for (unsigned l = 2; l < t->width; ++l) if (t->in[l].of == u->of && t->in[l].lane[0] == u->lane[0]) return NULL;
    for (unsigned k = 0; k < 2; ++k) {
        const Use *a = x->in+k, *b = x->in+1-k;
        if (a->of != u->of || a->negative || a->absolute || b->absolute || !term_is_leaf(b->of) || (at && b->negative)) continue;
        if (a->lane[0] == u->lane[0]) {
            if (!at ? u->of->width > 1 && u->lane[0] : x->kind == TERM_MUL && (u->of->width == 1 || !u->lane[0])) continue;
        } else if (u->lane[0] != at || a->lane[0] != 1-at) continue;
        Term *y = NEW(s->cg,Term);
        *y = *x;
        y->width = 2;
        y->live = 3;
        y->secondary = y->kept = 1;
        y->in[0] = *b;
        y->in[1] = *a;
        y->in[0].lane[1-at] = b->lane[0];
        y->in[0].lane[at] = x->kind == TERM_MUL ? LANE_1 : LANE_0;
        y->in[1].lane[1-at] = a->lane[0];
        y->in[1].lane[at] = u->lane[0];
        return y;
    }
    return NULL;
}
/* A variable that both operations read comes first, a scalar before others. */
static void order_pair(const Term *t) {
    Term *x[2] = {t->in[0].of,t->in[1].of};
    int best = -1, best_at = -1;
    if (x[0]->kind != x[1]->kind || (x[0]->kind != TERM_MUL && x[0]->kind != TERM_ADD)) return;
    for (int i = 0; i < 2; ++i) for (int k = 0; k < 2; ++k) {
        const Use *a = x[0]->in+i, *b = x[1]->in+k;
        if (!term_is_leaf(a->of) || a->of != b->of || a->negative || b->negative) continue;
        if (best < 0 || (a->lane[0] == b->lane[0] && x[0]->in[best].lane[0] != x[1]->in[best_at].lane[0])) { best = i; best_at = k; }
    }
    if (best < 0) return;
    for (int h = 0; h < 2; ++h) {
        if (h ? best_at : best) { Use u = x[h]->in[0]; x[h]->in[0] = x[h]->in[1]; x[h]->in[1] = u; }
        x[h]->kept = 1;
    }
}
/* The secondary program puts the first two lanes of a color together when it computes one of them and others follow. */
static void gather_first(Select *s, Term *t) {
    unsigned computed = 0;
    if (!s->p->cg->fragment || t->kind != TERM_JOIN || t->width < 3 || t->base != BASE_FLOAT || t->gathered || t->sides || t->users.count != 1) return;
    const Term *reader = t->users.items[0];
    if (t->width == 3 && reader->kind != TERM_ONE) return;
    if (t->width == 4 && reader->kind != TERM_COPY) return;
    if (!reader->color && !(t->width == 3 && reader->users.count == 1 && reader->users.items[0]->color)) return;
    for (unsigned l = 0; l < 2; ++l) {
        const Use *u = t->in+l;
        if (!only_uniforms(u->of) || u->of->kind == TERM_LITERAL || (!term_is_leaf(u->of) && u->of->width > 1)) return;
        computed += !term_is_leaf(u->of) || u->negative || u->absolute;
    }
    if (!computed || t->in[0].of == t->in[1].of || (only_uniforms(t->in[2].of) && (t->width < 4 || t->in[3].of->kind != TERM_INPUT)) || t->in[2].of->base != BASE_FLOAT || (t->width > 3 && t->in[3].of->base != BASE_FLOAT)) return;
    if (t->width > 3 && term_is_leaf(t->in[2].of) && !only_uniforms(t->in[2].of) && term_is_leaf(t->in[3].of) && t->in[2].of != t->in[3].of && !only_uniforms(t->in[3].of)) return;
    for (unsigned at = 0; at < 2; ++at) {
        Term *y = merge_pair(s,t,at);
        if (!y) continue;
        for (unsigned l = 0; l < 2; ++l) { t->in[l] = plain_use(y); memset(t->in[l].lane,(int)l,4); }
        join_pair(s,t,t->in);
        return;
    }
    if (!t->in[0].negative && !t->in[1].negative) order_pair(t);
    for (unsigned l = 0; l < 2; ++l) if (t->in[l].negative || t->in[l].absolute) {
        Term *y = copy_of(s,t->in+l,1);
        y->secondary = 1;
        t->in[l] = plain_use(y);
    }
    join_pair(s,t,t->in);
}
/* One or two lanes as a product with one: lanes of a value and constants of the hardware. */
static Term *times_one(Select *s, const Use *a, const Use *b, unsigned turn) {
    const Use *in[2] = {a,b};
    Use u = {0};
    unsigned width = b ? 2 : 1;
    for (unsigned l = 0; l < 4; ++l) u.lane[l] = LANE_NONE;
    for (unsigned l = 0; l < width; ++l) {
        int literal = in[l]->of->kind == TERM_LITERAL;
        if (!u.of || u.of->kind == TERM_LITERAL) u.of = in[l]->of;
        u.lane[l] = literal ? (uint8_t)cg_constant_lane(literal_lane(in[l])) : in[l]->lane[0];
    }
    Term *y = copy_of(s,&u,width);
    y->kind = TERM_ONE;
    y->in[0].unified = 0;
    y->live = (uint8_t)(b ? 3 : 1);
    y->secondary = 1;
    y->sides = 4;
    y->turn = (uint8_t)turn;
    return y;
}
static int in_order_of(const Term *join, unsigned width) {
    for (unsigned l = 0; l < width; ++l) if (join->in[l].lane[0] != l) return 0;
    return 1;
}
/* The operation t with one or zero in place of the operand that is not v, for other lanes of v. */
static Term *with_neutral(Select *s, const Term *t, const Use *v, unsigned width) {
    uint32_t one = t->kind == TERM_MUL ? 0x3f800000u : 0;
    Term *y = NEW(s->cg,Term);
    *y = *t;
    y->width = (uint8_t)width;
    y->live = (uint8_t)((1u<<width)-1);
    y->secondary = y->kept = 1;
    y->aligned = 0;
    y->in[0] = plain_use(term_constants(s->p,BASE_FLOAT,&one,1));
    memset(y->in[0].lane,LANE_X,4);
    y->in[1] = *v;
    return y;
}
/* A product or sum with two lanes of a uniform beside its third lane, or with that beside the first two lanes, is an
 * operation of three lanes. */
static void complete_row_of(Select *s, Term *t) {
    Term *x = t->in[0].of, *z = t->in[2].of;
    int natural = x == t->in[1].of && t->in[0].lane[0] == 0 && t->in[1].lane[0] == 1;
    if (!natural) return;
    if (z->kind == TERM_UNIFORM && t->in[2].lane[0] == LANE_Z && (x->kind == TERM_MUL || x->kind == TERM_ADD) && x->width == 2) {
        for (unsigned k = 0; k < 2; ++k) {
            const Use *v = x->in+k, *o = x->in+1-k;
            if (v->of != z || v->lane[0] != LANE_X || v->lane[1] != LANE_Y || v->negative || v->absolute || o->negative || o->absolute || !term_is_leaf(o->of)) continue;
            t->in[2] = plain_use(with_neutral(s,x,t->in+2,1));
            if (!k) { Use u = x->in[0]; x->in[0] = x->in[1]; x->in[1] = u; }
            x->kept = x->turn = 1;
            t->in[2].of->turn = 2;
            return;
        }
    } else if (x->kind == TERM_UNIFORM && (z->kind == TERM_MUL || z->kind == TERM_ADD) && z->width == 1) {
        for (unsigned k = 0; k < 2; ++k) {
            const Use *v = z->in+k, *o = z->in+1-k;
            if (v->of != x || v->lane[0] != LANE_Z || v->negative || v->absolute || o->negative || o->absolute || !term_is_leaf(o->of)) continue;
            Use u = *t->in;
            u.lane[1] = LANE_Y;
            Term *y = with_neutral(s,z,&u,2);
            y->turn = 1;
            for (unsigned l = 0; l < 2; ++l) { t->in[l] = plain_use(y); memset(t->in[l].lane,(int)l,4); }
            if (!k) { u = z->in[0]; z->in[0] = z->in[1]; z->in[1] = u; }
            z->kept = 1;
            z->turn = 2;
            return;
        }
    }
}
/* Whether a lane of a uniform lies in the second register of a pair. */
static int lies_odd(const Select *s, const Use *u) { return u->of->kind == TERM_UNIFORM && s->p->uniform_register && (s->p->uniform_register[u->of->leaf]+u->lane[0]) & 1; }
/* Three lanes that uniforms and constants give a color in front of a varying are a pair and a single lane of the secondary
 * program. A constant behind a value is put there by a product with one. */
static int gather_three(Select *s, Term *t) {
    unsigned numbers = 0, hard = 0, signs = 0;
    if (!s->p->cg->fragment || t->kind != TERM_JOIN || t->width != 4 || t->base != BASE_FLOAT || t->gathered || t->sides || t->users.count != 1 || !t->users.items[0]->color || t->users.items[0]->kind != TERM_COPY) return 0;
    if (t->in[3].of->kind != TERM_INPUT || t->in[3].of->base != BASE_FLOAT || t->in[3].negative || t->in[3].absolute) return 0;
    for (unsigned l = 0; l < 3; ++l) {
        const Use *u = t->in+l;
        if (!only_uniforms(u->of) || u->of->base != BASE_FLOAT) return 0;
        if (u->negative || u->absolute) signs |= 1u<<l;
        if (u->of->kind == TERM_LITERAL) { numbers |= 1u<<l; if (cg_constant_lane(literal_lane(u)) >= 0) hard |= 1u<<l; }
    }
    if (numbers == 7) { /* constants lie in the pool in the order of the lanes */
        uint32_t bits[3];
        unsigned place[3], found = 0;
        if (hard == 7) return 0;
        for (unsigned l = 0; l < 3; ++l) {
            for (place[l] = 0; place[l] < found && bits[place[l]] != literal_lane(t->in+l);) ++place[l];
            if (place[l] == found) bits[found++] = literal_lane(t->in+l);
        }
        Term *row = term_constants(s->p,BASE_FLOAT,bits,found);
        for (unsigned l = 0; l < 3; ++l) { t->in[l] = plain_use(row); memset(t->in[l].lane,(int)place[l],4); }
        t->pooled = row->pooled = 1;
        if (place[1] != 1) join_pair(s,t,t->in)->turn = 1;
        if (place[2] == place[0]) t->in[2] = t->in[0];
        else if (place[2] & 1) (t->in[2] = lane_aside(s,t->in+2,0)).of->turn = 2;
        return 1;
    }
    Term *x = t->in[0].of;
    if (signs == 4) {
        Term *y = copy_of(s,t->in+2,1);
        y->secondary = 1;
        y->aligned = 2;
        t->in[2] = plain_use(y);
    } else if (signs) { /* so are the lanes of a vector with a sign */
        if (signs != 7 || same_source(t,0) != 7 || !in_order_of(t,3) || !term_is_leaf(x)) return 0;
        Use u = t->in[0];
        for (unsigned l = 0; l < 4; ++l) u.lane[l] = l < 3 ? (uint8_t)l : LANE_NONE;
        Term *y = copy_of(s,&u,3);
        y->secondary = 1;
        y->aligned = 2;
        for (unsigned l = 0; l < 3; ++l) { t->in[l] = plain_use(y); memset(t->in[l].lane,(int)l,4); }
        return 1;
    }
    if (same_source(t,0) == 7 && x->width == 1 && !term_is_leaf(x)) { /* one value for all of them is computed as a vector */
        Term *y = NEW(s->cg,Term);
        *y = *x;
        y->width = 3;
        y->live = 7;
        y->secondary = 1;
        y->aligned = 3;
        for (unsigned k = 0; k < y->count; ++k) if (y->kind != TERM_DOT) memset(y->in[k].lane,x->in[k].lane[0],4);
        for (unsigned l = 0; l < 3; ++l) { t->in[l] = plain_use(y); memset(t->in[l].lane,(int)l,4); }
        return 1;
    }
    if (numbers != hard) { /* the pool has the constants beside other uniforms */
        uint32_t bits[3];
        unsigned found = 0;
        for (unsigned l = 0; l < 3; ++l) if (!term_is_leaf(t->in[l].of)) return 0;
        for (unsigned l = 0; l < 3; ++l) if (numbers>>l & 1) {
            unsigned k = 0;
            while (k < found && bits[k] != literal_lane(t->in+l)) ++k;
            if (k == found) bits[found++] = literal_lane(t->in+l);
        }
        Term *row = term_constants(s->p,BASE_FLOAT,bits,found);
        row->pooled = t->pooled = 1;
        for (unsigned l = 0; l < 3; ++l) if (numbers>>l & 1) {
            unsigned k = 0;
            while (bits[k] != literal_lane(t->in+l)) ++k;
            t->in[l] = plain_use(row);
            memset(t->in[l].lane,(int)k,4);
        }
        numbers = hard = 0;
        x = t->in[0].of;
    }
    Term *y;
    Use *last = t->in+2;
    int again = last->of == t->in->of && last->lane[0] == t->in->lane[0];
    if (numbers == 3 && literal_lane(t->in) != literal_lane(t->in+1)) return 0;
    if (numbers & 1 && (numbers == 3 || !again)) {
        if (numbers == 3) { y = join_pair(s,t,t->in); y->sides = 4; }
        else {
            int follows = last->of == t->in[1].of && last->lane[0] == t->in[1].lane[0]+1;
            y = times_one(s,t->in,t->in+1,1);
            for (unsigned l = 0; l < 2; ++l) { t->in[l] = plain_use(y); memset(t->in[l].lane,(int)l,4); }
            if (numbers == 1 && follows) *last = plain_use(times_one(s,last,NULL,2));
        }
    } else if (numbers == 5 && again) {
        join_pair(s,t,t->in);
        *last = t->in[0];
        return 1;
    } else if (numbers & 2) {
        y = times_one(s,t->in,t->in+1,1);
        for (unsigned l = 0; l < 2; ++l) { t->in[l] = plain_use(y); memset(t->in[l].lane,(int)l,4); }
    } else if (numbers & 4) {
        if (x != t->in[1].of) join_pair(s,t,t->in);
        y = times_one(s,t->in,t->in+1,1);
        for (unsigned l = 0; l < 2; ++l) { t->in[l] = plain_use(y); memset(t->in[l].lane,(int)l,4); }
    } else {
        int leaves = term_is_leaf(x) && term_is_leaf(t->in[1].of), natural = leaves && x == t->in[1].of && !(t->in->lane[0] & 1) && t->in[1].lane[0] == t->in->lane[0]+1;
        again = last->of == t->in->of && last->lane[0] == t->in->lane[0];
        if (leaves && natural && t->in->lane[0]) t->sides = 1; /* both pairs of the color are read where they lie */
        if (leaves && !natural) {
            int behind = last->of == x && x != t->in[1].of && !t->in->lane[0] && last->lane[0] == 1; /* the pair replaces the last lane */
            join_pair(s,t,t->in)->turn = behind ? 3 : 1;
            if (again) *last = t->in[0];
        }
        else if (!leaves) gather_first(s,t);
        complete_row_of(s,t);
        if (!term_is_leaf(t->in[0].of) && t->in[0].of == t->in[1].of) t->in[0].of->turn = 1;
    }
    if (t->in[0].of->kind == TERM_ONE && (numbers == 6 || numbers == 1)) { /* the pair is a part of the row */
        t->in[0].of->aligned = 4;
        t->in[0].of->beyond[0][0] = last->of->kind == TERM_LITERAL ? (uint8_t)cg_constant_lane(literal_lane(last)) : LANE_Z;
        t->in[0].of->beyond[0][1] = numbers == 6 ? LANE_W : LANE_0;
    }
    if (last->of->kind == TERM_LITERAL && !last->of->pooled) {
        const Use *u = t->in[0].of->in;
        int even = u->lane[0] == u->lane[1];
        *last = plain_use(times_one(s,last,NULL,2));
        last->of->aligned = 4;
        last->of->beyond[0][0] = even ? LANE_X : LANE_W;
        last->of->beyond[0][1] = LANE_X;
    } else if (last->of->kind == TERM_ONE && last->of->in[0].of->kind == TERM_UNIFORM) {
        last->of->aligned = 4;
        memset(last->of->beyond[0],LANE_0,2);
    } else if (term_is_pair(last->of) && last->of->width == 1 && !term_is_leaf(last->of)) {
        const Use *u = last->of->in;
        last->of->aligned = 4;
        last->of->beyond[0][0] = u->lane[0] ? LANE_0 : LANE_W;
        last->of->beyond[0][1] = u->lane[0] ? LANE_0 : LANE_X;
    }
    if (lies_odd(s,last) || (last->of->kind == TERM_LITERAL && last->lane[0] & 1)) (*last = lane_aside(s,last,0)).of->turn = 2;
    return 1;
}
/* The second one of two uniforms in neighbouring lanes, when it lies in the second register of a pair, is copied to the first free
 * place of that kind, or to a first register when the other one lies like it. */
static void move_odd(Select *s, Use *pair) {
    const Use *a = pair, *b = a+1;
    unsigned x = a->lane[0], y = b->lane[0];
    if (!lies_odd(s,b)) return;
    unsigned at = y == 0 || (y == 1 && x == 1) || (y == 3 && x == 3) ? 0 : 1, there = s->p->uniform_register[b->of->leaf]+y;
    int first = at == 1;
    for (unsigned r = 1; r < there && first; r += 2) first = a->of->kind == TERM_UNIFORM && s->p->uniform_register[a->of->leaf]+x == r;
    if (first) return;
    pair[1] = lane_aside(s,b,at);
    pair[1].of->taken = 1;
}
/* Two uniforms that a pack gives neighbouring lanes of a color. The first one is read from the second source when it lies in
 * the upper half of its register pair or the other one does not. One in the second register of a pair is copied to the first
 * free place of that kind. Those that no pack reads that way are put together. */
static void arrange_uniforms(Select *s, Term *t) {
    Use *a = t->in, *b = a+1;
    if (!s->p->cg->fragment || !t->color || t->kind != TERM_COPY || t->count != 2 || t->width != 2 || t->base == BASE_HALF) return;
    if (!term_is_leaf(a->of) || !term_is_leaf(b->of) || !only_uniforms(a->of) || !only_uniforms(b->of)) return;
    unsigned x = a->lane[0], y = b->lane[0];
    if ((!x && y < 2) || (x == 2 && y == 3)) {
        join_pair(s,t,t->in)->apart = 1;
        t->count = 1;
        t->in[0].lane[1] = 1;
        return;
    }
    t->exchanged = x > 1 || (x == 1 && y < 2);
    move_odd(s,a);
}
/* The last two lanes of a color from two uniforms or constants, behind lanes of a varying or of one operation. They are moved
 * like the neighbouring lanes above, or first put together like those. */
static int arrange_behind(Select *s, Term *t) {
    Use *a = t->in+2, *b = a+1;
    const Term *front = t->in[0].of;
    if (!s->p->cg->fragment || t->kind != TERM_JOIN || t->width != 4 || t->base != BASE_FLOAT || t->gathered || t->sides || t->users.count != 1 || !t->users.items[0]->color || t->users.items[0]->kind != TERM_COPY) return 0;
    if (front != t->in[1].of || t->in[0].lane[0] || t->in[1].lane[0] != LANE_Y || t->in[0].negative || t->in[0].absolute || t->in[1].negative || t->in[1].absolute || front->base != BASE_FLOAT) return 0;
    if (front->kind != TERM_INPUT && (term_is_leaf(front) || only_uniforms(front) || front->width != 2 || front->kind == TERM_JOIN)) return 0;
    for (unsigned k = 0; k < 2; ++k) if (!only_uniforms(a[k].of) || a[k].of->base != BASE_FLOAT) return 0;
    for (unsigned k = 0; k < 2; ++k) if (a[k].negative || a[k].absolute) {
        if (term_is_leaf(a[k].of) && a[k].of->kind == TERM_LITERAL) return 0;
        a[k] = signed_copy(s,a+k);
    }
    if (!term_is_leaf(a->of) && !term_is_leaf(b->of)) { /* two values */
        Term *y = a->of;
        if (y->width != 1 || b->of->width != 1) return 0;
        if (y != b->of) { /* the first one is copied in front of the second one */
            y = copy_of(s,a,1);
            y->secondary = 1;
            y->moves = 2;
            y->after = b->of;
            b->of->after = a->of;
            *a = plain_use(y);
            join_pair(s,t,a);
            return 1;
        }
        if (!term_is_pair(y) || y->users.count != 1) return 0;
        y->width = 2; /* one for both lanes */
        y->live = 3;
        for (unsigned k = 0; k < y->count; ++k) memset(y->in[k].lane,y->in[k].lane[0],4);
        b->lane[0] = LANE_Y;
        return 1;
    }
    if (!term_is_leaf(a->of) || !term_is_leaf(b->of)) return 0;
    int number[2] = {a->of->kind == TERM_LITERAL,b->of->kind == TERM_LITERAL}, hard = 0;
    for (unsigned k = 0; k < 2; ++k) hard += number[k] && cg_constant_lane(literal_lane(a+k)) >= 0;
    if (number[0] && number[1]) {
        uint32_t bits[2] = {literal_lane(a),literal_lane(b)};
        if (hard == 2 || bits[0] == bits[1]) return 0;
        Term *row = term_constants(s->p,BASE_FLOAT,bits,2);
        for (unsigned l = 0; l < 2; ++l) { a[l] = plain_use(row); memset(a[l].lane,(int)l,4); }
        return 1;
    }
    if (hard || a->of == b->of) return 0;
    for (unsigned k = 0; k < 2; ++k) if (number[k] && a[k].of->width > 1) {
        uint32_t bits = literal_lane(a+k);
        a[k] = plain_use(term_constants(s->p,BASE_FLOAT,&bits,1));
        memset(a[k].lane,LANE_X,4);
    }
    unsigned x = a->lane[0], y = b->lane[0];
    const uint16_t *at = s->p->uniform_register;
    if (!number[0] && !number[1] && !x && !y && !(at[a->of->leaf] & 1) && at[b->of->leaf] == at[a->of->leaf]+1) return 0; /* they are a pair */
    if (x == 2 && front->kind == TERM_MUL) { t->behind = 3; return 1; }
    if ((!x && y < 2) || (x == 2 && y == 3)) { join_pair(s,t,a); return 1; }
    t->behind = x > 1 || (x == 1 && y < 2) ? 2 : 1;
    move_odd(s,a);
    return 1;
}
/* A vector of a fragment program that is put together from uniforms takes the registers of the one that has most of its lanes. */
static void gather_row(Select *s, Term *t) {
    unsigned best = 0, computed = 0, numbers = 0;
    int color = 0;
    if (t->kind == TERM_JOIN && t->gathered >= GATHER_TEXELS && t->base == BASE_FLOAT) return;
    if (t->kind == TERM_JOIN && t->gathered >= GATHER_TEXELS) t->half = t->formed = 1;
    if (t->kind != TERM_JOIN || (t->base != BASE_FLOAT && !t->gathered) || t->secondary) return;
    if (gather_sides(s,t)) return;
    if (gather_three(s,t)) return;
    if (arrange_behind(s,t)) return;
    gather_first(s,t);
    gather_uniforms(s,t);
    for (unsigned l = 0; l < t->width && t->width == 3; ++l) if (t->in[l].of->kind != TERM_UNIFORM) return;
    for (unsigned l = 0; l < t->width; ++l) {
        const Use *u = t->in+l;
        if ((u->of->kind == TERM_LITERAL && t->width > 2) || !only_uniforms(u->of) || u->negative || u->absolute) return;
        numbers += u->of->kind == TERM_LITERAL;
        computed += !term_is_leaf(u->of);
    }
    for (uint32_t i = 0; i < t->users.count; ++i) color = color || t->users.items[i]->color;
    if (t->width == 2) {
        t->secondary = numbers < 2 || t->gathered;
        if (t->base == BASE_HALF) t->half = t->formed = 1;
        return;
    }
    int copied = !t->users.count;
    for (uint32_t i = 0; i < t->users.count; ++i) copied = copied || t->users.items[i]->kind == TERM_COPY || t->users.items[i]->kind == TERM_PACK;
    int loaded = copied; /* by the main program */
    for (uint32_t i = 0; i < t->users.count; ++i) loaded = loaded || !only_uniforms(t->users.items[i]);
    if (loaded && change_uniform(s,t)) return;
    if (t->width == 3) {
        t->secondary = (uint8_t)loaded;
        return;
    }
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
    if (base && (loaded ? !computed || lane_total(best) < 2 : lane_total(best) < 2 && computed > 1)) base = NULL;
    for (uint32_t i = 0; base && i < base->users.count; ++i) if (!reaches(t,base->users.items[i])) {
        if (!loaded || computed) return;
        base = NULL; /* it is put together elsewhere */
    }
    t->secondary = 1;
    for (unsigned l = 0; l < 4; ++l) if (t->in[l].of->width == 1 && term_is_pair(t->in[l].of)) t->in[l].of->placed = 1;
    if (!base) return;
    t->web = new_web(s,BANK_SA,4,t);
    t->web->over = leaf_web(s,base);
    t->web->covered = (uint8_t)best;
}

/* Whether the operations on halves below t, or t itself, are all that read the texel x beside the vector. */
static int is_read_before(const Term *join, const Term *part, const Term *x) {
    for (uint32_t i = 0; i < x->users.count; ++i) if (x->users.items[i] != join && !reaches(part,x->users.items[i])) return 0;
    return 1;
}
/* A vector of halves that has lanes of a texel in their places stays in its register, where the other lanes are written:
 * by the operation that computes them, or by a copy of those of another texel. The textures are numbered between both. */
static void change_texel(Select *s, Term *t, int computed) {
    if (t->kind != TERM_JOIN || t->width != 4 || t->base != BASE_HALF || t->gathered || t->secondary || t->users.count != 1) return;
    const Term *y = t->users.items[0];
    if (!(y->color ? is_half(y) : y->base == BASE_HALF) || (!term_is_pair(y) && !(y->color && y->kind == TERM_MAD))) return;
    Term *of[2] = {NULL,NULL};
    unsigned mask[2] = {0,0}, there[2] = {1,1}, absolute[2] = {0,0};
    for (unsigned l = 0; l < 4; ++l) {
        const Use *u = t->in+l;
        unsigned k = !of[0] || (of[0] == u->of && absolute[0] == u->absolute) ? 0 : 1;
        if (u->negative || u->lane[0] > LANE_W || (of[k] && (of[k] != u->of || absolute[k] != u->absolute)) || u->of->base != BASE_HALF || u->of->secondary) return;
        of[k] = u->of;
        absolute[k] = u->absolute;
        mask[k] |= 1u<<l;
        there[k] = there[k] && u->lane[0] == l && u->of->kind == TERM_QUERY && !u->of->tested && !u->absolute;
    }
    unsigned base = !there[0];
    if (!of[1] || !there[base]) return;
    Term *x = of[base], *z = of[!base];
    unsigned lanes = mask[!base], first = lanes & 1 ? 0 : lanes & 2 ? 1 : lanes & 4 ? 2 : 3;
    if (lanes == 2 || lanes == 4 || lanes == 6) return; /* the vector is put together elsewhere */
    if (computed != (z->kind == TERM_QUERY ? absolute[!base] != 0 : z->kind != TERM_MAD)) return;
    if (!is_read_before(t,z->kind == TERM_QUERY ? t : z,x)) return;
    Term old = *t;
    if (z->kind == TERM_QUERY) {
        if (z->tested) return;
        Use u = {0};
        u.of = z;
        unsigned words = 0;
        for (unsigned l = 0; l < 4; ++l) {
            u.lane[l] = old.in[lanes>>l & 1 ? l : first].lane[0];
            if (lanes>>l & 1) words |= 1u<<(u.lane[l]>>1);
        }
        u.absolute = (uint8_t)absolute[!base];
        int word = !u.absolute && (lanes == 3 || lanes == 12) && words != 3 && !(u.lane[first] & 1) && u.lane[first+1] == u.lane[first]+1u;
        *t = *copy_of(s,&u,4);
        t->moves = word ? 2 : 0;
        t->in[0].unified = 1;
        t->direct = 1;
    } else if (z->kind == TERM_MAD) { /* it writes all lanes, so a product puts both together */
        if (z->users.count != 1 || (lanes != 7 && lanes != 8)) return;
        for (unsigned l = 0; l < 4; ++l) if (lanes>>l & 1 && old.in[l].lane[0] != (lanes == 7 ? l : 0)) return;
        if (lanes == 8) {
            Use u = {x,{LANE_X,LANE_Y,LANE_Z,LANE_1},0,0,1,0,0,0,NULL,0,0};
            close_mad(s,t,z,&u);
            t->half = t->formed = z->half = z->formed = 1;
            return;
        }
        t->kind = TERM_MUL;
        t->count = 2;
        t->live = 15;
        t->in[0] = (Use){x,{LANE_1,LANE_1,LANE_1,LANE_W},0,0,1,0,0,0,NULL,0,0};
        t->in[1] = (Use){z,{LANE_X,LANE_Y,LANE_Z,LANE_1},0,0,1,0,0,0,NULL,0,0};
        t->extended = 1;
        t->half = t->formed = z->half = z->formed = 1;
        return;
    } else {
        if (z->users.count != 1 || (!term_is_pair(z) && z->kind != TERM_DOT)) return;
        *t = *z;
        for (unsigned k = 0; k < t->count && t->kind != TERM_DOT; ++k) for (unsigned l = 0; l < 4; ++l)
            t->in[k].lane[l] = lanes>>l & 1 ? z->in[k].lane[old.in[l].lane[0]] : LANE_NONE;
    }
    t->width = 4;
    t->live = (uint8_t)lanes;
    t->sparse = 2;
    t->half = t->formed = t->whole = t->split = 1;
    t->web = leaf_web(s,x);
    t->place = old.place;
    t->users = old.users;
}

/* The lanes of a vector of halves that come from one variable. */
typedef struct {
    Term *of;
    unsigned mask;
    uint8_t lane[4];
    uint8_t there;      /* all of them in their places */
} Group;
/* A copy that writes the lanes of g into the register of a vector. */
static Term *copy_group(Select *s, Term *t, const Group *g, unsigned mask, Web *to, Term *under) {
    unsigned first = 0;
    while (!(g->mask>>first & 1)) ++first;
    Use u = {0};
    u.of = g->of;
    for (unsigned l = 0; l < 4; ++l) u.lane[l] = g->mask>>l & 1 ? g->lane[l] : g->there ? (uint8_t)l : g->lane[first];
    if (g->of->kind == TERM_UNIFORM) {
        unsigned n = 0;
        while (first+n < 4 && mask>>(first+n) & 1) ++n;
        for (unsigned l = 0; l < n; ++l) u.lane[l] = g->lane[g->mask>>(first+l) & 1 ? first+l : first];
        u = packed_uniform(s,&u,first,n);
        for (unsigned l = 4; l-- > 0;) u.lane[l] = u.lane[l < first || l >= first+n ? 0 : l-first];
    }
    Term *y = copy_of(s,&u,4);
    y->base = BASE_HALF;
    y->live = (uint8_t)mask;
    y->sparse = mask == 15 ? 0 : 2;
    y->half = y->formed = y->whole = y->split = y->direct = 1;
    y->in[0].unified = 1;
    y->place = t->place;
    y->web = to;
    y->under = under;
    return y;
}
/* A vector of halves from several variables takes the register of the texel that has lanes in their places when nothing reads
 * it later. Otherwise its first lanes are copied. The other lanes are written into that register one variable after the other. */
static void change_row(Select *s, Term *t) {
    if (t->kind != TERM_JOIN || t->width != 4 || t->gathered || t->secondary || t->users.count != 1) return;
    Term *y = t->users.items[0], *last = NULL, *beside = NULL;
    if (!(y->color && t->base == BASE_HALF ? is_half(y) : y->base == BASE_HALF) || !term_is_pair(y)) return;
    Group g[4];
    unsigned n = 0, at;
    for (unsigned l = 0; l < 4; ++l) {
        const Use *u = t->in+l;
        Term *of = u->of;
        unsigned lane = u->lane[0], k = 0;
        if (u->negative || u->absolute || lane > LANE_W) return;
        if (of->kind == TERM_COPY && of->base == BASE_HALF && only_uniforms(of) && of->in[0].of->kind == TERM_UNIFORM && of->in[0].of->base != BASE_HALF && !of->in[0].negative && !of->in[0].absolute) {
            lane = of->in[0].lane[of->width > 1 ? lane : 0];
            of = of->in[0].of;
            if (lane > LANE_W) return;
        }
        if (of->kind == TERM_LITERAL) {
            if (cg_constant_lane(of->bits[lane]) >= 0) return;
            of = term_literal(s->p,BASE_HALF,of->bits[lane]).of;
            lane = 0;
        } else if (is_leaf(s,of)) {
            if (of->kind == TERM_QUERY ? of->base != BASE_HALF || of->tested : (of->kind != TERM_UNIFORM && of->kind != TERM_INPUT) || of->base == BASE_HALF) return;
        } else if ((y->base != BASE_HALF && (t->in[3].of->kind == TERM_INPUT || (only_uniforms(t->in[3].of) && !s->cg->hints.single))) || n > 1 || (n == 1 && g->of != of) || l > 2 || lane != l || of->base != BASE_HALF || of->secondary || of->users.count != 1 || (!term_is_pair(of) && of->kind != TERM_DOT)) return;
        while (k < n && g[k].of != of) ++k;
        if (k == n) { memset(g+n,0,sizeof *g); g[n].of = of; g[n++].there = of->kind == TERM_QUERY; }
        g[k].mask |= 1u<<l;
        g[k].lane[l] = (uint8_t)lane;
        g[k].there = g[k].there && lane == l;
    }
    if (n < 2) return;
    for (unsigned k = 0; k < n; ++k) if (k && (g[k].mask == 2 || g[k].mask == 4 || g[k].mask == 6)) return; /* the vector is put together elsewhere */
    if (y->count == 2 && y->in[0].of != t && y->in[1].of == t && !is_leaf(s,y->in[0].of)) beside = y->in[0].of;
    for (at = 0; at < n; ++at) {
        const Term *x = g[at].of;
        int good = g[at].there;
        for (uint32_t i = 0; i < x->users.count && good; ++i) good = x->users.items[i] == t || (beside && reaches(beside,x->users.items[i]));
        for (unsigned k = 0; k < n && good; ++k) good = k == at || g[k].mask != 1 || g[k].of->kind == TERM_QUERY; /* a single lane is copied with the one behind it */
        if (good) break;
    }
    Web *web;
    if (at < n) web = leaf_web(s,g[at].of);
    else if (!is_leaf(s,g->of)) {
        last = g->of;
        web = last->web = new_web(s,BANK_NONE,2,last);
        web->half = 1;
        last->half = last->formed = last->whole = last->split = 1;
        at = 0;
        beside = NULL;
    } else {
        web = new_web(s,BANK_NONE,2,t);
        web->half = 1;
        int word = g->mask == 1 && g->of->kind != TERM_QUERY; /* one lane is copied as an integer */
        last = copy_group(s,t,g,word ? 1 : 15,web,NULL);
        if (word && g->of->kind != TERM_INPUT) last->moves = 2;
        at = 0;
        beside = NULL;
    }
    for (unsigned k = 0; k < n; ++k) if (k != at) last = copy_group(s,t,g+k,g[k].mask,web,last);
    TermList users;
    memcpy(&users,&t->users,sizeof users);
    *t = *last;
    memcpy(&t->users,&users,sizeof users);
    t->after = beside;
}
/* A row of uniforms and a constant that the hardware lacks is put together in the secondary program. */
static void change_constant_row(Select *s, Term *t) {
    if (t->kind != TERM_JOIN || t->width != 4 || t->gathered || t->secondary || t->base != BASE_HALF) return;
    Group g[2];
    unsigned n = 0;
    for (unsigned l = 0; l < 4; ++l) {
        const Use *u = t->in+l;
        Term *of = u->of;
        unsigned lane = u->lane[0], k = 0;
        if (u->negative || u->absolute || lane > LANE_W) return;
        if (of->kind == TERM_LITERAL) {
            if (cg_constant_lane(of->bits[lane]) >= 0) return;
            of = term_literal(s->p,BASE_HALF,of->bits[lane]).of;
            lane = 0;
        } else {
            if (of->kind != TERM_COPY || of->base != BASE_HALF || of->in[0].of->kind != TERM_UNIFORM || of->in[0].of->base == BASE_HALF || of->in[0].negative || of->in[0].absolute) return;
            lane = of->in[0].lane[of->width > 1 ? lane : 0];
            of = of->in[0].of;
            if (lane > LANE_W) return;
        }
        while (k < n && g[k].of != of) ++k;
        if (k == 2) return;
        if (k == n) { memset(g+n,0,sizeof *g); g[n++].of = of; }
        g[k].mask |= 1u<<l;
        g[k].lane[l] = (uint8_t)lane;
    }
    if (n != 2 || g[0].mask != 7 || (g[0].of->kind == TERM_LITERAL) == (g[1].of->kind == TERM_LITERAL)) return;
    Web *web = new_web(s,BANK_NONE,2,t);
    Term *first, *last;
    web->half = 1;
    if (g[0].of->kind == TERM_LITERAL) first = copy_group(s,t,g,15,web,NULL);
    else {
        Use u = {0};
        u.of = g[0].of;
        memcpy(u.lane,g[0].lane,3);
        first = packed_uniform(s,&u,0,3).of;
        first->web = web;
    }
    if (g[1].of->kind == TERM_LITERAL) last = copy_group(s,t,g+1,8,web,first);
    else {
        Use u = {0};
        u.of = g[1].of;
        memset(u.lane,g[1].lane[3],4);
        last = copy_of(s,&u,4);
        last->base = BASE_HALF;
        last->live = 8;
        last->sparse = 2;
        last->half = last->formed = last->whole = last->split = last->direct = 1;
        last->web = web;
        last->under = first;
    }
    first->secondary = last->secondary = 1;
    last->place = t->place;
    TermList users;
    memcpy(&users,&t->users,sizeof users);
    *t = *last;
    memcpy(&t->users,&users,sizeof users);
}
/* An operand with constants that a multiply-add of halves cannot name is a product with one in the secondary program. */
static void copy_constants(Select *s, Term *t) {
    if (t->base != BASE_HALF || t->width != 4 || (t->kind != TERM_MAD && t->kind != TERM_ADD)) return;
    Term *made[3];
    unsigned n = 0;
    if (t->secondary && !s->early) return;
    for (unsigned k = 0; k < t->count; ++k) {
        Use *u = t->in+k;
        Term *y = NULL;
        if (!has_constant(u,4) || !u->of->secondary || u->of->base != BASE_HALF || u->of->kind != TERM_COPY || u->absolute) continue;
        if (t->kind == TERM_ADD && (u->negative || !t->in[1-k].negative || fits(cg_second_swizzles,u,15))) continue;
        int second = fits(cg_second_swizzles,u,15);
        for (unsigned j = 0; j < n; ++j) if (made[j]->in[second].of == u->of && !memcmp(made[j]->in[second].lane,u->lane,4)) y = made[j];
        if (!y) {
            Use of = *u;
            uint32_t one = 0x3f800000u;
            of.negative = 0;
            y = copy_of(s,&of,4);
            y->kind = TERM_MUL;
            y->count = 2;
            y->in[second] = of;
            y->in[!second] = (Use){term_constants(s->p,BASE_HALF,&one,1),{0,0,0,0},0,0,0,0,0,0,NULL,0,0};
            y->base = BASE_HALF;
            y->secondary = y->kept = 1;
            y->aside = s->early ? 1 : 2;
            made[n++] = y;
        }
        u->of = y;
        for (unsigned l = 0; l < 4; ++l) u->lane[l] = (uint8_t)l;
    }
}
/* An operand of uniforms and constants beside another one with constants is copied in the secondary program. */
static void copy_beside(Select *s, Term *t) {
    if (t->taken && t->width == 4 && t->live == 9) return; /* both operands are read as they are */
    if (t->base != BASE_FLOAT || t->width < 2 || (t->width > 3 && !t->taken) || t->secondary || (t->kind != TERM_MUL && t->kind != TERM_ADD)) return;
    for (unsigned k = 0; k < 2; ++k) {
        Use *u = t->in+k;
        if (!has_constant(u,t->width) || !has_constant(t->in+1-k,t->width) || !only_uniforms(u->of) || only_uniforms(t->in[1-k].of) || u->negative || u->absolute) continue;
        unsigned at = t->users.count == 1 && t->users.items[0]->kind == TERM_JOIN && lane_in_vector(t) & 1; /* its lanes lie as in the vector */
        Use x = *u;
        for (unsigned l = 0; l < 4; ++l) x.lane[l] = (uint8_t)(l >= at && l < at+t->width ? u->lane[l-at] : LANE_NONE);
        Term *y = copy_of(s,&x,at ? 4 : t->width);
        y->live = (uint8_t)(((1u<<t->width)-1)<<at);
        y->secondary = y->apart = y->taken = 1;
        t->taken = t->users.count == 1 && t->users.items[0]->kind == TERM_JOIN && t->users.items[0]->in[0].of != t;
        *u = plain_use(y);
        for (unsigned l = 0; l < t->width; ++l) u->lane[l] = (uint8_t)(l+at);
        return;
    }
}
/* The negative factor of a distributed product keeps its sign. */
static void sign_factor(Select *s, Term *t) {
    (void)s;
    for (unsigned k = 0; k < t->count; ++k) {
        Use *u = t->in+k;
        if (!u->negative || u->absolute || !u->of->minus || !u->of->secondary || u->of->widened || u->of->kind != TERM_MUL || u->of->users.count != 1) continue;
        u->of->in[0].negative ^= 1;
        u->negative = 0;
    }
}
static void change_by_operation(Select *s, Term *t) { change_texel(s,t,1); }
static void change_by_copy(Select *s, Term *t) { change_texel(s,t,0); }

/* Order -------------------------------------------------------------------- */

static int is_matrix_row(const Select *s, const Term *t) {
    if (t->kind != TERM_UNIFORM) return 0;
    const Type *type = s->p->graph->uniforms.items[t->leaf].type;
    while (type->base == BASE_ARRAY) type = type->element;
    return type->rows != 0;
}

/* The value of the block that has all operations which read t. */
static const Term *find_block(const Term *t, Search q, unsigned depth) {
    const Term *found = NULL;
    Visit *v = visit_of(t);
    if (is_guarded(t) && t->target->jump && !is_ground(t)) return t;
    if (is_visited(v,q) && (v->found ? v->depth <= depth : v->depth >= depth)) return v->found;
    for (uint32_t i = 0; i < t->users.count && depth; ++i) {
        const Term *x = find_block(t->users.items[i],q,depth-1);
        if (!x || (found && x != found)) { found = NULL; break; }
        found = x;
    }
    note_visit(v,q,found,depth);
    return found;
}
static const Term *block_of(const Term *t, unsigned depth) { return find_block(t,new_search(t),depth); }
/* A computed color of which only the alpha remains as it is: the operation that gives its other lanes evaluates it. */
static int keeps_alpha(const Select *s, const Term *t) {
    if (!s->p->cg->fragment || s->early || t->users.count != 2 || t->width != 4 || t->base != BASE_FLOAT || !term_is_pair(t)) return 0;
    for (unsigned k = 0; k < 2; ++k) {
        const Term *join = t->users.items[k], *y = t->users.items[1-k];
        if (join->kind != TERM_JOIN || join->width != 4 || join->in[3].of != t || join->in[3].lane[0] != LANE_W || join->in[0].of == t || join->in[1].of == t || join->in[2].of == t) continue;
        if (y->users.count == 1 && y->users.items[0] == join) return 1;
    }
    return 0;
}
/* Whether only the other lanes of its output are copied from it. */
static int is_copied_beside(const Select *s, const Term *t) {
    int copied = 0;
    if (s->p->cg->fragment || !t->packed) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *x = t->users.items[i];
        if (x == t->pack) continue;
        if (x->kind != TERM_COPY || !x->packed || x->pack != t->pack) return 0;
        copied = 1;
    }
    return copied;
}
/* Two numbers that a vertex program clamps beside each other wait in a register pair. */
static int is_joined_operand(const Select *s, const Term *t) { return !s->p->cg->fragment && !s->early && t->kind == TERM_JOIN && t->abreast; }
/* The operation that clamps them, and the one behind it. Their place is that of the operation that reads the numbers. */
static const Term *clamped_pair(const Select *s, const Term *t) {
    while ((t->kind == TERM_MIN || t->kind == TERM_MAX) && t->width == 2 && t->paired && !s->p->cg->fragment && !s->early) {
        t = t->in[t->in[0].of->kind == TERM_LITERAL || t->in[0].of->kind == TERM_UNIFORM].of;
        if (is_joined_operand(s,t)) return t;
    }
    return NULL;
}
/* The vector without its last lane and that lane read a value together. */
static int is_torn(const Select *s, const Term *t) { return s->torn && !s->p->cg->fragment && (t == s->torn || t == s->alpha); }
static int has_one_reader(const Select *s, const Term *t) { return t->users.count == 1 || (t->users.count == 2 && t->users.items[0] != t->users.items[1] && is_torn(s,t->users.items[0]) && is_torn(s,t->users.items[1])); }
static int is_tree_root(const Select *s, const Term *t) { return !is_copied_beside(s,t) && !(s->torn && t == s->alpha && !s->p->cg->fragment) && t->torn != 5 && (is_joined_operand(s,t) || (!is_guarded(t) && t->rooted && (!t->packed || t->alone)) || (!is_register(s,t) && (!has_one_reader(s,t) || (t->doubled && !s->p->cg->fragment)) && !keeps_alpha(s,t) && !(t->paired && t->paired < 3 && t->users.count))) && !(s->jumps && block_of(t,32)); }

/* The value that has to be evaluated for an operand. */
static const Term *related(const Term *t, unsigned v);
static Term *seen(Term *t) { return t->viewed ? t->viewed : t; }
static int is_apart(const Select *s, const Term *t);
static int is_part_view(const Term *x) { return x->texel && related(x->texel,0) && x != x->texel && !(x == x->texel->view[1] || x == x->texel->view[2] || x == x->texel->view[4] || x == x->texel->view[8]); }
/* The operations that read a texel itself and not one of its lanes. */
static unsigned reads_whole(const Term *x) {
    unsigned n = 0;
    for (unsigned v = 0; v < 16; ++v) {
        const Term *y = related(x,v);
        for (uint32_t i = 0; y && i < y->users.count; ++i) for (unsigned k = 0; k < y->users.items[i]->count; ++k) if (y->users.items[i]->in[k].of == y) { ++n; break; }
    }
    return n;
}
/* Registers needed for the operands (Sethi and Ullman). Leaves with several users and shared values do not count. */
/* A fraction reads its operand twice. It is computed before other values. */
static int is_twofold(const Select *s, const Term *t) { return t->kind == TERM_FRACTION && t->in[0].of == t->in[1].of && t->base != BASE_HALF && s->p->cg->fragment && !s->early; }
static int label(Select *s, Term *t);
static int loads_row(const Select *s, const Term *t);
/* A row of the secondary program that would join the sum t if it were not uniform. */
static int joins_sum(const Term *t, unsigned k) {
    const Term *x = t->in[k].of;
    return t->kind == TERM_ADD && x->kind == TERM_MUL && x->secondary && !x->widened && x->readers == 1 && x->width > 1 && t->width > 1 && x->base == t->base && !t->in[k].absolute;
}
static int is_packed_row(const Term *t);
static int is_pair_operand(const Select *s, const Term *join);
static int is_split(const Select *s, const Term *t);
/* A value that a discard in front of this place has read. */
static int stands_ready(const Select *s, const Term *t) {
    if (!s->p->discards || only_uniforms(t)) return 0;
    if (t->turn) return 1;
    const Term *whole = t->texel ? t->texel : t;
    for (unsigned v = 0; v < 16 && is_register(s,t); ++v) {
        const Term *y = v ? whole->view[v] : whole;
        for (uint32_t i = 0; y && i < y->users.count; ++i) if (y->users.items[i]->turn) return 1;
    }
    return 0;
}
/* All operations that read lanes of a texel. */
static unsigned readers_of_texel(const Term *x) {
    const Term *whole = x->texel ? x->texel : x;
    unsigned n = whole->users.count;
    for (unsigned v = 1; v < 16; ++v) if (whole->view[v]) n += whole->view[v]->users.count;
    return n;
}
static unsigned lanes_read_of(const Term *y, const Term *t);
/* The registers for one of two numbers that are computed together. */
static int label_of_lane(Select *s, const Term *t, unsigned l) {
    int low = 0, high = 0;
    unsigned n = 0;
    for (unsigned k = 0; k < t->count; ++k) {
        Term *x = t->in[k].of;
        unsigned at = t->in[k].lane[l] & 1;
        int value = 0;
        if (is_register(s,x)) {
            if (x->kind != TERM_LITERAL && x->users.count != 1) continue;
            value = x->kind == TERM_INPUT || x->kind == TERM_QUERY;
        } else if (is_pair_operand(s,x)) value = label(s,x->in[at].of);
        else if (is_split(s,x)) value = label_of_lane(s,x,at);
        else if (is_tree_root(s,x)) continue;
        else value = label(s,x);
        if (!n || value < low) low = value;
        if (!n || value > high) high = value;
        ++n;
    }
    return !n ? 1 : n == 1 ? high : high+(high == low);
}
/* Counts the operands of t that matter and finds the lowest and the highest of their labels. */
static int is_read_elsewhere(const Select *s, const Term *x, const Term *own);
static int shares_variable(const Select *s, const Term *t) {
    for (unsigned k = 0; k < t->count; ++k) for (unsigned j = 0; j < t->in[k].of->count && (t->in[k].of->torn == 1 || t->in[k].of->torn == 5); ++j) for (unsigned i = 0; i < t->count; ++i)
        if (is_leaf(s,t->in[i].of) && t->in[i].of->kind != TERM_LITERAL && reaches(t->in[k].of,t->in[i].of)) return 1;
    return 0;
}
static int reads_torn(const Select *s, const Term *t) {
    for (unsigned k = 0; k < t->count; ++k) if ((s->torn && t->in[k].of == s->torn && !s->p->cg->fragment) || t->in[k].of->torn == 5) return 1;
    return 0;
}
static int adds_number(const Select *s, const Term *t);
/* Whether another operand of t is a number that the secondary program computes from the uniform x. */
static int is_read_beside(const Term *t, const Term *x) {
    for (unsigned k = 0; k < t->count; ++k) if (t->in[k].of != x && t->in[k].of->secondary && t->in[k].of->weighs && reaches(t->in[k].of,x)) return 1;
    return 0;
}
/* Whether the addend of t is the uniform half of a product with a sum. */
static int is_uniform_half(const Term *t, unsigned k) {
    const Term *x = t->in[k].of;
    if (t->kind != TERM_MAD || k != 2 || x->kind != TERM_MUL || !x->secondary || x->in[0].of->kind != TERM_UNIFORM || x->in[1].of->kind != TERM_UNIFORM) return 0;
    for (unsigned i = 0; i < 4; ++i) if (x->in[i&1].of == t->in[i>>1].of && x->in[i&1].lane[0] == t->in[i>>1].lane[0]) return 1;
    return 0;
}
/* The node whose four lanes the operand takes as they are, or the one that it repeats in all lanes. */
static const Node *whole_node(const Graph *g, const Operand *o, int repeated) {
    const Node *x = g->nodes.items+o->lane[0].node;
    for (unsigned l = 0; l < 4; ++l) if (o->lane[l].node != o->lane[0].node || o->lane[l].negative || o->lane[l].absolute || o->lane[l].lane != (repeated ? o->lane[0].lane : o->lane[0].lane+l)) return NULL;
    return repeated || ((x->width == 4 || x->op == OP_UNIFORM) && !(o->lane[0].lane & 3)) ? x : NULL;
}
/* A varying color, multiplied by a uniform one and then perhaps by others. */
static int is_color_chain(const Graph *g, const Node *x) {
    if (!x || x->op != OP_MULTIPLY || x->width != 4 || x->base != BASE_FLOAT) return 0;
    const Node *a = whole_node(g,x->in,0), *b = whole_node(g,x->in+1,0);
    if (a && a->op == OP_INPUT) return b && b->op == OP_UNIFORM;
    return (is_color_chain(g,a) && (b || whole_node(g,x->in+1,1))) || (a && is_color_chain(g,b));
}
/* The uniform factors of such a chain are multiplied with each other when the order is known. */
static int is_late_product(const Select *s, const Term *t) {
    const Graph *g = s->p->graph;
    if (s->p->cg->fragment || s->early || t->kind != TERM_MUL || t->width != 4 || t->place >= g->nodes.count) return 0;
    const Node *x = g->nodes.items+t->place;
    return is_color_chain(g,x) && !(whole_node(g,x->in,0) && whole_node(g,x->in,0)->op == OP_INPUT);
}
/* Whether operand k of t puts constant lanes beside those of a uniform that other operations or operands read as well. The SDK's
 * compiler does that in an operation of its own. */
static int joins_constants(const Term *t, unsigned k) {
    const Use *u = t->in+k;
    unsigned constant = 0, whole = 0;
    if (u->of->kind != TERM_UNIFORM) return 0;
    for (unsigned l = 0; l < t->width; ++l) constant += u->lane[l] > LANE_W;
    for (unsigned i = 0; i < t->count; ++i) whole += i != k && t->in[i].of == u->of;
    return constant && constant < t->width && (whole || u->of->readers > 1);
}
static int feeds_shared(const Select *s, const Term *t);
static unsigned need_of_operands(Select *s, const Term *t, int *lowest, int *highest) {
    int low = 0, high = 0, most = 0, times = 0;
    unsigned n = 0;
    for (unsigned k = 0; k < t->count; ++k) {
        Term *x = seen(t->in[k].of);
        int value;
        unsigned j = 0;
        while (j < k && seen(t->in[j].of) != x) ++j;
        int filled = !s->p->cg->fragment && !s->early && t->kind != TERM_DOT && joins_constants(t,k);
        if (j < k && !filled) continue;
        if (k < 2 && is_uniform(x) && !s->early && adds_number(s,t)) continue; /* the product is a number by then */
        if (!s->p->cg->fragment && !s->early && is_uniform_half(t,k)) { /* the sum is not multiplied out by then: its uniform counts beside the other operand of the sum */
            if (n > 1) continue;
            value = 0;
        }
        else if (filled) value = 1;
        else if (x->kind == TERM_LITERAL || is_apart(s,x)) value = 0;
        else if (!t->turn && stands_ready(s,x)) value = 1;
        else if (x->secondary && x->weighs && !s->early && !s->p->cg->fragment && (x->kind == TERM_JOIN || x->users.count == 1)) value = x->kind != TERM_JOIN && (joins_sum(t,k) || is_late_product(s,t)) ? 0 : x->weighs; /* uniforms that are put together for this operation or computed */
        else if (is_split(s,x)) {
            unsigned lanes = lanes_read_of(t,x);
            value = lanes & 1 ? label_of_lane(s,x,0) : 0;
            if (lanes & 2 && label_of_lane(s,x,1) > value) value = label_of_lane(s,x,1);
        }
        else if (is_register(s,x) && !x->secondary && !x->viewed) {
            const Term *whole = x->texel ? x->texel : x;
            unsigned users = whole->users.count;
            for (unsigned i = 0; i < whole->users.count; ++i) users -= whole->users.items[i]->torn == 2 && users > 1; /* the other lanes read it as well */
            if (t->torn == 4 && users == 2 && (whole->users.items[0] == t ? whole->users.items[1] : whole->users.items[0]) == t->in[!k].of) users = 1; /* the other operand reads it as well */
            for (unsigned v = 1; v < 16; ++v) if (whole->view[v]) users += whole->view[v]->users.count;
            if (users != 1 && !is_matrix_row(s,x)) continue;
            if (x->kind == TERM_UNIFORM && !s->p->cg->fragment && !s->early && t->kind == TERM_MAD && is_read_beside(t,x)) continue;
            if (!s->p->cg->fragment && !s->early && !s->cg->hints.single && x->kind == TERM_UNIFORM && t->kind == TERM_DOT && t->in[1-k].of->kind == TERM_JOIN && t->in[1-k].of->in[0].of->kind == TERM_DOT && is_read_elsewhere(s,x,t)) continue; /* the secondary program reads it as well */
            value = x->kind == TERM_INPUT || x->kind == TERM_QUERY;
        } else if (clamped_pair(s,x)) value = clamped_pair(s,x)->issued ? t->width > 1 && feeds_shared(s,x) : label(s,(Term *)clamped_pair(s,x)); /* the operands count until they are there, and for a vector one lane beside a number with several readers always does */
        else if (!is_tree_root(s,x)) value = x->secondary && !s->early ? joins_sum(t,k) ? 0 : x->weighs : label(s,x);
        else if (x->kind == TERM_SAMPLE && (x == t->in[k].of || related(x,0) != x || is_part_view(t->in[k].of)) && x->base == BASE_FLOAT && !x->secondary && reads_whole(x) == 1 && (readers_of_texel(x) == 1 || t->kind == TERM_JOIN || (!t->turn && stands_ready(s,x)))) value = 1;
        else continue;
        if (!n || value < low) low = value;
        if (!n || value > high) high = value;
        ++n;
        if (x->torn == 1 || x->torn == 5) continue;
        if (value == most) ++times;
        else if (value > most) { most = value; times = 1; }
    }
    if (times > 1 && high && most == high && reads_torn(s,t)) low = high; /* the other operands add up as always */
    else if (n > 1 && low == high && reads_torn(s,t) && !shares_variable(s,t)) low = 0; /* whose parts need no register beside the other values, unless both read the same variable */
    *lowest = low;
    *highest = high;
    return n;
}
/* A lane of a texel that goes to the color as it is while other operations read the texel. */
static int is_rest(const Term *t) {
    const Term *x = t->in[0].of->texel;
    if (!t->color || t->kind != TERM_COPY || !x || x->base != BASE_FLOAT) return 0;
    for (unsigned v = 0; v < 16; ++v) if ((v ? x->view[v] : x) && (v ? x->view[v] : x) != t->in[0].of && (v ? x->view[v] : x)->users.count) return 1;
    return 0;
}
/* Lanes written into the register of a texel, which counts like an operand. */
static int completes_texel(const Term *t) { return t->kind == TERM_COPY && t->sparse == 2 && t->web && t->web->half && t->web->term && t->web->term->kind == TERM_QUERY; }
/* The copy of a uniform for the first source of a sum of halves is made right before it. */
static int is_factor_copy(const Term *t) { return t->kind == TERM_COPY && t->half && t->base == BASE_HALF && t->direct && !t->secondary && only_uniforms(t); }
/* One of the two rows of a sum that does not join their products. Every variable of a vector counts, a product of whole
 * vectors like one of them, and a single lane from shared variables not at all. */
static int is_sum_row(const Select *s, const Term *t) {
    if (!s->p->cg->fragment || s->early || t->width != 4 || t->base != BASE_FLOAT || t->users.count != 1 || (t->kind != TERM_JOIN && t->kind != TERM_MUL)) return 0;
    const Term *sum = t->users.items[0];
    return sum->kind == TERM_ADD && sum->unfused && sum->width == 4 && sum->base == BASE_FLOAT;
}
static int is_constant_row(const Term *t) { return t->kind == TERM_JOIN && t->width == 4 && (t->in[0].of->kind == TERM_LITERAL || t->in[0].of->sides >= 4); }
static int label_row(Select *s, const Term *t) {
    int low = 0, high = 0;
    unsigned n = 0;
    if (t->kind == TERM_MUL) return 1;
    const Term *sum = t->users.items[0], *beside = sum->in[sum->in[0].of == t].of;
    int computed = 0;
    int plain = !is_leaf(s,t->in[3].of) && t->in[0].of->kind != TERM_MUL && same_source(t,0) == 7;
    int numbers = is_constant_row(t) || (plain && !is_uniform(t->in[0].of));
    if ((is_constant_row(t) ? t->in[0].of->sides != 4 : is_uniform(t->in[0].of) && plain) && !is_leaf(s,t->in[3].of)) { /* those of the pool are loaded behind the operands of the last lane */
        const Term *x = t->in[3].of;
        for (unsigned k = 0; k < x->count; ++k) if (!is_leaf(s,x->in[k].of) && label(s,x->in[k].of) > high) high = label(s,x->in[k].of);
        return high;
    }
    for (unsigned l = 0; l < t->count; ++l) {
        Term *x = t->in[l].of;
        unsigned j = 0;
        while (j < l && t->in[j].of != x) ++j;
        if (j < l) continue;
        int value = is_uniform(x) ? 0 : is_leaf(s,x) ? 1 : label(s,x), first, last;
        if (value && !is_leaf(s,x) && x->width == 1 && !need_of_operands(s,x,&first,&last)) value = 0;
        if (value && l == 3 && is_leaf(s,x) && x == beside->in[0].of) value = 0;
        if (value == 1 && l == 3 && plain && is_function(x)) value = 2;
        if (l == 3) computed = value;
        if (!n || value < low) low = value;
        if (!n || value > high) high = value;
        ++n;
    }
    if (n > 1 && high && !plain) high += high == low;
    if (!high && (is_constant_row(beside) || (is_leaf(s,t->in[3].of) && beside->in[0].of->kind != TERM_MUL))) return 1;
    if (numbers && high && computed) { /* when both need as much the one with constants comes first if they read the same variable */
        Term *other = sum->in[sum->in[0].of == t].of;
        if (other->kind != TERM_JOIN) return high;
        const Term *a = t->in[3].of, *b = other->in[0].of;
        int same = 0;
        for (unsigned k = 0; k < a->count && !is_leaf(s,a) && is_leaf(s,b); ++k) same = same || b == a->in[k].of || (is_texel(b) && is_texel(a->in[k].of) && related(b,0) == related(a->in[k].of,0));
        for (unsigned k = 0; k < a->count && !is_leaf(s,a) && !is_leaf(s,b); ++k) for (unsigned l = 0; l < b->count; ++l) {
            const Term *x = a->in[k].of, *y = b->in[l].of;
            same = same || (x == y && x->kind != TERM_LITERAL) || (is_texel(x) && is_texel(y) && related(x,0) == related(y,0));
        }
        if (same && label(s,other) == high) ++high;
    }
    return high;
}
/* A computed color of which both factors of a product take lanes. */
static int is_shared_color(const Term *x) { return x->width == 4 && x->base == BASE_FLOAT && x->users.count == 2 && !x->secondary && (term_is_pair(x) || x->kind == TERM_MAD); }
/* One factor of a color, put together from lanes of several variables. */
static int loads_row(const Select *s, const Term *t) {
    if (!s->p->cg->fragment || s->early || t->kind != TERM_JOIN || t->width != 4 || t->base != BASE_FLOAT || t->secondary || t->gathered || t->users.count != 1 || t->users.items[0]->kind != TERM_MUL) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (!is_leaf(s,t->in[k].of) && (k > 2 || !is_shared_color(t->in[k].of))) return 0;
    return 1;
}
/* A number beside the alpha of a color whose other lanes lie with a uniform in the other factor. */
static Term *number_of_row(const Select *s, const Term *t, Term **other) {
    if (!s->p->cg->fragment || s->early || t->kind != TERM_JOIN || t->width != 4 || t->base != BASE_FLOAT || t->secondary || t->gathered || t->users.count != 1 || t->users.items[0]->kind != TERM_MUL || same_source(t,0) != 7) return NULL;
    Term *y = t->users.items[0], *row = y->in[y->in[0].of == t].of, *x = t->in[0].of;
    if (is_leaf(s,x) || (!is_leaf(s,t->in[3].of) && !is_shared_color(t->in[3].of)) || t->in[3].lane[0] != LANE_W || t->in[3].negative || t->in[3].absolute || row == t || !loads_row(s,row) || same_source(row,0) != 7 || related(row->in[0].of,0) != related(t->in[3].of,0)) return NULL;
    for (unsigned l = 0; l < 3; ++l) if (row->in[l].lane[0] != l || row->in[l].negative || row->in[l].absolute) return NULL;
    if (row->in[0].of->base != BASE_FLOAT || (is_leaf(s,row->in[0].of) && holds_half(s,row->in[0].of))) return NULL;
    *other = row;
    return x;
}
/* Such a number comes first when its last operation needs a register for every operand. */
static int reads_no_uniform(Select *s, const Term *t) {
    Term *row;
    const Term *x = number_of_row(s,t,&row);
    int low, high;
    if (!x || is_function(x)) return 0;
    return !need_of_operands(s,x,&low,&high) || low;
}
/* The same function of three lanes beside the last lane of a color. */
static int maps_lanes(const Select *s, const Term *t) {
    if (!s->p->cg->fragment || s->early || t->kind != TERM_JOIN || t->width != 4 || t->base != BASE_FLOAT || t->secondary || t->gathered || t->users.count != 1 || t->users.items[0]->kind != TERM_MUL || !is_leaf(s,t->in[3].of)) return 0;
    for (unsigned l = 0; l < 3; ++l) if (!term_is_scalar(t->in[l].of) || t->in[l].of->kind != t->in[0].of->kind || t->in[l].negative || t->in[l].absolute) return 0;
    return 1;
}
/* Whether x is a uniform that an operation outside of the given output reads too. */
static int reads_shared_number(const Term *x, const Term *pack) {
    for (uint32_t i = 0; i < x->users.count && x->kind == TERM_UNIFORM; ++i) if (x->users.items[i]->pack != pack && !x->users.items[i]->secondary) return 1;
    return 0;
}
/* Whether the parts of an output come from several operations of the source. */
static int has_separate_parts(const Select *s, const Term *t) {
    if (t->kind != TERM_PACK || s->p->cg->fragment) return 0;
    int rows = 1, several = 0;
    for (unsigned k = 0; k < t->count; ++k) {
        rows = rows && t->in[k].of->kind == TERM_DOT;
        several = several || t->in[k].of->place != t->in[0].of->place;
        for (unsigned j = 0; j < t->in[k].of->count && t->in[k].of->kind != TERM_COPY && t->in[k].of->kind != TERM_ONE; ++j) if (reads_shared_number(t->in[k].of->in[j].of,t)) return 0;
    }
    return several && !rows;
}
/* They go to the output one after the other, and only the halves of one operation add up. */
static int label_parts(Select *s, const Term *t) {
    int most = 1;
    for (unsigned k = 0; k < t->count; ++k) {
        int own = label(s,t->in[k].of);
        for (unsigned i = 0; i < t->count; ++i) own += i != k && t->in[k].of->kind != TERM_COPY && t->in[i].of->place == t->in[k].of->place && label(s,t->in[i].of) == label(s,t->in[k].of) && i < k;
        if (own > most) most = own;
    }
    return most;
}
/* A vector of a number and the last lane of a variable, which a product reads as xx and xw. Nothing is in the lanes between them. */
static int is_gapped(const Term *t) { return t->kind == TERM_JOIN && t->width == 4 && t->live == 9 && t->in[1].lane[0] == LANE_NONE; }
/* The product of a number beside the last lane of a variable with another vector needs a register for the number and for the vector, unless that is
 * a uniform or the same variable. */
static int label_last(Select *s, const Term *t) {
    if (s->p->cg->fragment || s->early || t->kind != TERM_MUL || t->width != 4 || t->in[0].of->kind != TERM_JOIN || t->in[0].of->width != 4) return 0;
    const Term *x = t->in[0].of, *other = t->in[1].of;
    if (!is_gapped(x) && !(x->in[0].of->kind == TERM_DOT && x->in[0].of->triple && x->in[3].lane[0] == LANE_W)) return 0;
    int own = label(s,x->in[0].of), beside = other->kind == TERM_UNIFORM || other == x->in[3].of ? 0 : other->kind == TERM_JOIN && other->in[3].of->kind == TERM_JOIN && other->in[3].of->secondary ? other->in[3].of->weighs : 1;
    if (own < 1) own = 1;
    return own == beside ? own+1 : own;
}
/* Whether the program computes a value from the uniform x. */
static int is_computed_from(const Select *s, const Term *x) {
    for (uint32_t i = 0; i < s->roots.count; ++i) {
        const Term *t = s->roots.items[i].term;
        if (t->kind == TERM_COPY && t->in[0].of == x) continue;
        if (reaches(t,x)) return 1;
    }
    return 0;
}
/* Whether t is the color of a vertex program beside the last lane of a uniform, which is copied at the front. */
static int waits_for_turn(const Select *s, const Term *t) {
    int copies = t->kind == TERM_COPY;
    for (unsigned k = 0; k < t->count && t->kind == TERM_PACK; ++k) copies = (k == 0 || copies) && t->in[k].of->kind == TERM_COPY;
    if (s->p->cg->fragment || s->early || copies || (t->kind != TERM_PACK && !t->rooted)) return 0;
    for (uint32_t i = 0; i < s->roots.count; ++i) {
        const Result *r = result_of(s->p,s->roots.items[i].output);
        if (s->roots.items[i].term != t && !(t->kind == TERM_PACK && t->leaf == s->roots.items[i].output)) continue;
        return r && r->width == 4 && r->lane[3].of->kind == TERM_UNIFORM && r->lane[3].of->width == 4 && r->lane[3].lane == LANE_W && !r->lane[3].negative && !r->lane[3].absolute && !is_computed_from(s,r->lane[3].of);
    }
    return 0;
}
static int find_label(Select *s, Term *t) {
    if (waits_for_turn(s,t)) return t->label = 1;
    int last = label_last(s,t);
    if (last) return t->label = last;
    if (is_gapped(t)) return t->label = label(s,t->in[0].of) > 1 ? label(s,t->in[0].of) : 1; /* the copy of its last lane needs no register */
    if (t->kind == TERM_SAMPLE) return t->label = 1;
    if (is_joined_operand(s,t)) { /* one after the other */
        int first = label(s,t->in[0].of), second = label(s,t->in[1].of);
        return t->label = first > second ? first : second > 1 ? second : 1;
    }
    if (is_sum_row(s,t)) return t->label = label_row(s,t);
    if (t->kind == TERM_PACK && ((s->torn && !s->p->cg->fragment && t->in[t->count-1].of == s->alpha) || t->in[t->count-1].of->torn == 5)) return t->label = label(s,t->in[0].of); /* its last lane comes along */
    if (has_separate_parts(s,t)) return t->label = label_parts(s,t);
    int low, high;
    unsigned n = need_of_operands(s,t,&low,&high);
    if (s->apartly && t->width == 2 && ((t->paired && t->paired < 3) || (t->kind == TERM_JOIN && t->users.count == 1 && t->users.items[0]->paired && t->users.items[0]->paired < 3))) t->label = high ? high : 1;
    else if (s->p->cg->fragment && t->kind == TERM_JOIN && is_mapped(t)) t->label = 1; /* written lane by lane into one register */
    else if (is_twofold(s,t)) t->label = (high ? high : 1)+1;
    else if (t->under) t->label = high > label(s,t->under) ? high : label(s,t->under);
    else if (completes_texel(t)) t->label = high > 1 ? high : 1;
    else if (!high && loads_row(s,t)) t->label = 1;
    else if (high == 1 && reads_no_uniform(s,t)) t->label = 2;
    else if (maps_lanes(s,t)) t->label = high > 2 ? high : 1;
    else t->label = is_rest(t) || is_factor_copy(t) || (s->early && s->p->cg->fragment && is_packed_leaf(s,t) && !is_packed_row(t)) ? 0 : !n || (s->early && !high && (t->base != BASE_HALF || !s->p->cg->fragment)) ? 1 : n == 1 ? high : high+(high == low);
    return t->label;
}
static int label(Select *s, Term *t) {
    if (t->label >= 0) return t->label;
    int n = find_label(s,t);
    return t->label = t->ready && n > 1 ? 1 : n;
}

/* Two computed numbers that one operation on two lanes reads. */
static int is_pair_operand(const Select *s, const Term *join) {
    if (!s->p->cg->fragment || s->early || s->jumps || join->kind != TERM_JOIN || join->width != 2 || join->base != BASE_FLOAT || join->secondary || join->users.count != 1) return 0;
    const Term *y = join->users.items[0];
    if (y->width != 2 || (y->paired != 1 && y->paired != 2)) return 0;
    for (unsigned l = 0; l < 2; ++l) if (is_register(s,join->in[l].of) || join->in[l].of->width != 1 || join->in[l].of->kind == TERM_COPY || join->in[l].of->kind == TERM_SAMPLE || join->in[l].of->users.count != 1) return 0;
    return 1;
}
/* An operation on two such numbers, which are evaluated one by one. */
static int is_split(const Select *s, const Term *t) {
    if (!s->p->cg->fragment || s->early || s->jumps || t->width != 2 || (t->paired != 1 && t->paired != 2) || !term_is_pair(t)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (is_pair_operand(s,t->in[k].of) || (!is_register(s,t->in[k].of) && is_split(s,t->in[k].of))) return 1;
    return 0;
}
static int waits_for(const Select *s, const Term *t) {
    for (unsigned k = 0; k < t->count; ++k) {
        const Term *x = seen(t->in[k].of);
        if (!is_register(s,x) && (x->held || (is_split(s,x) && !x->issued))) return 1;
    }
    return 0;
}
static void append(Select *s, Term *t) {
    if (t->issued && !t->held) return;
    if (!t->held && waits_for(s,t)) { /* it follows as soon as the other number is there */
        t->issued = t->held = 1;
        *PUSH(s->cg,s->waiting) = t;
        return;
    }
    for (unsigned k = 0; k < t->count && s->early; ++k) if (t->in[k].of->aside == 1) append(s,t->in[k].of);
    t->issued = 1;
    t->at = s->order.count;
    *PUSH(s->cg,s->order) = t;
    if (s->torn == t && !s->p->cg->fragment) append(s,s->alpha);
    if (s->beside && (term_is_mask(t) || (t->kind == TERM_TEST && t->guards))) {
        Term *x = s->beside;
        s->beside = NULL;
        append(s,x);
    }
}

/* A color of three lanes that is written with all four, which the other lanes have to follow. */
static int fills_color(const Term *t) { return t->color && !t->first && t->width == 3 && t->last && (t->kind == TERM_COPY || t->kind == TERM_MAD || (t->masked && t->base == BASE_HALF)); }

/* The registers for what the operation y reads of t. */
static int label_read(Select *s, const Term *y, Term *t) {
    if (!is_split(s,t)) return label(s,t);
    unsigned lanes = lanes_read_of(y,t);
    int value = lanes & 1 ? label_of_lane(s,t,0) : 0, other = lanes & 2 ? label_of_lane(s,t,1) : 0;
    return other > value ? other : value;
}
/* The single lanes of a vertex output and the copies of registers come in their order. */
static int kid_label(Select *s, const Term *y, Term *t, int part) { return part && (t->width == 1 || (t->kind == TERM_COPY && term_is_leaf(t->in[0].of)) || !label_read(s,y,t)) ? 1 : label_read(s,y,t); }
/* No internal register survives the reading of a texture. So texels and the operations on halves come first, then the
 * operations on texels that need internal registers. */
static int finds_sample(const Select *s, const Term *t, Search q) {
    if (t->kind == TERM_SAMPLE) return 1;
    if (is_register(s,t)) return 0;
    if (!enters(visit_of(t),q,0)) return 0;
    for (unsigned k = 0; k < t->count; ++k) {
        const Term *x = seen(t->in[k].of);
        if (!is_register(s,x) && !x->issued && finds_sample(s,x,q)) return 1;
    }
    return 0;
}
static int has_sample(const Select *s, const Term *t) { return finds_sample(s,t,new_search(t)); }
static int sample_rank(const Select *s, const Term *t) {
    int half = is_half(t) || t->fused || (!t->formed && t->base == BASE_HALF && has_half_form(t));
    return half || t->kind == TERM_SAMPLE ? 0 : has_sample(s,t) ? 1 : 2;
}
/* Whether a texel of floats is looked up below t. */
static int finds_float_sample(const Select *s, const Term *t, Search q) {
    if (t->kind == TERM_SAMPLE && t->base != BASE_HALF) return 1;
    if (is_register(s,t) || !enters(visit_of(t),q,0)) return 0;
    for (unsigned k = 0; k < t->count; ++k) {
        const Term *x = seen(t->in[k].of);
        if (!is_register(s,x) && !x->issued && finds_float_sample(s,x,q)) return 1;
    }
    return 0;
}
/* Lookups come before other operands. Behind a discard those of halves are operations like others. */
static int puts_first(const Select *s, const Term *t, const Term *x) {
    if (!has_sample(s,x)) return 0;
    return !s->p->cg->fragment || s->early || s->jumps || !s->p->discards || t->turn || finds_float_sample(s,x,new_search(x));
}
/* The operands that have to be computed, the first one first. */
static int is_packed_row(const Term *t) { return t->kind == TERM_COPY && t->base == BASE_HALF && t->in[0].of->kind == TERM_JOIN; }
/* What is evaluated for a copy that is made right before its reader. */
static Term *copied_aside(const Select *s, Term *x) { return s->early && x->aside == 1 ? seen(x->in[x->in[0].of->kind == TERM_LITERAL].of) : x; }
/* Under an operation on floats one on halves waits for the lookups of floats. */
static int kid_rank(const Select *s, const Term *t, const Term *x) {
    if (s->p->cg->fragment && !s->early && t->base == BASE_FLOAT && x->base == BASE_HALF && !x->color && x->width > 1 && term_is_pair(x) && !finds_float_sample(s,x,new_search(x))) return 1;
    return sample_rank(s,x);
}
/* The operand that is evaluated in the given place when all of them need as many registers. */
static unsigned evaluated(const Term *t, unsigned k) {
    if (t->fused == 2) return (k+2)%3;
    if (!t->reversed) return k;
    return t->kind != TERM_MAD ? t->count-1-k : k < 2 ? 1-k : 2;
}
static unsigned chosen_lane(const Select *s, const Term *t);
static unsigned ordered_kids(Select *s, const Term *t, Term **kids) {
    unsigned n = 0;
    for (unsigned k = 0; k < t->count; ++k) {
        Term *x = seen(t->in[evaluated(t,k)].of);
        unsigned j = 0;
        x = copied_aside(s,x);
        if (is_register(s,x) || (is_tree_root(s,x) && t->kind != TERM_PACK)) continue;
        while (j < n && kids[j] != x) ++j;
        if (j == n) kids[n++] = x;
    }
    int samples = 0;
    for (unsigned i = 0; i < n; ++i) samples = samples || puts_first(s,t,kids[i]);
    for (unsigned i = 1; i < n && samples; ++i) for (unsigned j = i; j > 0 && kid_rank(s,t,kids[j]) < kid_rank(s,t,kids[j-1]); --j) {
        Term *x = kids[j]; kids[j] = kids[j-1]; kids[j-1] = x;
    }
    if (n == 2 && term_is_choice(t) && chosen_lane(s,t) && kids[0]->moves == 2 && kids[1] == t->in[0].of && kids[1]->moves == 1 && kids[1]->kind == TERM_COPY && is_leaf(s,kids[1]->in[0].of)) { /* the condition is loaded into its lane first */
        Term *x = kids[0]; kids[0] = kids[1]; kids[1] = x;
    }
    for (unsigned i = 1; i < n && s->early; ++i) for (unsigned j = i; j > 0 && is_packed_row(kids[j]) && !is_packed_row(kids[j-1]); --j) { /* lanes of several uniforms are put together first */
        Term *x = kids[j]; kids[j] = kids[j-1]; kids[j-1] = x;
    }
    return n;
}
static int finds_half(const Select *s, const Term *t, const Term *of, unsigned lane, Search q) {
    if (is_register(s,t)) return 0;
    if (!enters(visit_of(t),q,0)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if ((t->half && t->in[k].of == of && t->in[k].lane[0] == lane) || finds_half(s,t->in[k].of,of,lane,q)) return 1;
    return 0;
}
static int halves_read(const Select *s, const Term *t, const Term *of, unsigned lane) { return finds_half(s,t,of,lane,new_search(t)); }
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
/* An operation on halves that reads a varying where it lies is one on floats. Its constants are converted before. */
static void note_float_half(Select *s, Term *t) {
    int read = 0, same = 0;
    if (is_register(s,t) || is_leaf(s,t) || t->base != BASE_HALF || t->color || t->secondary || t->formed || !(term_is_pair(t) || t->kind == TERM_MAD) || only_uniforms(t)) return;
    for (unsigned k = 0; k < t->count; ++k) {
        const Term *x = t->in[k].of;
        read = read || (x->kind == TERM_INPUT && x->base == BASE_FLOAT && !x->common && (k < 2 || t->width == 1) && !(k == 1 && is_second_half(s,t)));
        for (unsigned j = 0; j < k; ++j) same = same || (is_uniform(x) && t->in[j].of == x && t->in[j].lane[0] == t->in[k].lane[0]);
        if (!is_uniform(x) || x->base != BASE_HALF) continue;
        for (unsigned l = 1; l < t->width; ++l) if (t->in[k].lane[l] != t->in[k].lane[0]) return;
        if (x->kind == TERM_LITERAL) {
            uint32_t bits = x->bits[t->in[k].lane[0]];
            if (!bits || (bits == 0x3f800000u && t->width > 1)) return; /* a constant of the hardware */
        }
    }
    if (!read || same) return;
    uint32_t before = s->widened.count;
    keep_floats(s,t);
    for (uint32_t i = before; i < s->widened.count; ++i) for (uint32_t k = i; k > before; --k) {
        Term *x = s->widened.items[k]; s->widened.items[k] = s->widened.items[k-1]; s->widened.items[k-1] = x;
    }
}
/* Whether a texel is looked up below t that the sum x does not need itself. */
static int finds_other_sample(const Select *s, const Term *t, const Term *x) {
    if (!has_sample(s,t)) return 0;
    for (uint32_t i = 0; i < s->p->terms.count; ++i) {
        const Term *y = s->p->terms.items[i];
        if (y->kind == TERM_SAMPLE && !is_register(s,y) && !y->issued && reaches(t,y) && !reaches(x,y)) return 1;
    }
    return 0;
}
/* So is a sum that is kept while a texture is read. */
static void note_crossing(Select *s, Term *t) {
    Term *kids[4];
    if (is_register(s,t)) return;
    unsigned n = ordered_kids(s,t,kids);
    for (unsigned i = 0; i < n; ++i) {
        Term *x = kids[i];
        int later = 0;
        for (unsigned j = i+1; j < n && x->fused; ++j) later = later || finds_other_sample(s,kids[j],x);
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
static int finds_mask(const Select *s, const Term *t, unsigned depth, Search q) {
    if (is_leaf(s,t) || !depth) return 0;
    if (t->masked) return 1;
    if (!enters(visit_of(t),q,depth)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (finds_mask(s,t->in[k].of,depth-1,q)) return 1;
    return 0;
}
static int holds_mask(const Select *s, const Term *t, unsigned depth) { return finds_mask(s,t,depth,new_search(t)); }
/* Whether a selection by one lane is below t. */
static int finds_single(const Select *s, const Term *t, unsigned depth, Search q) {
    if (is_leaf(s,t) || !depth || t->issued) return 0;
    if (t->masked || (term_is_choice(t) && t->width == 1 && !t->alone_at && t->base == BASE_FLOAT && !only_uniforms(t))) return 1;
    if (!enters(visit_of(t),q,depth)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (finds_single(s,t->in[k].of,depth-1,q)) return 1;
    return 0;
}
static int holds_single(const Select *s, const Term *t, unsigned depth) { return finds_single(s,t,depth,new_search(t)); }
static void issue_tree(Select *s, Term *t);
static void issue_kid(Select *s, const Term *reader, Term *t);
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
    for (unsigned i = 0; i < n; ++i) if (!is_tree_root(s,kids[i]) && !kids[i]->issued && label(s,kids[i]) >= label(s,xyz)) issue_kid(s,w,kids[i]);
    issue_tree(s,xyz);
}
/* The single lanes of a color are written one after the other, each into the result of the lanes before it. So what a
 * lane is computed from comes in front of all of them when it needs at least as many registers. */
static void issue_chain(Select *s, const Term *join) {
    Term *lanes[4], *kids[4];
    unsigned n = 0;
    if (!s->p->cg->fragment || s->early || (join->kind != TERM_JOIN && join->kind != TERM_PACK)) return;
    for (uint32_t i = 0; i < join->users.count; ++i) if (join->users.items[i]->paired) return;
    for (unsigned k = 0; k < join->count; ++k) if (join->in[k].of->kind == TERM_SAMPLE) return;
    for (unsigned k = 0; k < join->count; ++k) {
        Term *x = join->in[k].of;
        if (is_leaf(s,x) || (n && lanes[n-1] == x)) continue;
        if (x->width != 1 || x->issued || x->base == BASE_HALF || is_tree_root(s,x) || x->kind == TERM_GUARD || term_is_choice(x) || has_sample(s,x)) return;
        if (x->kind == TERM_COPY) continue;
        for (unsigned i = 0; i < n; ++i) if (lanes[i] == x) return;
        lanes[n++] = x;
    }
    if (n < 2) return;
    int need[4];
    need[0] = label(s,lanes[0]);
    for (unsigned i = 1; i < n; ++i) {
        int low, high;
        unsigned found = need_of_operands(s,lanes[i],&low,&high);
        if (!found || need[i-1] < low) low = need[i-1];
        if (!found || need[i-1] > high) high = need[i-1];
        need[i] = found ? high+(high == low) : high;
    }
    for (unsigned i = n; i-- > 1;) {
        unsigned count = ordered_kids(s,lanes[i],kids);
        for (unsigned a = 1; a < count; ++a) for (unsigned b = a; b > 0 && label(s,kids[b]) > label(s,kids[b-1]); --b) { Term *x = kids[b]; kids[b] = kids[b-1]; kids[b-1] = x; }
        for (unsigned a = 0; a < count; ++a) if (!kids[a]->issued && label(s,kids[a]) >= need[i-1]) issue_kid(s,lanes[i],kids[a]);
    }
    for (unsigned i = 0; i < n; ++i) if (!lanes[i]->issued) {
        unsigned left = 0, count = i+1 < n ? ordered_kids(s,lanes[i+1],kids) : 1;
        for (unsigned a = 0; a < count; ++a) left += i+1 == n || !kids[a]->issued;
        if (!left) lanes[i]->beside = lanes[i+1];
        issue_tree(s,lanes[i]);
    }
}
/* Two lanes that are only copied into one register. */
static int is_gather(const Select *s, const Term *t) {
    return t->kind == TERM_JOIN && t->width == 2 && is_leaf(s,t->in[0].of) && is_leaf(s,t->in[1].of);
}
/* Whether t becomes a part of the color, perhaps behind other operations. */
static int leads_to_color(const Term *t, unsigned depth, Search q) {
    if (t->color || t->kind == TERM_PACK) return 1;
    if (!enters(visit_of(t),q,depth)) return 0;
    for (uint32_t i = 0; i < t->users.count && depth; ++i) if (t->users.items[i]->kind != TERM_SAMPLE && leads_to_color(t->users.items[i],depth-1,q)) return 1;
    return 0;
}
static int feeds_color(const Term *t, unsigned depth) { return leads_to_color(t,depth,new_search(t)); }
/* The lanes of a coordinate come one after the other behind what they are computed from. */
/* Two numbers that are clamped together. */
static int feeds_clamp(const Term *t) {
    return t->users.count == 1 && (t->users.items[0]->kind == TERM_MIN || t->users.items[0]->kind == TERM_MAX) && t->users.items[0]->paired;
}
static int issue_lanes(Select *s, Term *t) {
    if ((!s->p->cg->fragment && !t->abreast) || s->early || t->kind != TERM_JOIN || t->width != 2 || t->base != BASE_FLOAT || t->color || is_mapped(t)) return 0;
    if (feeds_color(t,2)) return 0;
    for (unsigned l = 0; l < 2; ++l) if (is_leaf(s,t->in[l].of) || is_tree_root(s,t->in[l].of) || has_sample(s,t->in[l].of)) return 0;
    for (unsigned l = 0; l < 2; ++l) for (unsigned k = 0; k < t->in[l].of->count; ++k) {
        Term *x = t->in[l].of->in[k].of;
        if (!is_register(s,x) && !is_tree_root(s,x) && !x->issued) {
            if (l && !t->in[0].of->issued && feeds_clamp(t)) issue_tree(s,t->in[0].of); /* the first lane does not wait for what the second one reads */
            if (!x->issued) issue_tree(s,x);
        }
    }
    if (!t->in[0].of->issued && !t->in[1].of->issued) t->in[0].of->beside = t->in[1].of;
    for (unsigned l = 0; l < 2; ++l) if (!t->in[l].of->issued) issue_tree(s,t->in[l].of);
    append(s,t);
    return 1;
}
/* Four lanes that are only copied. */
static int is_copied_row(const Select *s, const Term *t) {
    if (!s->p->cg->fragment || s->early || t->kind != TERM_JOIN || t->width != 4 || t->base != BASE_FLOAT || is_half(t) || t->gathered || t->color || t->secondary || t->users.count != 1) return 0;
    for (unsigned l = 0; l < 4; ++l) if (!is_leaf(s,t->in[l].of) || t->in[l].negative || t->in[l].absolute) return 0;
    return 1;
}
/* The uniform of which the first lanes of a row are copies, or their variable. */
static const Term *first_leaf(const Term *t) {
    const Term *x = t->in[0].of;
    for (unsigned l = 1; l < x->width && x->kind == TERM_JOIN; ++l) if (x->in[l].of != x->in[0].of || x->in[l].lane[0] != x->in[0].lane[0]) return x;
    return x->kind == TERM_JOIN ? x->in[0].of : x;
}
/* A row of one lane in three places, which is the last lane of the other row, and a lane of another variable. */
static int is_spread_row(const Term *a, const Term *b) {
    const Use *u = a->in, *last = b->in+3;
    if (is_uniform(u->of) || is_uniform(a->in[3].of) || related(a->in[3].of,0) == related(b->in[0].of,0)) return 0;
    for (unsigned l = 1; l < 3; ++l) if (a->in[l].of != u->of || a->in[l].lane[0] != u->lane[0]) return 0;
    return last->of == u->of && last->lane[0] == u->lane[0] && (a->in[3].of != u->of || a->in[3].lane[0] != u->lane[0]);
}
/* Whether the variable in the first lane of a row is in the other row as well. */
static int leads_both(const Term *a, const Term *b) {
    const Use *u = a->in;
    if (is_spread_row(a,b)) return 1;
    if (u->of->kind == TERM_JOIN) {
        const Term *x = first_leaf(a);
        for (unsigned l = 1; l < 4 && x != u->of; ++l) if (b->in[l].of == x && b->in[l].lane[0] == u->of->in[0].lane[0] && a->in[l].of != x) return 1;
        return 0;
    }
    if (is_texel(u->of) || u->of->kind == TERM_LITERAL || u->lane[0] != LANE_X) return 0;
    for (unsigned l = 1; l < 4; ++l) if (b->in[l].of == u->of && b->in[l].lane[0] == l && a->in[l].of != u->of) return 1;
    return 0;
}
/* The row that begins with such a variable comes first, unless the other one begins with a texel of which this one has lanes. */
static int is_first_row(const Select *s, const Term *a, const Term *b) {
    if (!is_copied_row(s,a) || !is_copied_row(s,b) || !leads_both(a,b) || (a->in[0].of->kind == TERM_JOIN && leads_both(b,a))) return 0;
    for (unsigned l = 1; l < 4 && is_texel(b->in[0].of); ++l) if (a->in[l].of == b->in[0].of || related(a->in[l].of,0) == related(b->in[0].of,0)) return 0;
    return 1;
}
static void issue_tree(Select *s, Term *t);
/* The last lane of a texel becomes a half behind the condition that selects the other lanes, or in front of it when that only reads what is there. */
static void find_beside(Select *s, const Term *t) {
    const Term *a = NULL, *b = NULL;
    for (unsigned k = 0; k < t->count; ++k) if (t->in[k].of->color && t->in[k].of->kind == TERM_COPY) {
        if (t->in[k].of->first == 3 && t->in[k].of->width == 1) b = t->in[k].of;
        else if (!t->in[k].of->first && t->in[k].of->width == 3) a = t->in[k].of;
    }
    if (!a || !b || s->p->tests.count) return;
    a = a->in[0].of;
    Term *x = b->in[0].of;
    if (!(a->kind == TERM_GUARD || (term_is_choice(a) && a->masked)) || a->width != 3 || x->kind != TERM_COPY || x->base != BASE_HALF || x->width != 1 || !is_leaf(s,x->in[0].of) || !is_texel(x->in[0].of) || x->in[0].of->base != BASE_FLOAT || x->issued) return;
    const Term *mask = a->in[0].of;
    if (mask->moves && !mask->secondary) mask = mask->in[0].of;
    int first = only_uniforms(mask) && !is_switch(mask);
    for (unsigned k = 0; k < 2 && !first; ++k) first = is_leaf(s,mask->in[k].of) && is_texel(mask->in[k].of) && (a->kind == TERM_GUARD || !(mask->in[k].lane[0] & 1));
    if (first) append(s,x);
    else s->beside = x;
}
/* What the blocks of a selection read and other operations as well. */
/* The outermost statement in whose block another one computes the value t. */
static Term *statement_around(Term *t, unsigned depth) {
    Term *around = NULL;
    int selects = 0;
    for (Term *x = t; x && depth; --depth) {
        selects |= x->kind == TERM_GUARD || (term_is_choice(x) && x->body);
        if (is_guarded(x)) {
            if (selects && x->target->jump && !is_ground(x)) around = x->target;
            x = x->target;
        } else if (x->target) x = x->target;
        else {
            Term *user = NULL;
            for (uint32_t i = 0; i < x->users.count; ++i) {
                if (user && x->users.items[i] != user) { /* several operations of one block may read it */
                    user = (Term *)block_of(x,16);
                    break;
                }
                user = x->users.items[i];
            }
            x = user;
        }
    }
    return around;
}
/* Whether t is a part of the statement or only computed for its parts. */
static int stays_within(const Term *t, const Term *statement, Search q) {
    for (const Term *x = t; x; x = x->target) if (x == statement) return 1;
    if (statement->in[0].of == t) return 1;
    for (const Term *y = statement; y->kind == TERM_GUARD; y = y->in[1].of) if (y->in[0].of == t) return 1;
    if (!t->users.count) return 0;
    if (!enters(visit_of(t),q,0)) return 1; /* the first reader outside of it ends the search */
    for (uint32_t i = 0; i < t->users.count; ++i) if (!stays_within(t->users.items[i],statement,q)) return 0;
    return 1;
}
static void issue_outside(Select *s, Term *t, const Term *statement, Search q) {
    if (is_register(s,t) || t->issued) return;
    if (!stays_within(t,statement,new_search(statement))) { issue_tree(s,t); return; }
    if (!enters(&t->issue,q,0)) return;
    for (unsigned k = 0; k < t->count; ++k) issue_outside(s,t->in[k].of,statement,q);
}
static void issue_before(Select *s, Term *t, const Term *to, Search q) {
    if (t->viewed && t->viewed->kind == TERM_SAMPLE && t->viewed->part && !t->viewed->issued) t = t->viewed; /* one lane of a lookup */
    const Term *block = block_of(t,32);
    int stands = (is_block_result(t) && t->body) || (t->kind == TERM_SAMPLE && !t->part); /* blocks and lookups in front of the statement */
    if (t->stored && !t->target && !is_register(s,t) && term_is_pair(t) && !t->issued) stands = 1; /* the operation of the other side */
    if (t->kind == TERM_SAMPLE && t->part && !t->target && !block) stands = 1; /* both sides of a statement in a block read it */
    if ((is_leaf(s,t) && !(stands && !is_register(s,t))) || t->issued) return;
    while (block && block != to) block = block_of(block->target,32); /* a block in this one */
    if (t->kind == TERM_GUARD && t->nest) { /* a statement in the block, whose operands may stand in front of it */
        Search outside = new_search(t);
        for (unsigned k = 0; k < t->count; ++k) issue_outside(s,t->in[k].of,t,outside);
        return;
    }
    if (!block) { issue_tree(s,t); return; }
    if (!enters(&t->issue,q,0)) return;
    for (unsigned k = 0; k < t->count; ++k) issue_before(s,t->in[k].of,to,q);
}
/* The tests of a condition with several parts. A value that is read or computed lies in front of the second one. */
static void issue_tests(Select *s, Term *t, Term *base) {
    if (t->issued) return;
    int second = t->count == 3 && !t->flags && !term_is_chain(t->in[2].of);
    if (t->count == 3) issue_tests(s,t->in[2].of,base);
    for (unsigned k = 2; k-- > 0;) if (!is_leaf(s,t->in[k].of) && !t->in[k].of->issued) {
        if (t->in[k].of->width == 1) t->in[k].of->shadow = 1;
        issue_tree(s,t->in[k].of);
    }
    const Term *of = base ? base->in[0].of : NULL;
    if (second && of && !base->issued && (base->kind != TERM_COPY || ((is_texel(of) || !is_leaf(s,of)) && !is_uniform(of)))) issue_tree(s,base);
    append(s,t);
}
/* Whether a varying that the test reads is still needed behind it. Else the test comes first and frees its register. */
static int keeps_operand(const Select *s, const Term *t, const Term *test) {
    for (unsigned k = 0; k < t->count && !is_leaf(s,t); ++k) {
        const Term *x = t->in[k].of;
        if (!is_leaf(s,x)) { if (x->kind != TERM_TEST && keeps_operand(s,x,test)) return 1; continue; }
        if (x->kind != TERM_INPUT && x->kind != TERM_QUERY) continue;
        for (uint32_t i = 0; i < x->users.count; ++i) {
            const Term *user = x->users.items[i];
            if (user == t || user == test) continue;
            for (unsigned j = 0; j < user->count; ++j) for (unsigned l = 0; l < term_reads(user) && user->in[j].of == x; ++l) if (user->in[j].lane[l] == t->in[k].lane[0]) return 1;
        }
    }
    return 0;
}
/* A selection of one lane without computed values. */
static int selects_leaves(const Select *s, const Term *t) {
    if (!term_is_choice(t) || t->width != 1 || is_half(t)) return 0;
    for (unsigned k = 0; k < 3; ++k) {
        const Term *x = t->in[k].of;
        while (!is_leaf(s,x) && x->kind == TERM_COPY) x = x->in[0].of;
        if (!is_leaf(s,x) && !x->secondary && (k || !term_is_mask(x))) return 0;
    }
    return 1;
}
/* A coordinate that is computed from varyings and constants stands in front of the branch when derivatives are needed. */
static int is_hoisted(const Term *t) {
    if (t->kind == TERM_INPUT || t->kind == TERM_LITERAL) return 1;
    if (term_is_leaf(t) || t->kind == TERM_SAMPLE || t->kind == TERM_GUARD) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (!is_hoisted(t->in[k].of)) return 0;
    return 1;
}
static int shares_input(const Term *t, const Term *test, Search q) {
    if (t->kind == TERM_INPUT) return depends_on(test,t);
    if (!enters(plain_of(t),q,0)) return 0;
    for (unsigned k = 0; k < t->count && !term_is_leaf(t); ++k) if (shares_input(t->in[k].of,test,q)) return 1;
    return 0;
}
static int reads_same(const Term *t, const Term *test) { return shares_input(t,test,new_search(t)); }
/* One of a variable that the test reads as well comes in front of the test. */
static Term *find_hoisted(Term *t, const Term *test, Term *best, Search q) {
    if (t->viewed) t = t->viewed;
    Term *x = t->kind == TERM_SAMPLE && t->steep ? t->in[0].of : NULL;
    if (x && !term_is_leaf(x) && !x->issued && is_hoisted(x) && (!test || reads_same(x,test)) && (!best || x->place < best->place)) best = x;
    if (!enters(issue_of(t),q,0)) return best;
    for (unsigned k = 0; k < t->count && !term_is_leaf(t); ++k) if (!t->in[k].of->issued) best = find_hoisted(t->in[k].of,test,best,q);
    return best;
}
static Term *next_hoisted(Term *t, const Term *test, Term *best) { return find_hoisted(t,test,best,new_search(t)); }
/* Those of the blocks of t, in the order of the source. With a test only what reads the same as it. */
static void issue_coordinates(Select *s, Term *t, const Term *test) {
    for (;;) {
        Term *best = NULL;
        for (unsigned k = 1; k < t->count; ++k) if (!t->in[k].of->issued) best = next_hoisted(t->in[k].of,test,best);
        if (!best) return;
        issue_tree(s,best);
    }
}
static int finds_statement(const Term *t, unsigned depth, Search q) {
    if (is_block_result(t)) return !t->issued;
    if (!enters(visit_of(t),q,depth)) return 0;
    for (unsigned k = 0; k < t->count && depth && !t->issued && !term_is_leaf(t); ++k) if (finds_statement(t->in[k].of,depth-1,q)) return 1;
    return 0;
}
static int holds_block(const Term *t, unsigned depth) { return finds_statement(t,depth,new_search(t)); }
/* The blocks below t of the statements in front of the condition x. */
static void issue_tree(Select *s, Term *t);
static Term *statement_around(Term *t, unsigned depth);
static void issue_earlier(Select *s, Term *t, const Term *x, unsigned depth, Search q) {
    if (!depth || t->issued || term_is_leaf(t) || !enters(&t->issue,q,depth)) return;
    for (unsigned k = 0; k < t->count; ++k) issue_earlier(s,t->in[k].of,x,depth-1,q);
    const Term *of = !t->web ? NULL : t->web->over ? t->web->over->term : t->web->term; /* unless the block changes what the condition reads */
    if (is_block_result(t) && t->body && t->body < x->place && !t->issued && !reaches(t,x) && !(of && reaches(x,of)) && !statement_around(t,32)) issue_tree(s,t);
}
/* The comparison that puts a value together stands behind the one that selects it, but in front of an old value that is computed. */
static int has_guard(const Term *t);
static void issue_filled(Select *s, Term *t) {
    Term *g = t->fills, *test = g->in[0].of, *old = t->in[t->in[1].of == g ? 2 : 1].of, *mask = t->in[0].of;
    while (mask->kind == TERM_COPY && !is_leaf(s,mask->in[0].of)) mask = mask->in[0].of;
    t->fills = NULL;
    if (!is_leaf(s,old) && !old->issued) {
        if (!has_guard(old) && !test->issued) issue_tree(s,test);
        issue_tree(s,old);
    }
    if (term_is_mask(mask) && !mask->issued) issue_tree(s,mask);
    if (!g->issued) issue_tree(s,g);
}
static void issue_kid(Select *s, const Term *reader, Term *t) {
    s->asker = reader;
    issue_tree(s,t);
}
/* The lanes that the operation y reads of t. */
static unsigned lanes_read_of(const Term *y, const Term *t) {
    unsigned lanes = 0;
    for (unsigned k = 0; k < y->count; ++k) for (unsigned l = 0; l < term_reads(y); ++l) if (y->in[k].of == t && y->in[k].lane[l] < 2) lanes |= 1u<<y->in[k].lane[l];
    return lanes ? lanes : 3;
}
/* Evaluates single lanes of an operation on two numbers. When both are there, the operation follows and then what has waited for it. */
static void issue_split(Select *s, Term *t, unsigned lanes) {
    for (unsigned l = 0; l < 2; ++l) if (lanes>>l & 1 && !(t->begun>>l & 1)) {
        t->begun |= (uint8_t)(1u<<l);
        for (unsigned k = 0; k < t->count; ++k) {
            Term *x = t->in[k].of;
            if (is_register(s,x)) continue;
            unsigned at = t->in[k].lane[l] & 1;
            if (is_pair_operand(s,x)) { if (!x->in[at].of->issued) issue_kid(s,x,x->in[at].of); }
            else if (is_split(s,x)) issue_split(s,x,1u<<at);
            else if (!x->issued) issue_kid(s,t,x);
        }
    }
    if (t->begun != 3 || t->issued) return;
    for (unsigned k = 0; k < t->count; ++k) if (is_pair_operand(s,t->in[k].of)) append(s,t->in[k].of);
    append(s,t);
    for (uint32_t i = 0; i < s->waiting.count;) {
        Term *x = s->waiting.items[i];
        if (waits_for(s,x)) { ++i; continue; }
        for (uint32_t k = i+1; k < s->waiting.count; ++k) s->waiting.items[k-1] = s->waiting.items[k];
        --s->waiting.count;
        append(s,x);
        x->held = 0;
        i = 0;
    }
}
static void issue_tree(Select *s, Term *t) {
    if (is_split(s,t)) {
        issue_split(s,t,s->asker ? lanes_read_of(s->asker,t) : 3);
        return;
    }
    if (s->torn && t == s->alpha && !s->torn->issued) issue_tree(s,s->torn); /* a color is computed as a whole */
    Term *kids[4];
    if (t->fills && !t->issued) issue_filled(s,t);
    if (s->jumps && !s->early && s->p->cg->fragment && term_is_mask(t) && !t->issued) {
        Search q = new_search(t);
        for (uint32_t i = 0; i < s->tops.count; ++i) issue_earlier(s,s->tops.items[i],t,16,q);
    }
    if (issue_lanes(s,t)) return;
    if (t->kind == TERM_JOIN) issue_last(s,t);
    issue_chain(s,t);
    if (t->after && !t->after->issued) issue_tree(s,t->after);
    if (t->under && !t->under->issued) issue_tree(s,t->under);
    for (unsigned k = 0; k < t->count && is_joined_operand(s,t); ++k) { /* one after the other */
        Term *x = t->in[k].of;
        if (!is_leaf(s,x) && !x->issued && !is_tree_root(s,x)) issue_tree(s,x);
    }
    if (t->kind == TERM_GUARD) { /* a test that reads the first value comes behind it, and so does one that needs its predicate */
        Term *first = t->in[1].of;
        if (t->jump && t->base == BASE_HALF && first->kind == TERM_COPY && depends_on(t->in[2].of,first) && !first->issued) issue_tree(s,first); /* the block reads the converted value */
        if (t->leave && first->nest) ; /* it lies in a block */
        else if (first->kind == TERM_GUARD ? first->in[0].of != t->in[0].of : first->kind != TERM_COPY && t->body && !t->both && (depends_on(t->in[2].of,first) || t->in[2].of->width < t->width || depends_on(t->in[0].of,first) || (t->in[2].of->kind != TERM_SAMPLE && keeps_operand(s,t->in[0].of,t->in[0].of)))) if (!first->issued) issue_tree(s,first);
        Term *base = t->in[1].of;
        if (s->cg->hints.behind && !t->jump && !t->in[0].of->issued && !base->issued) {
            unsigned n = tests_before(s,s->order.count);
            if (n < 32 && s->cg->hints.behind>>n & 1) issue_tree(s,base);
        }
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
        if (!t->jump && !base->issued && term_is_chain(t->in[0].of) && holds_block(base,16)) issue_tree(s,base); /* its condition would replace the first part of this one */
        if (!t->jump && (term_is_chain(t->in[0].of) || is_switch(t->in[0].of))) {
            Term *x = t->in[2].of;
            for (unsigned k = 0; k < base->count && x->kind == TERM_COPY && base->kind != TERM_COPY; ++k) if (base->in[k].of == x->in[0].of && !base->in[k].unified) x->in[0].unified = 0; /* the copy that the other value reads */
            issue_tests(s,t->in[0].of,base);
        }
        if (t->jump) {
            Term *test = t->in[0].of;
            if (!t->leave && base->stored && !base->issued) issue_tree(s,base); /* the blocks change it */
            if (!t->leave && base->kind == TERM_COPY && !base->issued && !is_leaf(s,base->in[0].of) && base->in[0].of->issued) issue_tree(s,base); /* what has been selected is moved out at once */
            if (t->base != BASE_HALF && !test->issued) issue_coordinates(s,t,test);
            if (!test->issued) { if (term_is_chain(test)) issue_tests(s,test,NULL); else issue_tree(s,test); }
            if (!t->leave && (t->base == BASE_HALF || !depends_on(t->in[2].of,base))) issue_coordinates(s,t,NULL);
            if (!t->leave && !base->issued) issue_tree(s,base);
            for (unsigned k = 1; k < t->count; ++k) if (!is_ground(t->in[k].of)) issue_before(s,t->in[k].of,t->in[k].of,new_search(t->in[k].of));
            t->jump->issued = t->exit->issued = 0;
            for (unsigned k = 0; t->relays && k < RELAYS; ++k) if (t->relays[k]) t->relays[k]->issued = 0;
            issue_coordinates(s,t,NULL);
            if (t->relays && !t->leave) {
                append(s,t->relays[RELAY_JUMP]);
                append(s,t->relays[RELAY_LABEL]);
            }
            append(s,t->jump);
            if (t->leave) {
                Term *set = t->relays ? t->relays[RELAY_FALSE] : NULL;
                t->leave->issued = t->other->issued = 0;
                if (set && base->kind == TERM_SAMPLE && is_hoisted(base->in[0].of)) append(s,set); /* in the place of an empty instruction, as long as no operation follows the lookup */
                issue_tree(s,base);
                if (set) append(s,set);
                append(s,t->leave);
                append(s,t->other);
                for (unsigned k = RELAY_TRUE; set && k < RELAYS; ++k) append(s,t->relays[k]);
                if (set) {
                    append(s,t->relays[RELAY_JUMP]);
                    append(s,t->relays[RELAY_LABEL]);
                    append(s,t->relays[RELAY_LAST]);
                }
            }
            for (unsigned k = t->count; k-- > 2 && t->count > 3;) for (unsigned i = 0; i < t->in[k].of->count; ++i) { /* what the operations of two parts read comes first */
                Term *x = t->in[k].of->in[i].of;
                if (!is_leaf(s,x) && !x->issued) issue_tree(s,x);
            }
            for (unsigned k = 2; k < t->count; ++k) issue_tree(s,t->in[k].of);
            if (t->leave && t->relays && !t->relays[RELAY_FALSE]) append(s,t->relays[RELAY_LAST]);
            append(s,t->exit);
        }
        for (unsigned k = 0; k < t->count; ++k) if (!t->in[k].of->issued && !(!k && term_is_leaf(t->in[0].of))) issue_tree(s,t->in[k].of); /* without a condition the first one is a leaf */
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
    if (n == 2 && s->p->cg->fragment && adds_last_lane(t) && kids[1]->width == 1 && kids[0]->width > 1) { /* the lane had two readers */
        issue_kid(s,t,kids[1]);
        n = 1;
    }
    int lanes = t->kind == TERM_PACK; /* the operations on halves of a color come in the order of its lanes */
    for (unsigned i = 0; i < n; ++i) lanes = lanes && kids[i]->color && (kids[i]->base == BASE_HALF || (kids[i]->turn && kids[i]->whole));
    int parts = t->kind == TERM_PACK && !s->p->cg->fragment;
    int samples = 0;
    for (unsigned i = 0; i < n; ++i) samples = samples || puts_first(s,t,kids[i]);
    for (unsigned i = 1; i < n && !lanes; ++i) for (unsigned j = i; j > 0 && (!samples || kid_rank(s,t,kids[j]) == kid_rank(s,t,kids[j-1])) && (is_twofold(s,kids[j]) == is_twofold(s,kids[j-1]) ? kid_label(s,t,kids[j],parts) > kid_label(s,t,kids[j-1],parts) : is_twofold(s,kids[j])); --j) {
        Term *x = kids[j]; kids[j] = kids[j-1]; kids[j-1] = x;
    }
    int colors = 0; /* a color is evaluated before the pairs are made */
    for (unsigned i = 0; i < n && t->kind == TERM_MAD && s->p->cg->fragment && !s->early; ++i) colors = colors || keeps_alpha(s,kids[i]);
    if (colors) {
        n = ordered_kids(s,t,kids);
        for (unsigned i = 1; i < n; ++i) for (unsigned j = i; j > 0 && kids[j]->solo > kids[j-1]->solo; --j) { Term *x = kids[j]; kids[j] = kids[j-1]; kids[j-1] = x; }
    }
    if (n == 2 && t->kind == TERM_JOIN && t->width == 4 && is_color(t) && selects_leaves(s,kids[0]) && kids[1]->width == 3 && (term_is_pair(kids[1]) || kids[1]->kind == TERM_MAD)) { Term *x = kids[0]; kids[0] = kids[1]; kids[1] = x; } /* the other lanes come before an alpha that is only selected */
    if (n == 2 && term_is_pair(t) && label(s,kids[0]) == label(s,kids[1]) && is_first_row(s,kids[1],kids[0])) { Term *x = kids[0]; kids[0] = kids[1]; kids[1] = x; }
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
    if (term_is_choice(t) && t->width > 2 && t->masked && is_half(t)) for (unsigned i = n; i-- > 1;) { /* and before the lanes of a texel are arranged */
        const Term *x = kids[i-1];
        if (kids[i] != t->in[0].of || x->kind != TERM_COPY || !is_texel(x->in[0].of) || x->in[0].of->base != BASE_HALF) continue;
        kids[i] = kids[i-1];
        kids[i-1] = t->in[0].of;
    }
    for (unsigned i = 0; i+1 < n && term_is_choice(t) && t->width == 2 && t->masked && !is_half(t); ++i) if (kids[i] == t->in[0].of && kids[i]->kind == TERM_COPY && only_uniforms(kids[i])) { kids[i] = kids[i+1]; kids[i+1] = t->in[0].of; } /* one from the secondary program comes last */
    if (term_is_choice(t) && t->width == 1) for (unsigned i = 0; i+1 < n; ++i) { /* lanes of varyings are moved before those of texels */
        Term *x = kids[i], *y = kids[i+1];
        if (x == t->in[0].of || y == t->in[0].of || !x->moves || !y->moves || x->secondary || y->secondary) continue;
        if (is_texel(x->in[0].of) && y->in[0].of->kind == TERM_INPUT) { kids[i] = y; kids[i+1] = x; }
    }
    for (unsigned i = 0; i+1 < n && term_is_choice(t) && t->width == 1 && t->in[0].of->moves == 2 && term_is_mask(t->in[0].of->in[0].of); ++i) if (kids[i] == t->in[0].of) { kids[i] = kids[i+1]; kids[i+1] = t->in[0].of; }
    for (unsigned i = 1; i < n && term_is_choice(t) && t->width == 1 && !is_half(t) && t->in[0].of->width == 4 && (!only_uniforms(t->in[0].of) || (t->in[0].of->leads && kids[i-1]->moves == 2)); ++i) if (kids[i] == t->in[0].of && (is_moved(kids[i-1]) || (t->in[0].of->leads && kids[i-1]->moves == 2))) { kids[i] = kids[i-1]; kids[i-1] = t->in[0].of; }
    for (unsigned i = 0; i+1 < n && term_is_choice(t) && t->in[0].of->leads && only_uniforms(t->in[0].of); ++i) if (kids[i] == t->in[0].of && (is_moved(kids[i+1]) || kids[i+1]->ghost == t)) { kids[i] = kids[i+1]; kids[i+1] = t->in[0].of; }
    for (unsigned i = 0; i+1 < n && term_is_choice(t) && t->in[0].of->upper && !s->early; ++i) if (kids[i] == t->in[0].of && kids[i+1]->moves == 1) { kids[i] = kids[i+1]; kids[i+1] = t->in[0].of; }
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
    Term *copies[3];
    unsigned copied = 0;
    for (unsigned i = 0; i < n && t->kind == TERM_MAD && t->width == 4 && s->p->cg->fragment && !s->early; ++i) { /* copies with constants come behind everything that is computed */
        Term *x = kids[i];
        if (x->kind != TERM_ONE || x->issued || x->secondary || is_tree_root(s,x) || !has_constant(x->in,4)) continue;
        copies[copied++] = x;
        kids[i] = is_register(s,x->in[0].of) || is_tree_root(s,x->in[0].of) ? x : x->in[0].of;
        if (kids[i] != x && kids[i]->width == 1) kids[i]->shadow = 1;
    }
    for (unsigned i = 0; i < n; ++i) {
        int copy = 0;
        for (unsigned k = 0; k < copied; ++k) copy |= copies[k] == kids[i];
        if (copy) continue;
        if (kids[i]->issued && !is_tree_root(s,kids[i])) continue;
        if (!is_tree_root(s,kids[i])) { issue_kid(s,t,kids[i]); continue; }
        if (kids[i]->kind == TERM_SAMPLE) continue; /* it is the color */
        Term *keep = NEW(s->cg,Term);
        keep->kind = TERM_KEEP;
        keep->in[0].of = kids[i];
        keep->first = (uint16_t)(s->p->output_register[t->leaf]+kids[i]->position);
        append(s,keep);
    }
    int turned = copied && t->in[0].absolute && !t->in[1].absolute; /* the first factor has the sign, the copies keep their order */
    for (unsigned k = 0; k < t->count && copied; ++k) for (unsigned i = 0; i < copied; ++i) if (copies[i] == t->in[turned && k < 2 ? 1-k : k].of && !copies[i]->issued) append(s,copies[i]);
    append(s,t);
}

static int parts_ready(const Select *s, const Term *t, Search q) {
    if (!enters(issue_of(t),q,0)) return 1;
    if (t->after && !t->after->issued && !is_register(s,t->after) && !parts_ready(s,t->after,q)) return 0;
    for (unsigned k = 0; k < t->count; ++k) {
        const Term *x = seen(t->in[k].of);
        if (is_register(s,x) || is_gathered(x)) continue;
        if (is_tree_root(s,x) ? !x->issued : !parts_ready(s,x,q)) return 0;
    }
    return 1;
}
static const Term *partner_tree(Select *s, const Term *t);
static const Term *reading_tree(const Select *s, const Term *t);
static int tree_ready(Select *s, const Term *t) {
    const Term *x = is_joined_operand(s,t) ? NULL : partner_tree(s,t);
    return parts_ready(s,t,new_search(t)) && (!x || parts_ready(s,x,new_search(x)));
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
/* Whether another operation reads an attribute that an output has as it is. */
static int is_needed_later(const Term *t) {
    for (uint32_t i = 0; i < t->in[0].of->users.count; ++i) if (!t->in[0].of->users.items[i]->edge) return 1;
    return 0;
}
/* When only two outputs are copies of attributes and one of them has four lanes, the one that would wait for the other readers of its attribute
 * is copied at the front with the other one. */
static int follows_copies(const Select *s, const Term *t) {
    const Term *wide = NULL, *other = NULL;
    if (s->p->cg->fragment || s->early) return 0;
    for (uint32_t i = 0; i < s->roots.count; ++i) {
        const Term *x = s->roots.items[i].term;
        const Result *r = result_of(s->p,s->roots.items[i].output);
        if (x->kind != TERM_COPY || x->in[0].of->kind != TERM_INPUT) continue;
        if (r->width == 1) return 0;
        if (x->edge != 1) continue;
        if (s->roots.items[i].first != s->p->output_register[s->roots.items[i].output]) { if (!wide && !other) return 0; continue; }
        if (x->width != 2 || (r->width == 4 ? wide : other) || (r->width == 4 && (r->lane[3].of != x->in[0].of || r->lane[3].lane != LANE_W))) return 0;
        if (r->width == 4) wide = x;
        else other = x;
    }
    if (!wide || !other || wide->in[0].of == other->in[0].of || is_needed_later(wide) == is_needed_later(other)) return 0;
    return is_needed_later(wide) ? t->in[0].of == wide->in[0].of : t == other;
}
static int is_last_of_color(const Program *p, unsigned at) {
    for (uint32_t i = 0; i < p->results.count; ++i) if (p->results.items[i].width+p->results.items[i].first == 4u && p->output_register[p->results.items[i].output]+3u == at) return 1;
    return 0;
}
/* The last lane of a color as it is in an attribute, beside lanes that are computed. */
static int is_kept_alpha(const Select *s, const Term *t) {
    const Use *u = t->in;
    return !s->p->cg->fragment && !s->early && t->kind == TERM_COPY && t->rooted && !t->edge && !t->sparse && t->width == 1 && !t->moves && u->of->kind == TERM_INPUT && u->lane[0] == LANE_W && !u->negative && !u->absolute && t->first&1 && t->first > 2 && is_last_of_color(s->p,t->first);
}
static int copy_place(const Select *s, const Term *t) {
    const Term *x = t->in[0].of;
    if (is_kept_alpha(s,t)) return -1;
    if (t->edge == 3) return 0;
    if (t->edge == 4) return 1; /* behind all others */
    if (t->edge == 2 && x->kind == TERM_UNIFORM) return -1;
    if (is_behind(s,t)) return 1;
    if (t->turn && t->color && t->whole && t->width == 2) return 0;
    if (!t->edge || fills_color(t) || t->sparse) return 0;
    if (t->color && holds_half(s,x)) return 1;
    for (uint32_t i = 0; i < x->users.count; ++i) {
        const Term *user = x->users.items[i];
        if (user == t) continue;
        if (user->edge ? user->in[0].lane[0] == t->in[0].lane[0] : halves(s,user,x) > t->in[0].lane[0]/2u) return follows_copies(s,t) ? -1 : !t->inner;
    }
    return -1;
}

/* Whether the other factor of a dot product with the sum t lies in an internal register, so that t can stay in its output: an
 * attribute that other operations read as well, or a computed vector that is not a sum itself. */
static int is_factor_inside(const Term *x, const Term *t) {
    unsigned readers = 0;
    if (x->kind == TERM_INPUT) {
        for (uint32_t i = 0; i < x->users.count; ++i) readers += !x->users.items[i]->edge;
        return readers > 1 && (t->kind == TERM_ADD || t->kind == TERM_MUL);
    }
    return !term_is_leaf(x) && !x->secondary && x->width > 1 && t->kind == TERM_ADD && x->kind != TERM_ADD;
}
static int feeds_rows(const Term *t);
static int is_rotated(const Term *t);
/* Whether nothing but dot products and the sums that follow them reads the vector. */
static int feeds_dots(const Term *t) {
    unsigned dots = 0;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if (y->kind == TERM_DOT) ++dots;
        else if (!y->rooted || y->kind != TERM_MAD) return 0;
    }
    return dots > 0 && !t->rooted;
}
/* The rows of a rotated vector lie in unified registers when a dot product reads them beside another computed vector without a sign. */
static int lies_beside_vector(const Term *t) {
    int beside = 0;
    for (uint32_t i = 0; i < t->users.count && is_rotated(t); ++i) {
        const Term *y = t->users.items[i];
        const Use *own = y->in+(y->in[0].of != t), *other = y->in+(y->in[0].of == t);
        if (y->kind != TERM_DOT) continue;
        if (y->lanes != 3 || other->of == t || term_is_leaf(other->of) || other->of->secondary || is_rotated(other->of) || !feeds_dots(other->of) || own->negative || own->absolute || other->negative || other->absolute) return 0;
        beside = 1;
    }
    return beside;
}
/* A vector that goes to an output is read there by a dot product of it and another computed vector, unless that one is read at its output. */
static int is_read_at_output(const Term *t) {
    int read = 0;
    for (uint32_t i = 0; i < t->users.count && t->rooted && t->width == 3; ++i) {
        const Term *y = t->users.items[i];
        const Use *own = y->in+(y->in[0].of != t), *other = y->in+(y->in[0].of == t);
        if (y->kind != TERM_DOT) continue;
        if (y->lanes != 3 || y->secondary || other->of == t || term_is_leaf(other->of) || other->of->secondary || other->of->direct || own->absolute || other->negative || other->absolute) return 0;
        read = 1;
    }
    return read;
}
/* A dot product reads a vector in an internal register, from which it is copied to the output. */
static int is_dotted(const Select *s, const Term *t) {
    if (s->p->cg->fragment || s->early || t->width < 2 || t->base != BASE_FLOAT || s->cg->hints.single > 1) return 0;
    if (!s->cg->hints.single && (lies_beside_vector(t) || is_read_at_output(t))) return 0;
    if (feeds_rows(t)) return 1;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i], *other = y->in[y->in[0].of == t].of;
        if (y->kind != TERM_DOT || y->secondary || (t->width == 2 && y->lanes > 2)) continue;
        if (other != t && other->kind == TERM_UNIFORM && other->users.count > 1) continue; /* it is loaded for the others as well */
        if (other != t && is_factor_inside(other,t)) continue;
        return 1;
    }
    return 0;
}
/* Rows of a product with a matrix that are neighbouring lanes of one output and that a dot product reads as a vector stay together in an internal register. */
static void hold_rows(Select *s) {
    for (uint32_t i = 0; i < s->p->terms.count && !s->p->cg->fragment && !s->early; ++i) {
        Term *join = s->p->terms.items[i];
        uint32_t at = 0;
        if (join->kind != TERM_JOIN || join->base != BASE_FLOAT || join->width < 2 || join->rooted || join->secondary || !is_dotted(s,join)) continue;
        while (at < s->roots.count && s->roots.items[at].term != join->in[0].of) ++at;
        int held = at+join->width <= s->roots.count;
        for (unsigned l = 0; l < join->width && held; ++l) {
            const Use *u = join->in+l;
            const Root *r = s->roots.items+at+l;
            held = r->term == u->of && r->output == s->roots.items[at].output && r->first == s->roots.items[at].first+l && u->of->kind == TERM_DOT && u->of->width == 1 && u->of->first == r->first && !u->negative && !u->absolute && !u->lane[0];
        }
        if (!held) continue;
        for (unsigned l = 0; l < join->width; ++l) join->in[l].of->rooted = 0;
        join->rooted = 1;
        join->first = s->roots.items[at].first;
        s->roots.items[at].term = join;
        s->roots.count -= join->width-1u;
        memmove(s->roots.items+at+1,s->roots.items+at+join->width,(s->roots.count-at-1)*sizeof *s->roots.items);
    }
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
        if (join->kind == TERM_DOT && join->width == 1 && join->pack && join->pack != t->pack && !join->alone && !(join->pack->first & 1) && (join->position == 1 || t->width > 1)) {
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
/* Copies behind the secondary program do not count. */
static int is_read_early(const Term *t) {
    if (t->doubles) return 1;
    for (uint32_t i = 0; i < t->users.count; ++i) if (t->users.items[i]->aside != 2) return 1;
    return 0;
}
/* Whether a value reads a variable that stays loaded for others. */
static int shares_operand(const Select *s, const Term *t) {
    for (unsigned k = 0; k < t->count && t->width > 1 && term_is_pair(t); ++k) {
        const Term *x = t->in[k].of;
        if (is_leaf(s,x) && x->kind != TERM_LITERAL && x->users.count > 1 && !t->in[k].unified && !is_even(t->in+k,t->width)) return 1;
    }
    return 0;
}
static int shares_uniform(const Select *s, const Term *t) {
    for (unsigned k = 0; k < t->count && t->width > 1 && term_is_pair(t); ++k) {
        const Term *x = t->in[k].of;
        if (x->kind == TERM_UNIFORM && is_leaf(s,x) && x->users.count > 1 && !t->in[k].unified && !is_even(t->in+k,t->width)) return 1;
    }
    return 0;
}
/* Whether a value or what belongs to its tree reads a uniform vector that others read as well. It is loaded for all of them, which waits
 * for everything else. */
static int finds_loaded(const Select *s, const Term *t, Search q) {
    if (is_register(s,t) || !enters(visit_of(t),q,0)) return 0;
    for (unsigned k = 0; k < t->count; ++k) {
        const Term *x = t->in[k].of;
        if (x->kind != TERM_UNIFORM || !is_leaf(s,x)) {
            if (!is_register(s,x) && !is_tree_root(s,x) && finds_loaded(s,x,q)) return 1;
            continue;
        }
        if (x->users.count > 1 && !t->in[k].unified && x->width > 1) return 1;
    }
    return 0;
}
static int waits_for_uniform(const Select *s, const Term *t) { return finds_loaded(s,t,new_search(t)); }
/* A number computed from a lane of a uniform that another operation reads as well. */
static int reads_shared_uniform(const Select *s, const Term *t) {
    if (t->width > 1) return 0;
    for (unsigned k = 0; k < t->count; ++k) {
        const Term *x = t->in[k].of;
        if (x->kind == TERM_UNIFORM ? x->users.count > 1 : !is_register(s,x) && x->users.count == 1 && reads_shared_uniform(s,x)) return 1;
    }
    return 0;
}
static unsigned evaluated_kids(Select *s, const Term *t, Term **kids);
/* Numbers the operations in the order of their evaluation and notes which one reads each value first. */
static void note_needs(Select *s, Term *t, uint32_t *count) {
    Term *kids[8];
    t = seen(t);
    if (term_is_leaf(t) || t->numbered) return;
    t->numbered = 1;
    unsigned n = evaluated_kids(s,t,kids);
    for (unsigned i = 0; i < n; ++i) note_needs(s,kids[i],count);
    for (unsigned k = 0; k < t->count; ++k) note_needs(s,t->in[k].of,count);
    ++*count;
    for (unsigned k = 0; k < t->count; ++k) if (!seen(t->in[k].of)->need) seen(t->in[k].of)->need = *count;
}
/* The longest way from an operation to the end of the program. */
static int note_height(Term *t) {
    if (t->tall) return t->height;
    t->tall = 1;
    t->height = 0;
    for (uint32_t i = 0; i < t->users.count; ++i) if (note_height(t->users.items[i]) >= t->height) t->height = t->users.items[i]->height+1;
    return t->height;
}
static void forget_height(Select *s, Term *t) { (void)s; t->tall = 0; }
static int is_product(const Term *t) { return t->kind == TERM_JOIN && t->in[0].of->kind == TERM_DOT && t->in[0].of->lanes == 4; }
/* A difference that is multiplied in the source and has become a product with a computed addend. */
static int is_distributed(const Term *t) { return t->kind == TERM_MAD && t->width == 1 && t->in[2].of->secondary && t->in[2].of->kind == TERM_MUL; }
/* Whether t is a row of a product of a vector with a matrix to which the next one is added. All of them count as one operation. */
static int is_followed_row(const Term *t) {
    const Term *next = t->users.count == 1 ? t->users.items[0] : t;
    if ((t->kind != TERM_MUL && t->kind != TERM_MAD) || t->width != 4 || next->kind != TERM_MAD || next->width != 4 || next->in[2].of != t) return 0;
    for (unsigned k = 0; k < 2; ++k) for (unsigned j = 0; j < 2; ++j) if (t->in[k].of == next->in[j].of && t->in[k].of->width > 1 && is_even(t->in+k,4) && is_even(next->in+j,4)) return 1;
    return 0;
}
static int is_constant_lane(const Term *x) { return x->secondary || x->kind == TERM_UNIFORM || x->kind == TERM_LITERAL; }
/* Whether a color gets its last lane on its own, as the constant one of a factor or from a uniform that is copied beside the other lanes. Such a
 * color counts as one operation more. */
static int joins_alpha(const Term *t) {
    for (unsigned k = 0; k < 2 && t->width == 4 && (term_is_pair(t) || t->kind == TERM_MAD); ++k) if (t->in[k].lane[3] == LANE_1 && t->in[k].lane[0] != LANE_1) return 1;
    for (uint32_t i = 0; i < t->users.count && t->width == 3 && t->rooted; ++i) {
        const Term *pack = t->users.items[i];
        for (unsigned k = 0; k < pack->count && pack->kind == TERM_PACK; ++k) {
            const Term *x = pack->in[k].of;
            if (x != t && x->kind == TERM_COPY && x->width == 1 && is_constant_lane(x->in[0].of)) return 1;
        }
    }
    return 0;
}
/* The operations on the longest way from a value to an output of a vertex program. */
static int note_steps(Term *t) {
    if (t->tall) return t->height;
    t->tall = 1;
    t->height = 0;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        Term *y = t->users.items[i];
        int n = note_steps(y)+(y->kind != TERM_PACK && y->kind != TERM_COPY && y->kind != TERM_JOIN && !is_followed_row(y))+is_distributed(y)+joins_alpha(y)+(y->kind == TERM_EXP)+2*(y->width == 4 && is_product(y)); /* a whole product and an exponent count as two */
        if (n > t->height) t->height = n;
    }
    return t->height;
}
static void find_steps(Select *s, Term *t) { (void)s; note_steps(t); }
static void find_height(Select *s, Term *t) { (void)s; note_height(t); }
/* A vector of halves that stays in its registers, because a dot product reads the loaded copy of a uniform beside it. */
static int meets_loaded(const Select *s, const Term *t) {
    if (!s->p->cg->fragment || s->early || t->kind != TERM_MAD || t->base != BASE_HALF || !t->half || t->width != 3) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        for (unsigned k = 0; k < 2 && y->kind == TERM_DOT && y->half; ++k) if (y->in[k].of == t && is_loaded_for(s,y->in[1-k].of,y)) return 1;
    }
    return 0;
}
/* The place of the output that t is a part of among the results, which stand in the order of their assignments. */
static uint32_t turn_of(const Select *s, const Term *t) {
    const Program *p = s->p;
    uint32_t turn = 0;
    unsigned begin = 0;
    for (uint32_t i = 0; i < p->results.count && !p->cg->fragment && !s->early; ++i) {
        unsigned at = p->output_register[p->results.items[i].output];
        if (at <= t->first && at >= begin) { begin = at; turn = i; }
    }
    return turn;
}
static int is_rotated(const Term *t) { /* three dot products with one vector */
    for (unsigned l = 0; l < t->width && t->kind == TERM_JOIN; ++l) if (t->in[l].of->kind != TERM_DOT || t->in[l].of->lanes != 3) return 0;
    return t->kind == TERM_JOIN && t->width == 3;
}
static int finds_other_reader(Term *t, const Term *x, const Term *own, Search q) {
    if (term_is_leaf(t) || !enters(visit_of(t),q,0)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if ((t->in[k].of == x && t != own) || finds_other_reader(t->in[k].of,x,own,q)) return 1;
    return 0;
}
/* Whether anything but one operation reads a uniform, also in the secondary program. */
static int is_read_elsewhere(const Select *s, const Term *x, const Term *own) {
    Search q = new_search(x);
    for (uint32_t i = 0; i < s->tops.count; ++i) if (finds_other_reader(s->tops.items[i],x,own,q)) return 1;
    return 0;
}
/* Whether the rows of a product with a matrix read t. */
static int is_vector_read(const Term *t) {
    for (uint32_t i = 0; i < t->users.count; ++i) if (t->users.items[i]->kind == TERM_DOT && t->users.items[i]->lanes == 4) return 1;
    return feeds_rows(t);
}
/* Whether an operation besides own reads one of the uniforms from which x is computed. */
static int shares_number(const Select *s, const Term *x, const Term *own) {
    if (x->kind == TERM_UNIFORM) return is_read_elsewhere(s,x,own);
    for (unsigned k = 0; k < x->count && !term_is_leaf(x); ++k) if (shares_number(s,x->in[k].of,x)) return 1;
    return 0;
}
/* Whether a row of the position, which reads t, is also another output as it is. */
static int is_position_copied(const Select *s, const Term *t) {
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *row = t->users.items[i];
        unsigned outputs = 0;
        for (uint32_t n = 0; n < s->p->results.count && row->kind == TERM_DOT; ++n) for (unsigned l = 0; l < s->p->results.items[n].width; ++l) outputs += s->p->results.items[n].lane[l].of == row;
        if (outputs > 1) return 1;
    }
    return 0;
}
/* Whether t is a normalized vector. */
static int is_unit(const Term *t) { return t->kind == TERM_MUL && t->width == 3 && (t->in[0].of->kind == TERM_RSQ || t->in[1].of->kind == TERM_RSQ); }
/* An attribute that an operation with uniforms changes waits for a rotated or normalized vector when something else reads these uniforms too, and comes first
 * when something else reads the matrix of the vector. Otherwise the one from which more operations lead to an output comes first. The position
 * counts as three of them, and one more when a plain sum or product keeps other lanes of the attribute. Returns -1 for other values. */
static int waits_for_vector(const Select *s, const Term *sum, const Term *vector) {
    int uniforms = 0, attributes = 0, fused = 0, shared = 0, keeps = sum->width == 4, steps = is_rotated(vector) && is_position_copied(s,sum) ? 5 : sum->height > 3 ? sum->height : 3;
    if ((!is_rotated(vector) && !is_unit(vector)) || sum->base != BASE_FLOAT || !is_vector_read(sum)) return -1;
    for (unsigned l = 0; l < sum->width && sum->kind == TERM_JOIN; ++l) if (!term_is_leaf(sum->in[l].of)) { sum = sum->in[l].of; break; }
    if (sum->kind != TERM_MAD && sum->kind != TERM_ADD && sum->kind != TERM_MUL) return -1;
    for (unsigned k = 0; k < sum->count; ++k) {
        const Term *x = sum->in[k].of;
        if (x->kind == TERM_INPUT) { ++attributes; continue; }
        if (x->kind == TERM_LITERAL) continue;
        if (!x->secondary && x->kind != TERM_UNIFORM) return -1;
        if (sum->kind == TERM_MUL && x->kind != TERM_UNIFORM && x->width == 1) return -1;
        shared |= shares_number(s,x,sum);
        ++uniforms;
        fused |= sum->kind == TERM_ADD && x->kind == TERM_MUL;
    }
    if (!uniforms || !attributes) return -1;
    fused |= sum->kind == TERM_MAD;
    int rows = shares_number(s,vector,NULL);
    if (shared || rows) return shared && (!rows || fused);
    return vector->height > steps+!(fused || !keeps);
}
/* A sum with the rows of a product of the position. */
static int adds_rows(const Term *t) {
    for (unsigned k = 0; k < t->count && t->kind == TERM_ADD && t->width == 3; ++k) {
        const Term *x = t->in[k].of;
        if (x->kind == TERM_JOIN && x->in[0].of->kind == TERM_DOT && x->in[0].of->lanes == 4) return 1;
    }
    return 0;
}
/* The tree that reads two joined numbers. */
static const Term *reading_tree(const Select *s, const Term *t) {
    const Term *x = t;
    do {
        uint32_t i = 0;
        while (i+1 < x->users.count && x->users.items[i]->partner) ++i;
        x = x->users.count ? x->users.items[i] : NULL;
    } while (x && !is_tree_root(s,x));
    return x;
}
/* The tree in whose place t is evaluated: for an output that is clamped beside another number that of this number, see stand_beside in
 * rewrite.c, and for two joined numbers that need no more than one register that of what reads them. */
static const Term *partner_tree(Select *s, const Term *t) {
    const Term *x = t->partner ? t->partner : t->kind == TERM_PACK && t->count ? t->in[0].of->partner : NULL;
    if (!x && (is_joined_operand(s,t) || clamped_pair(s,t))) x = reading_tree(s,t);
    while (x && !is_tree_root(s,x) && x->users.count) x = x->users.items[0];
    return x == t || (x && x->issued) ? NULL : x;
}
/* Whether t is a clamp of two joined numbers, one of which a number with several readers needs, such as the base of a cube. */
static int feeds_shared(const Select *s, const Term *t) {
    for (uint32_t i = 0; i < t->users.count && clamped_pair(s,t); ++i) {
        const Term *y = t->users.items[i];
        if (y->width == 2 && y->paired ? feeds_shared(s,y) : !y->partner && !y->rooted && y->width == 1 && y->users.count > 1) return 1;
    }
    return 0;
}
/* What needs such a clamp that is not there yet comes behind everything else. */
static int awaits_clamps(const Select *s, const Term *t, Search q) {
    if (s->p->cg->fragment || s->early || is_leaf(s,t) || !enters(visit_of(t),q,0)) return 0;
    if (feeds_shared(s,t)) return 1;
    for (unsigned k = 0; k < t->count; ++k) {
        const Term *x = t->in[k].of;
        if (!x->issued && !is_leaf(s,x) && !is_joined_operand(s,x) && (!is_tree_root(s,x) || feeds_shared(s,x) || x->width == 1) && awaits_clamps(s,x,q)) return 1;
    }
    return 0;
}
/* One row of a product with the whole position, which something beside the output reads. */
static int is_shared_row(const Term *t) { return t->kind == TERM_DOT && t->width == 1 && t->lanes == 4; }
/* Whether t belongs to the series of a sine or cosine, or reads one. */
static int leads_to_wave(const Term *t) {
    for (unsigned n = 0; n < 16 && t->width == 1 && t->users.count; ++n) {
        if (t->kind == TERM_DOT) return t->lanes == 2;
        if (t->kind != TERM_MAD && t->kind != TERM_MUL && t->kind != TERM_ADD && t->kind != TERM_FRACTION) return 0;
        t = t->users.items[0];
        if (t->kind == TERM_JOIN && t->width == 2 && t->users.count) t = t->users.items[0];
    }
    return 0;
}
/* Whether t needs a vector that is not there yet and is rotated by a matrix that other operations read as well. */
static int reads_shared_rows(const Select *s, const Term *t, Search q) {
    if (is_leaf(s,t) || t->issued || !enters(visit_of(t),q,0)) return 0;
    if (is_rotated(t)) return shares_number(s,t,NULL);
    for (unsigned k = 0; k < t->count; ++k) if (reads_shared_rows(s,t->in[k].of,q)) return 1;
    return 0;
}
static int comes_before(Select *s, const Term *a, const Term *b) {
    if (s->early && a->changes_position != b->changes_position && !s->p->cg->fragment) return a->changes_position; /* the position is evaluated first */
    int late_a = awaits_clamps(s,a,new_search(a)), late_b = awaits_clamps(s,b,new_search(b));
    if (late_a != late_b) return late_b;
    const Term *x = partner_tree(s,a), *y = partner_tree(s,b);
    if (x == b || y == a) return x == b;
    if (x) a = x;
    if (y) b = y;
    if (!s->p->cg->fragment && !s->early && leads_to_wave(a) != leads_to_wave(b)) { /* a position with a sine comes before a vector that is rotated by the same matrix */
        int wave = leads_to_wave(a);
        if (reads_shared_rows(s,wave ? b : a,new_search(wave ? b : a))) return wave;
    }
    if (a->turn != b->turn) return a->turn-1u < b->turn-1u;
    int shared_a = is_read_early(a) && !is_copied_beside(s,a), shared_b = is_read_early(b) && !is_copied_beside(s,b);
    if (shared_a != shared_b) return shared_a;
    if (shared_a && !s->p->cg->fragment && !s->early) {
        int x = waits_for_vector(s,a,b), y = waits_for_vector(s,b,a);
        if (x >= 0) return !x;
        if (y >= 0) return y;
        int normal_a = is_rotated(a) || is_unit(a), normal_b = is_rotated(b) || is_unit(b);
        if (normal_a ? is_product(b) : is_product(a) && normal_b) return normal_a; /* a normal comes before the product of a position */
        if (adds_rows(a) != adds_rows(b) && label(s,(Term *)a) == label(s,(Term *)b)) return adds_rows(b); /* other vectors come before it */
    }
    if (a->color && b->color && fills_color(a) != fills_color(b)) return fills_color(a);
    if (!shared_a && s->early && s->p->cg->fragment && a->base == BASE_HALF && b->base == BASE_HALF && (a->reader != b->reader || label(s,(Term *)a) == label(s,(Term *)b))) return 0; /* they are found in the order of their readers */
    if (shared_a && meets_loaded(s,a) != meets_loaded(s,b)) return meets_loaded(s,a);
    if (label(s,(Term *)a) != label(s,(Term *)b)) return label(s,(Term *)a) > label(s,(Term *)b);
    if (shared_a && !s->early && !s->p->cg->fragment && is_shared_row(a) != is_shared_row(b) && (a->width > 1 || b->width > 1) && a->height != b->height) return a->height > b->height; /* the one from which more operations lead to an output */
    if (shared_a && !s->early && s->p->cg->fragment && a->kind != TERM_SAMPLE && b->kind != TERM_SAMPLE && !shares_uniform(s,a) && !shares_uniform(s,b)) {
        if (waits_for_uniform(s,a) != waits_for_uniform(s,b)) return waits_for_uniform(s,b);
        if (a->height != b->height) return a->height > b->height;
    }
    if (shared_a && !s->early && s->p->cg->fragment && !s->p->discards && (a->kind == TERM_SAMPLE) != (b->kind == TERM_SAMPLE)) { /* halves from another texel come before a lookup */
        const Term *x = a->kind == TERM_SAMPLE ? b : a;
        if (x->kind == TERM_MAD && x->base == BASE_HALF && is_leaf(s,x->in[0].of) && is_texel(x->in[0].of)) return x == a;
    }
    if (shared_a && (a->kind == TERM_MAD) != (b->kind == TERM_MAD) && !(s->p->cg->fragment && !s->early && a->need && a->need == b->need && reads_shared_uniform(s,a->kind == TERM_MAD ? b : a))) return b->kind == TERM_MAD;
    if (shared_a && !s->early && s->p->cg->fragment && (a->kind == TERM_SAMPLE) != (b->kind == TERM_SAMPLE)) { /* a lookup against a computed value */
        const Term *x = a->kind == TERM_SAMPLE ? b : a;
        if (waits_for_uniform(s,x)) return x != a;
        if (a->need && b->need && a->need != b->need) return a->need < b->need;
    }
    else if (shared_a && !s->early && s->p->cg->fragment && a->base != BASE_HALF && b->base != BASE_HALF && shares_operand(s,a) != shares_operand(s,b)) return shares_operand(s,b);
    if (!shared_a && a->first != b->first) {
        uint32_t x = turn_of(s,a), y = turn_of(s,b);
        return x != y ? x < y : a->first < b->first;
    }
    return (a->rank ? a->rank-1u : a->place) < (b->rank ? b->rank-1u : b->place);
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
static void forget_label(Select *s, Term *t) { (void)s; t->label = -1; }
static void note_solo(Select *s, Term *t) { t->solo = is_register(s,t) ? 0 : label(s,t); }
static void collect_tree(Select *s, Term *t) { if (!is_register(s,t) && is_tree_root(s,t) && !is_gathered(t)) *PUSH(s->cg,s->trees) = t; }

/* Four lanes that wait for nothing but would otherwise come at the end follow the first copy. */
static int copies_late(const Select *s, const Term *t) {
    const Result *r = NULL;
    if (s->p->cg->fragment || s->early || t->kind != TERM_COPY || t->edge != 1 || t->in[0].of->kind != TERM_INPUT) return 0;
    for (uint32_t i = 0; i < s->roots.count; ++i) if (s->roots.items[i].term == t) r = result_of(s->p,s->roots.items[i].output);
    if (r && r->width == 4 && is_needed_later(t)) return 1;
    return t->inner && r && r->width < 4 ? 2 : 0;
}
static void copies_at(Select *s, int place) {
    for (;;) {
        Term *best = NULL;
        for (uint32_t i = 0; i < s->trees.count; ++i) {
            Term *t = s->trees.items[i];
            if (t->issued || !(t->edge || is_behind(s,t) || is_kept_alpha(s,t)) || copy_place(s,t) != place) continue;
            if (!best || (place < 0 && copies_late(s,t) != copies_late(s,best) ? copies_late(s,t) < copies_late(s,best) : t->first < best->first)) best = t;
        }
        if (!best) return;
        append(s,best);
    }
}

/* The selections by a mask come before the operations around them, in the order of the program. */
static Term *next_block(const Select *s, Term *t, unsigned depth) {
    Term *best = NULL;
    if ((is_block_result(t) && !t->issued && t->body) || (t->fills && !t->issued)) return t;
    if (is_leaf(s,t) || t->issued || !depth || is_register(s,t)) return NULL;
    if (t->kind == TERM_GUARD) return t;
    for (unsigned i = 0, from = 0; i < t->count; ++i) {
        unsigned k = term_is_pair(t) ? evaluated(t,i) : i;
        Term *x = next_block(s,t->in[k].of,depth-1);
        if (!x) continue;
        int loose = best && term_is_choice(x) && term_is_choice(best) && !is_block(s,x) && !is_block(s,best); /* values of one operation */
        int first = !best || (!loose && x->place < best->place);
        if (best && x->kind == TERM_GUARD && best->kind == TERM_GUARD && x->in[0].of != best->in[0].of) first = label((Select *)s,t->in[k].of) >= label((Select *)s,t->in[from].of);
        if (first) { best = x; from = k; }
    }
    return best ? best : term_is_choice(t) && !is_tree_root(s,t) && !t->color && !t->alone_at && (t->masked || t->in[0].of->bytes || (t->width == 1 && t->base == BASE_FLOAT && !only_uniforms(t) && !t->target)) ? t : NULL;
}
/* The lookups below t that the source makes in front of a statement. */
static void issue_lookups(Select *s, Term *t, uint32_t body, unsigned depth) {
    if (t->issued || is_register(s,t) || !depth || t->kind == TERM_GUARD) return;
    if (t->kind == TERM_SAMPLE) { if (!t->part && t->place < body) issue_tree(s,t); return; }
    for (unsigned k = 0; k < t->count; ++k) issue_lookups(s,t->in[k].of,body,depth-1);
}
static void issue_blocks(Select *s, Term *t) {
    for (Term *x; (x = next_block(s,t,16)) != NULL && x != t;) {
        if (is_block_result(x) && x->body) issue_lookups(s,t,x->body,16);
        issue_tree(s,x);
    }
}
/* Nothing behind a selection that works in the registers of a variable may read the lanes that it has changed there. */
/* Without predicated operations no value is changed where it lies, so the program is compiled once more that way. */
static void avoid_guards(Select *s, const char *message) {
    if (s->cg->hints.settled || s->cg->hints.unguarded) cg_fail(s->cg,NULL,message);
    s->cg->hints.unguarded = 1;
    cg_retry(s->cg);
}
/* Nothing is read in front of the place where it is computed. */
static void check_sequence(Select *s) {
    for (uint32_t i = 0; i < s->order.count; ++i) {
        const Term *t = s->order.items[i];
        for (unsigned k = 0; k < t->count; ++k) {
            const Term *x = t->in[k].of;
            x = x->viewed ? x->viewed : x->texel ? x->texel : x;
            if (is_register(s,x) || x == t || x->at <= t->at || x->at >= s->order.count || s->order.items[x->at] != x) continue;
            avoid_guards(s,"internal error: a value is read before it is computed");
        }
    }
}
static void check_changed(const Select *s) {
    for (uint32_t i = 0; i < s->order.count && s->jumps && !s->early; ++i) {
        const Term *t = s->order.items[i], *of;
        unsigned lanes = 0;
        if (t->kind != TERM_GUARD || !t->stored || !t->web) continue;
        of = t->web->over ? t->web->over->term : t->web->term;
        if (!of || (of->kind != TERM_INPUT && of->kind != TERM_QUERY) || of->base != t->base) continue;
        for (unsigned k = 2; k < t->count; ++k) lanes |= ((1u<<t->in[k].of->width)-1)<<t->in[k].of->shift;
        if (t->web->over) lanes <<= t->web->apart;
        for (uint32_t j = i+1; j < s->order.count; ++j) {
            const Term *y = s->order.items[j];
            for (unsigned k = 0; k < y->count; ++k) for (unsigned l = 0; l < term_reads(y); ++l)
                if (y->in[k].of == of && y->in[k].lane[l] <= LANE_W && lanes>>y->in[k].lane[l] & 1) cg_fail(s->cg,NULL,"a variable that a block has changed is read again");
        }
    }
}
/* The condition in front of the first block with a lookup for which t is the coordinate. */
static Term *test_before(const Term *t) {
    Term *first = NULL;
    uint32_t ahead = 0; /* one more than the place of the first lookup outside of blocks */
    if (t->base != BASE_FLOAT || term_is_leaf(t) || t->kind == TERM_SAMPLE || t->kind == TERM_GUARD || !t->users.count) return NULL;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *x = t->users.items[i];
        if (x->kind == TERM_DDX || x->kind == TERM_DDY) continue;
        if (x->kind != TERM_SAMPLE) return NULL;
        if (!x->part) { ahead = !ahead || x->place < ahead ? x->place+1 : ahead; continue; }
        while (x && !is_block_result(x)) x = x->target && is_guarded(x) ? x->target : x->users.count ? x->users.items[0] : NULL;
        if (x && !x->issued && (!first || x->place < first->place)) first = (Term *)x;
    }
    if (!first || (ahead && ahead <= first->place) || first->in[0].of->issued || depends_on(first->in[0].of,t)) return NULL;
    return first->in[0].of;
}
/* Whether t is written into a lane of a vector or of the color. */
static int is_inserted(const Term *t) {
    if (t->color || !t->users.count) return 1;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if (y->kind == TERM_PACK || y->color || (y->kind == TERM_JOIN && y->width > 2)) return 1;
    }
    return 0;
}
/* What does not need the first operation on two numbers comes in front of it. */
static void lead_pairs(Select *s) {
    uint32_t first = 0, next;
    if (s->early || !s->p->cg->fragment || s->jumps) return;
    while (first < s->order.count && !is_split(s,s->order.items[first])) ++first;
    if (first == s->order.count) return;
    for (uint32_t i = 0; i < s->order.count; ++i) s->order.items[i]->bound_up = i == first;
    next = first;
    for (uint32_t i = first+1; i < s->order.count; ++i) {
        Term *t = s->order.items[i];
        for (unsigned k = 0; k < t->count && !t->bound_up; ++k) t->bound_up = seen(t->in[k].of)->bound_up;
        if (t->bound_up || t->kind > TERM_EXP || t->kind == TERM_JOIN || t->kind == TERM_COPY || t->kind == TERM_ONE || is_inserted(t)) { t->bound_up = 1; continue; }
        for (uint32_t k = i; k > next; --k) s->order.items[k] = s->order.items[k-1];
        s->order.items[next++] = t;
    }
    for (uint32_t i = 0; i < s->order.count; ++i) s->order.items[i]->at = i;
}
/* Values with one user form trees below the outputs and the shared values. A
 * tree is walked depth first, the operand that needs more registers first.
 * Shared values come as soon as their operands are there, then the outputs. */
static void sequence(Select *s) {
    walk(s,collect_tree);
    for (uint32_t i = 0; i < s->tops.count; ++i) if (s->tops.items[i]->kind == TERM_TEST) take_turn(s,s->tops.items[i],s->tops.items[i]->place+1u);
    if (s->torn && s->alpha->turn) take_turn(s,s->torn,s->alpha->turn);
    s->apart.count = s->singles.count = 0;
    if (s->p->cg->fragment && !s->early && s->tops.count) {
        uint32_t count = 0;
        for (uint32_t i = 0; i < s->tops.count; ++i) note_needs(s,s->tops.items[i],&count);
    }
    if (s->p->cg->fragment && !s->early) walk(s,collect_apart);
    if (!s->p->cg->fragment && !s->early) {
        walk(s,forget_height);
        walk(s,find_steps);
    }
    if (s->apart.count) walk(s,collect_single);
    for (uint32_t i = 0; i < s->apart.count; ++i) take_turn(s,s->apart.items[i],0x40000000u+s->apart.items[i]->place);
    if (s->p->cg->fragment && !s->early) {
        walk(s,forget_height);
        walk(s,find_height);
        walk(s,forget_label);
        s->apartly = 1;
        walk(s,note_solo);
        s->apartly = 0;
        walk(s,forget_label);
    }
    copies_at(s,-1);
    s->beside = NULL;
    for (uint32_t i = 0; i < s->tops.count && s->p->cg->fragment && !s->early; ++i) if (s->tops.items[i]->kind == TERM_PACK) find_beside(s,s->tops.items[i]);
    for (uint32_t next = 0;;) {
        Term *best = NULL;
        for (uint32_t i = 0; i < s->trees.count; ++i) {
            Term *t = s->trees.items[i];
            if (t->issued || copy_place(s,t) || !tree_ready(s,t)) continue;
            if (!best || comes_before(s,t,best)) best = t;
        }
        for (uint32_t i = 0; best && !best->turn && !s->early && s->p->discards && i < s->tops.count; ++i) { /* the alpha is packed right behind the discard */
            Term *pack = s->tops.items[i], *x = pack->count ? pack->in[pack->count-1].of : NULL;
            if (pack->kind != TERM_PACK || !x || !x->color || x->kind != TERM_COPY || x->first != 3) continue;
            x = x->in[0].of;
            if (x->kind == TERM_COPY && x->base == BASE_HALF && x->width == 1 && !x->issued && x->in[0].of->kind != TERM_JOIN && (is_leaf(s,x->in[0].of) || x->in[0].of->kind == TERM_SAMPLE) && !is_tree_root(s,x) && tree_ready(s,x)) issue_tree(s,x);
        }
        while (next < s->apart.count && s->apart.items[next]->issued) ++next;
        if (next < s->apart.count && (!best || best->turn-1u >= s->apart.items[next]->turn)) {
            Term *x = s->apart.items[next], *around = statement_around(x,32);
            if (around && !around->issued) { issue_tree(s,around); continue; }
            issue_singles(s,x);
            issue_tree(s,x);
            continue;
        }
        if (!best) {
            for (uint32_t i = 0; i < s->trees.count; ++i) if (!s->trees.items[i]->issued && !copy_place(s,s->trees.items[i])) cg_fail(s->cg,NULL,"internal error: a value is never computed");
            break;
        }
        Term *around = statement_around(best,32); /* which has this value in a block of its own */
        if (around && !around->issued) { issue_tree(s,around); continue; }
        if (s->p->cg->fragment && !s->early) issue_blocks(s,best);
        for (Term *g = best->target; g && g->kind == TERM_GUARD && g->users.count == 1 && !best->issued; g = NULL) if (g->users.items[0]->fills == g) issue_filled(s,g->users.items[0]);
        if (is_guarded(best) && best->target->in[1].of == best && best->kind == TERM_COPY) { /* the condition stands before the copy of a variable that it does not read */
            Term *test = best->target->in[0].of;
            if (!test->issued && test->in[0].of != best && test->in[1].of != best && !(best->target->jump && best->base == BASE_HALF && depends_on(best->target->in[2].of,best))) issue_tree(s,test);
        }
        Term *test = !best->issued && s->p->cg->fragment && !s->early ? test_before(best) : NULL;
        if (test) { if (term_is_chain(test)) issue_tests(s,test,NULL); else issue_tree(s,test); }
        const Term *tree = is_joined_operand(s,best) ? reading_tree(s,best) : NULL;
        if (!best->issued) issue_tree(s,best);
        if (tree) { /* what reads them waits for the others by now */
            ((Term *)tree)->ready = 1;
            walk(s,forget_label);
        }
    }
    copies_at(s,1);
    lead_pairs(s);
    check_changed(s);
    check_sequence(s);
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
        for (unsigned b = 0; b < 2; ++b) if (in_order(t->in+b,2) && !t->in[b].negative && !(t->in[b].absolute && is_leaf(s,t->in[b].of))) {
            if (in>>b & 1) return 1;
            natural |= is_leaf(s,t->in[b].of) ? 1 : 2;
        }
        return natural ? 0 : !is_leaf(s,t->in[1].of) || in>>1 & 1; /* the second operand is copied */
    }
    for (unsigned b = 0; b < 2; ++b)
        if (in>>b & 1 && !t->in[b].negative && ((is_leaf(s,t->in[b].of) && !has_constant(t->in+b,t->lanes) && !(s->p->cg->fragment && t->lanes == 3 && !is_half(t) && t->in[b].of->users.count > 1 && !is_dot_factor(t->in+b))) || fits(cg_second_swizzles,t->in+b,(1u<<t->lanes)-1))) return 1;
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
        if (t->sparse == 3 && u->lane[l] == LANE_1) { lane[l] = LANE_1; continue; }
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
static int reads_settled(const Term *t, unsigned k);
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
    if (t->kind == TERM_PACK || t->kind == TERM_SAMPLE || term_is_widening(t) || (t->kind == TERM_GUARD && t->in[0].of == x)) return 1; /* a predicate has no register */
    unsigned in = internal_operands(t,x);
    if (is_half(t) && !is_function(t)) { /* floats lie in internal registers */
        for (unsigned k = 0; k < t->count && t->kind != TERM_COPY; ++k) if (!(in>>k & 1) && !holds_half(s,t->in[k].of)) return 0;
        return 1;
    }
    if (!(t->color && t->kind == TERM_COPY) && !is_function(t)) for (unsigned k = 0; k < t->count; ++k) if (!(in>>k & 1) && holds_half(s,t->in[k].of)) return 0;
    if (t->sparse == 4) return 1; /* one lane and a constant */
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
        for (unsigned l = 0; l < user->count && user->holds; ++l) if (user->holds>>l & 1 && user->in[l].of == x) return 0;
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
/* Whether a value in an internal register that other operations read is copied to its output behind the last one of them, and not where several values of one output come together. */
static int is_copied_behind(const Select *s, const Term *t) { return !s->p->cg->fragment && !s->early && t->rooted && !t->direct && t->width > 1 && !t->target && !(t->pack && t->pack->count > 1); }
static int place_roots(Select *s) {
    int changed = 0;
    for (uint32_t i = 0; i < s->order.count; ++i) {
        Term *t = s->order.items[i];
        if (!t->rooted || t->direct || t->whole || !has_parts(t) || is_dotted(s,t) || (t->width > 2 && !readers_allow(s,t,0))) continue;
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
/* The other value of a guarded mad that is computed by halves lies in the uniform registers. */
static int splits_guard(const Select *s, const Term *t) {
    const Term *guard = t->target, *base = guard->in[1].of;
    if (base == t || guard->jump || guard->target || guard->rooted || base->kind != TERM_COPY || guard->width != t->width || !only_uniforms(base)) return 0;
    return readers_allow(s,guard,0);
}
/* A whole mad of three leaves is computed by halves when that frees two copies or more. */
static int approve(Select *s, Term *t) {
    unsigned copies = 0;
    if (t->kind != TERM_MAD || t->width < 3 || t->direct || t->split || t->halved || !is_inside(t)) return 0;
    for (unsigned k = 0; k < 3; ++k) {
        Term *x = t->in[k].of;
        unsigned j = 0, others = k == 2 && t->shares;
        if (k == 1 && s->p->cg->fragment && equal_uses(t->in,t->in+1,t->width)) return 0; /* a square is computed at once */
        if (!is_leaf(s,x) || (!listed(SPLIT_MAD[t->width-3][k],t->in+k,t->width) && !is_lane_beside(t,k))) return 0;
        while (j < k && t->in[j].of != x) ++j;
        if (j < k || t->in[k].unified) continue;
        for (uint32_t i = 0; i < x->users.count; ++i) others += x->users.items[i] != t && (reads_inside(x->users.items[i],x) || (is_guarded(t) && x->users.items[i]->kind == TERM_TEST && x->users.items[i]->guards));
        copies += !others;
    }
    int single = s->p->cg->fragment && is_even(t->in+1,t->width) && is_even(t->in+2,t->width); /* it reads both where they are */
    if (single && (is_uniform(t->in[0].of) || !in_order(t->in,t->width))) return 0;
    if (copies < 2 || (t->width == 4 && !single && !readers_allow(s,t,0)) || (is_guarded(t) && !single && !splits_guard(s,t))) return 0;
    for (unsigned k = 0; k < 3 && is_guarded(t); ++k) if (t->in[k].of == t->target->in[1].of->in[0].of) return 0; /* the other value loads it */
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
/* The texel t and those that stand for several of its lanes, or NULL. */
static const Term *related(const Term *t, unsigned v) {
    const Term *x = t->texel ? t->texel : t;
    return !v ? x : v & (v-1) || t == x->view[v] ? x->view[v] : NULL;
}
/* The lanes that a term stands for which is loaded apart from the rest of its texel. */
static unsigned lanes_of_view(const Term *x) {
    for (unsigned v = 1; v < 16 && x->texel; ++v) if (x->texel->view[v] == x) return lane_total(v);
    return 4;
}
/* Whether x is only read together with other lanes of its texel. */
static int reads_beside(const Term *x) {
    for (uint32_t i = 0; i < x->users.count; ++i) {
        const Term *user = x->users.items[i];
        int beside = 0;
        for (unsigned k = 0; k < user->count && user->kind == TERM_MAD; ++k) beside = beside || (user->in[k].of != x && related(user->in[k].of,0) == related(x,0));
        if (!beside) return 0;
    }
    return 1;
}
static int loads_swizzled(const Term *t, unsigned k);
/* A texel whose lanes only the first source of an operation can select. */
static int is_turned_about(const Select *s, const Term *t) {
    if (!s->p->cg->fragment || t->base != BASE_FLOAT) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *user = t->users.items[i];
        int whole = term_is_pair(user) && !is_half(user) && user->width > 2 && !user->direct && !user->split && !user->sparse;
        for (unsigned k = 0; k < user->count && whole; ++k) if (user->in[k].of == t && loads_swizzled(user,k)) return 1;
    }
    return 0;
}
/* A color takes its last lane from the variable x and computes the others from it in one operation. */
static int gives_last_lane(const Select *s, const Term *x) {
    if (!s->p->cg->fragment || !x->web || !x->web->under || is_half(x)) return 0;
    for (uint32_t i = 0; i < x->users.count; ++i) {
        const Term *join = x->users.items[i];
        if (join->kind == TERM_JOIN && join->width == 4 && (join->rehosted || (join->web && join->web->over == x->web)) && join->in[3].of == x && join->in[3].lane[0] == LANE_W && !is_leaf(s,join->in[0].of) && same_source(join,0) == 7) return 1;
    }
    return 0;
}
/* No operation with a predicate reads the variable beside a constant. */
static int scales_whole(const Term *t) {
    for (uint32_t i = 0; i < t->users.count; ++i) if (is_guarded(t->users.items[i])) for (unsigned k = 0; k < t->users.items[i]->count; ++k) if (t->users.items[i]->in[k].of == t && has_constant(t->users.items[i]->in+k,term_reads(t->users.items[i]))) return 0;
    return 1;
}
/* A varying that is multiplied with the same texel in three lanes and in a single one. */
static int serves_single(const Select *s, const Term *t) {
    const Term *texel, *varying, *first[2] = {NULL,NULL};
    if (!s->p->cg->fragment || s->early || (t->kind != TERM_INPUT && t->kind != TERM_UNIFORM)) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if ((y->width == 1 || y->width == 3) && is_tinted_texel(s,y,&texel,&varying) && varying == t) first[y->width == 3] = texel;
    }
    return first[0] && first[0] == first[1];
}
/* Leaves with fewer uses give up their copies first, among them those that are also copied to an output. */
static unsigned operations(const Select *s, const Term *leaf) {
    unsigned n = 0, copied = 0, second = 0, crossed = 0, counts[8], found = 0;
    const Term *t = leaf, *blocks[8];
    for (unsigned v = 0; v < 16; ++v) if ((t = related(leaf,v)) != NULL && (t == leaf || reads_beside(leaf) || reads_beside(t))) for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *user = t->users.items[i];
        if ((user->kind == TERM_TEST && !(user->guards && scales_whole(t))) || finds_texel(s,user,t)) continue; /* reads the register */
        if (user->kind != TERM_COPY || is_moved(user)) { /* no copy serves two blocks */
            const Term *block = s->jumps ? block_of(user,32) : NULL;
            unsigned b = 0;
            while (b+1 < COUNT(blocks) && b < found && blocks[b] != block) ++b;
            if (b == found) { blocks[b] = block; counts[b] = 0; ++found; }
            counts[b] += operand_count(user,t);
            if (counts[b] > n) n = counts[b];
        }
        else copied |= !is_guarded(user);
        for (unsigned k = 0; k < 2 && user->kind == TERM_MAD && !is_half(user) && user->width > 1; ++k) /* a factor with pairs across two registers */
            for (unsigned l = 0; l+1 < user->width && user->in[k].of == t; l += 2) crossed |= !fits_pair(NATURAL,user->in+k,(const uint8_t[]){(uint8_t)l,(uint8_t)(l+1)},2);
        if (user->kind == TERM_DOT && user->in[is_known(s,user->in[0].of) && !is_known(s,user->in[1].of) ? 0 : 1].of == t) second = 1; /* the operand of a dot product that is internal */
        for (unsigned k = 0; k < 2 && is_filled_mad(user); ++k) { /* the operand with a constant lane is the last one to leave but for literals */
            if (user->in[k].of == t && user->in[k].lane[3] == LANE_1) second = 1;
            if (user->in[k].of == t && t->kind == TERM_LITERAL) ++n;
        }
    }
    t = leaf;
    if (t->web && t->web->under && n > 1) n = 1;
    return 5*(gives_last_lane(s,t) || serves_single(s,t))+32*n+16*second+8*!copied+4*(is_texel(t) && !is_turned_about(s,t))+(t->kind == TERM_SAMPLE || (t->texel ? t->texel : t)->settled)+2*!crossed+is_known(s,t)+5*(s->p->cg->fragment && t->kind == TERM_LITERAL && is_hardware_constant(t->bits[0]));
}
/* A mad of a color that is computed by halves keeps its internal register, unless functions read its lanes from any. */
/* Whether an operation on halves reads this vector of floats, which it can only do from an internal register. */
static int feeds_halves(const Select *s, const Term *t) {
    if (!s->p->cg->fragment || s->early || t->kind != TERM_JOIN || is_half(t) || t->split) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) if (is_half(t->users.items[i]) && (term_is_pair(t->users.items[i]) || t->users.items[i]->kind == TERM_MAD)) return 1;
    return 0;
}
static int stays_inside(const Select *s, const Term *t) {
    if (t->halved && t->target && feeds_halves(s,t->target)) return 1;
    if (!t->halved || t->kind != TERM_MAD || t->split || t->direct) return 0;
    for (uint32_t i = 0; i < t->users.count && !s->p->cg->fragment && !s->early; ++i) if (t->users.items[i]->kind == TERM_DOT) return 1; /* which reads the whole vector */
    if (!s->p->cg->fragment) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *user = t->users.items[i];
        if (user->kind == TERM_FRACTION || (is_wide_map(user) ? !user->split : !legal(s,user,t))) return 1; /* a fraction reads its operand twice */
    }
    return 0;
}
static int outlives(const Term *x, const Term *block) {
    for (uint32_t i = 0; i < x->users.count; ++i) if (x->users.items[i]->at > block->at) return 1;
    return 0;
}
/* Whether one of the values of a selection is a copy of x. */
static int is_block_copy(const Term *t, const Term *x) {
    for (unsigned k = 1; k < 3; ++k) if (t->in[k].of->kind == TERM_COPY && t->in[k].of->target == t && t->in[k].of->in[0].of == x) return 1;
    return 0;
}
/* A number that changes some lanes of an attribute is read where it lies, and the attribute is loaded. */
static int scales_attribute(const Select *s, const Term *t) {
    for (uint32_t i = 0; i < t->users.count && !s->p->cg->fragment && !s->early && t->kind == TERM_UNIFORM; ++i) {
        const Term *y = t->users.items[i];
        for (unsigned k = 0; k < 2 && (y->kind == TERM_MUL || y->kind == TERM_ADD) && y->width == 4 && !y->rooted; ++k) if (y->in[k].of == t && has_constant(y->in+k,4) && !(y->kind == TERM_MUL && y->in[k].lane[2] == LANE_Z) && y->in[1-k].of->kind == TERM_INPUT) return 1;
        for (unsigned k = 0; k < 2 && t->width == 1 && y->kind == TERM_MAD && y->width == 3 && !y->rooted; ++k) if (y->in[k].of == t && y->in[1-k].of->kind == TERM_INPUT && y->in[2].of->kind == TERM_INPUT && t->users.count == 1 && y->in[1-k].of->users.count > 1) return 1;
    }
    return 0;
}
static int gives_up_before(const Select *s, const Term *a, const Term *b) {
    if (scales_attribute(s,a) != scales_attribute(s,b)) return scales_attribute(s,a);
    unsigned x = operations(s,a), y = operations(s,b);
    if (x/32 == y/32 && is_block_result(a) != is_block_result(b)) { /* what blocks have computed is read where it lies beside a uniform, and loaded beside a varying */
        const Term *other = is_block_result(a) ? b : a, *block = is_block_result(a) ? a : b;
        int copied = is_block_copy(block,other);
        if ((is_uniform(other) && !copied) || (other->kind == TERM_INPUT && !is_texel(other) && !copied && s->samples && outlives(other,block))) return is_block_result(a);
        if ((is_uniform(other) || other->kind == TERM_INPUT) && outlives(other,block)) return is_block_result(b);
    }
    return x != y ? x < y : is_texel(a) && is_texel(b) && related(a,0) == related(b,0) && lanes_of_view(a) < lanes_of_view(b);
}
static void sort_leaves(Select *s) {
    for (uint32_t i = 1; i < s->leaves.count; ++i) for (uint32_t j = i; j > 0 && gives_up_before(s,s->leaves.items[j],s->leaves.items[j-1]); --j) {
        Term *x = s->leaves.items[j];
        s->leaves.items[j] = s->leaves.items[j-1];
        s->leaves.items[j-1] = x;
    }
}

static unsigned lanes_before(const Select *s, const Term *join);
static int finds_leaf(const Select *s, const Term *t, const Term *x, Search q) {
    if (is_leaf(s,t)) return t == x;
    if (!enters(visit_of(t),q,0)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (finds_leaf(s,t->in[k].of,x,q)) return 1;
    return 0;
}
static int reads_leaf(const Select *s, const Term *t, const Term *x) { return finds_leaf(s,t,x,new_search(t)); }
/* The row of a sum that takes three lanes of a variable is put together in the copy that the other row has read before. */
static void hold_row(const Select *s, Term *join) {
    const Term *x = join->in[0].of;
    if (join->kind != TERM_JOIN || !is_sum_row(s,join) || x->kind != TERM_INPUT || same_source(join,0) != 7 || !in_order(join->in,1) || join->in[1].lane[0] != LANE_Y || join->in[2].lane[0] != LANE_Z) return;
    for (uint32_t i = 0; i < x->users.count; ++i) {
        const Term *y = x->users.items[i];
        if (y == join) continue;
        if (y->at >= join->at || y->width != 1 || y->users.count != 1 || !is_sum_row(s,y->users.items[0])) return;
    }
    if (x->users.count > 1) join->holds = 7;
}
/* The operations below a vector read the copy of the variable that gives it the other lanes. */
static void hold_lanes(Select *s, Term *join) {
    hold_row(s,join);
    if (!s->p->cg->fragment || s->early || join->kind != TERM_JOIN || join->width < 3 || join->base != BASE_FLOAT || is_half(join) || join->direct || join->split || join->target || join->web || is_color(join)) return;
    Term *part = only_part(s,join);
    unsigned lanes = lanes_before(s,join);
    if (!part || term_is_choice(part) || part->kind == TERM_GUARD) return;
    for (unsigned l = 0; l < join->width; ++l) if (lanes>>l & 1 && !join->in[l].unified && reads_leaf(s,part,join->in[l].of)) join->holds |= (uint8_t)(1u<<l);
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
    v->cost = !x->halved*(1+(!s->p->cg->fragment && !s->early)); /* vertex programs rather load a variable again */
    return 1;
}

/* A color whose other lanes are written over it. */
static int leaves_alpha(const Term *t) {
    for (uint32_t i = 0; i < t->users.count && t->width == 4; ++i) {
        const Term *join = t->users.items[i];
        if (join->kind == TERM_JOIN && join->width == 4 && join->in[3].of == t && join->in[3].lane[0] == LANE_W && !join->in[3].negative && !join->in[3].absolute && join->in[0].of != t) return 1;
    }
    return 0;
}
static int is_read_in_front(const Program *p, const Term *x, uint32_t place);
static int is_lane_read_in_front(const Program *p, const Use *u, uint32_t place);
/* A product of a texel and a varying that leaves its register keeps the order that it had when the texel was loaded for it. */
static void turn_tinted(const Select *s, Term *t) {
    if (!s->p->cg->fragment || s->early || t->kind != TERM_MUL || t->width != 3 || t->base != BASE_FLOAT || is_half(t) || !is_texel(t->in[0].of) || !is_leaf(s,t->in[0].of) || t->in[1].of->kind != TERM_INPUT || t->in[0].negative || t->in[1].negative || t->in[0].absolute || t->in[1].absolute) return;
    Use x = t->in[0];
    t->in[0] = t->in[1];
    t->in[1] = x;
}
/* A single number that all of its readers can take from the unified registers leaves its internal one to the vector t. */
static int can_yield(Select *s, const Term *x) {
    return s->p->cg->fragment && !s->early && !is_leaf(s,x) && x->width == 1 && x->base == BASE_FLOAT && !is_half(x) && !x->target && !x->rooted && !term_is_mask(x) && !term_is_choice(x) && readers_allow(s,x,0);
}
static int yield_number(Select *s, Slot *slot, Term *t, uint32_t p) {
    for (int r = 0; r < 3 && s->p->cg->fragment && !s->early; ++r) {
        Term *x = slot[r].term;
        if (!x || !can_yield(s,x)) continue;
        x->yields = 1;
        slot[r] = (Slot){t,p,0};
        return 1;
    }
    return 0;
}
static int can_lie_outside(const Select *s, const Term *t);
static int is_left_outside(const Select *s, const Term *t);
/* A number for which no register is left beside a color lies outside in the next attempt, that which is needed last. */
static void leave_number(Select *s, const Slot *slot, const Term *x, uint32_t p, int loaded) {
    Hints *h = &s->cg->hints;
    const Term *best = NULL;
    uint32_t last = 0;
    if (!s->p->cg->fragment || s->early || h->settled || h->direct || h->loose || h->outside >= 8) return;
    for (unsigned r = 0; r < 4; ++r) {
        const Term *y = r < 3 ? slot[r].term : x;
        uint32_t next = FAR;
        if (!y || (r == 3 && loaded) || is_leaf(s,y) || y->width > 2 || !can_lie_outside(s,y) || is_left_outside(s,y)) continue;
        for (uint32_t i = 0; i < y->users.count; ++i) if (y->users.items[i]->at >= p+!loaded && y->users.items[i]->at < next) next = y->users.items[i]->at;
        if (next == FAR || (loaded && next == p)) continue;
        if (!best || next > last) { best = y; last = next; }
    }
    if (!best) return;
    h->numbers |= (uint8_t)(1u<<h->outside);
    h->from[h->outside] = 0;
    h->outs[h->outside++] = term_key(best);
    cg_retry(s->cg);
}
/* They do not help when the color leaves all the same. */
static void recall_numbers(Hints *h) {
    unsigned n = 0;
    for (unsigned k = 0; k < h->outside; ++k) {
        if (h->numbers>>k & 1) continue;
        h->outs[n] = h->outs[k];
        h->until[n] = h->until[k];
        h->from[n++] = h->from[k];
    }
    h->outside = (uint8_t)n;
    h->numbers = 0;
}
/* The rows of a vector can be written to unified registers at no cost, and when nothing is needed later than they are, they lie there in the
 * next attempt and are loaded by what reads them. */
static void leave_rows(Select *s, const Slot *slot, uint32_t q, uint32_t p, int loaded, uint32_t last, int reloads) {
    Hints *h = &s->cg->hints;
    const Term *best = NULL;
    if (s->p->cg->fragment || s->early || h->settled || h->single || h->outside >= 8) return;
    for (unsigned r = 0; r < (reloads ? 3u : 6u) && (r < 3 || !best); ++r) { /* the rows of a normal, and those of a position when no variable can be loaded again */
        const Term *y = slot[r%3].term;
        uint32_t next = FAR;
        if ((r < 3 ? !is_rotated(y) : !y || !is_product(y) || y->width != 4) || (loaded && reads_inside(s->order.items[p],y)) || !can_lie_outside(s,y) || is_left_outside(s,y)) continue;
        for (uint32_t i = 0; i < y->users.count; ++i) if (y->users.items[i]->at >= q && y->users.items[i]->at < next) next = y->users.items[i]->at;
        if (next == FAR || next <= last) continue;
        best = y;
        last = next;
    }
    if (!best) return;
    h->from[h->outside] = 0;
    h->outs[h->outside++] = term_key(best);
    cg_retry(s->cg);
}
/* Finds an internal register for x, which is loaded for the operation at p or is its result. */
static int occupy(Select *s, Slot *slot, Term *x, uint32_t p, int loaded, int careful) {
    int chosen = -2;
    uint32_t q = p+!loaded;
    Victim best = {0,0,0,0,0}, v;
    for (unsigned r = 0; r < 3; ++r) if (!slot[r].term) { slot[r] = (Slot){x,p,loaded}; return 1; }
    if (!loaded && x->kind == TERM_JOIN && x->width == 3 && x->in[0].of->kind == TERM_RCP && yield_number(s,slot,x,p)) return 1;
    for (int r = 0; r < 3; ++r) {
        Term *y = slot[r].term;
        int now = loaded && reads_inside(s->order.items[p],y);
        if (loaded && slot[r].loaded && slot[r].since == p) continue;
        if (!examine(s,y,q,now,p,slot[r].since,&v)) continue;
        if (!loaded && v.cost && is_leaf(s,y) && !s->p->cg->fragment && !s->early && reads_inside(s->order.items[p],y)) v.cost = 3; /* the operation itself needs it */
        if (chosen == -2 || v.cost < best.cost || (v.cost == best.cost && v.next > best.next)) { chosen = r; best = v; }
    }
    if (!loaded && examine(s,x,q,0,p,p,&v) && (chosen == -2 || v.cost < best.cost || (v.cost == best.cost && v.next >= best.next))) { chosen = -1; best = v; }
    if (chosen == -2 || best.cost) leave_rows(s,slot,q,p,loaded,chosen == -2 ? 0 : best.next,chosen != -2 && best.cost < 2);
    if (chosen == -2) return 0;
    if (best.cost && !is_leaf(s,chosen < 0 ? x : slot[chosen].term) && leaves_alpha(chosen < 0 ? x : slot[chosen].term)) { /* a variable is rather loaded again than such a color leaves */
        int other = -2;
        Victim least = best;
        for (int r = 0; r < 3; ++r) {
            Term *y = slot[r].term;
            if ((!is_leaf(s,y) && (y->target || y->users.count > 1)) || (!is_leaf(s,y) && leaves_alpha(y)) || (loaded && slot[r].loaded && slot[r].since == p) || !examine(s,y,q,loaded && reads_inside(s->order.items[p],y),p,slot[r].since,&v)) continue;
            if (other == -2 || v.cost < least.cost || (v.cost == least.cost && v.next > least.next)) { other = r; least = v; }
        }
        if (other >= 0) { chosen = other; best = least; }
    }
    if ((best.cost || (chosen >= 0 && s->order.items[p]->kind == TERM_MAD && !loaded)) && yield_number(s,slot,x,p)) return 1;
    Term *y = chosen < 0 ? x : slot[chosen].term;
    if (!loaded && chosen >= 0 && best.cost && can_yield(s,x)) { x->yields = 1; return 1; }
    if (careful && !s->cg->hints.direct && best.cost && !is_leaf(s,y) && leaves_alpha(y)) return 0; /* a single number rather makes room than a color */
    if (best.cost && !is_leaf(s,y) && leaves_alpha(y)) leave_number(s,slot,x,p,loaded);
    if (chosen >= 0 && is_leaf(s,y)) *PUSH(s->cg,s->holds) = (Hold){y,p,loaded ? x : NULL};
    if (!is_leaf(s,y) && !careful && (s->asides || s->cg->hints.numbers) && leaves_alpha(y) && !s->cg->hints.settled && !s->cg->hints.direct) {
        s->cg->hints.direct = 1;
        recall_numbers(&s->cg->hints);
        cg_retry(s->cg);
    }
    if (!is_leaf(s,y)) { move_out(s,y,0); y->split = 1; turn_tinted(s,y); }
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

/* Lanes of functions lie outside when no operand has to be copied for that, but they count as well when registers are given away: a
 * variable that can be read where it lies gives way to them, best one that is needed last. Nothing else does. */
static void admit_map(Select *s, Slot *slot, Term *t, uint32_t p) {
    int found = -1;
    Victim best = {0,0,0,0,0}, v;
    for (int r = 0; r < 3; ++r) if (slot[r].term == t) return;
    for (int r = 0; r < 3; ++r) if (!slot[r].term) { slot[r] = (Slot){t,p,0}; return; }
    if (yield_number(s,slot,t,p)) return;
    for (int r = 0; r < 3; ++r) {
        const Term *x = slot[r].term;
        if (!is_leaf(s,x) || leaves_alpha(x) || !examine(s,x,p+1,0,p,slot[r].since,&v) || !v.free) continue;
        if (found >= 0 && v.next <= best.next && !(v.next == best.next && is_texel(slot[found].term) && !is_texel(x))) continue;
        found = r;
        best = v;
    }
    if (found < 0) return;
    *PUSH(s->cg,s->holds) = (Hold){slot[found].term,p,NULL};
    move_out(s,slot[found].term,p+1);
    slot[found] = (Slot){t,p,0};
}
/* In vertex programs a variable that can be read where it lies gives way to a single number as well, best one that is needed last. */
static void admit_number(Select *s, Slot *slot, uint32_t p) {
    int found = -1;
    Victim best = {0,0,0,0,0}, v;
    for (int r = 0; r < 3; ++r) if (!slot[r].term) return;
    for (int r = 0; r < 3; ++r) {
        const Term *x = slot[r].term;
        if (!is_leaf(s,x) || x->kind != TERM_INPUT || !examine(s,x,p+1,0,p,slot[r].since,&v) || !v.free || (found >= 0 && v.next <= best.next)) continue;
        found = r;
        best = v;
    }
    if (found < 0) return;
    *PUSH(s->cg,s->holds) = (Hold){slot[found].term,p,NULL};
    move_out(s,slot[found].term,p+1);
    slot[found].term = NULL;
}
static int still_read(const Select *s, const Term *x, uint32_t p) {
    if (x->split && is_wide_map(x)) { /* see admit_map */
        for (uint32_t i = 0; i < x->users.count; ++i) if (x->users.items[i]->at > p) return 1;
        return 0;
    }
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
    if (term_is_mask(t) && t->width == 2 && s->early && !is_half(t)) return BANK_NONE;
    if (!term_is_mask(t) || t->width > 1) return bank;
    if (t->bytes || (s->early && t->users.count == 1 && t->users.items[0]->upper)) return BANK_NONE;
    for (uint32_t i = 0; i < t->users.count; ++i) if (is_half(t->users.items[i]) && !is_half(t)) return BANK_INTERNAL; /* it is converted */
    return t->mask_lane > 2 && !is_half(t) ? BANK_INTERNAL : t->mask_lane == 2 && bank == BANK_ANY && !is_half(t) && t->in[0].unified && t->in[1].unified ? BANK_NONE : bank;
}
/* A single lane that only the results of blocks read. */
static int is_block_factor(const Term *t) {
    for (uint32_t i = 0; i < t->users.count; ++i) if (!is_guarded(t->users.items[i]) || !t->users.items[i]->target->jump) return 0;
    return t->users.count > 0;
}
/* The dot product of a vector of halves for an operation on floats: only an internal register takes it as a float. */
static int is_float_dot(const Select *s, const Term *t) {
    if (!s->p->cg->fragment || s->early || t->kind != TERM_DOT || !is_half(t) || t->base != BASE_FLOAT || t->width != 1 || t->secondary) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) if (!is_half(t->users.items[i]) && !is_function(t->users.items[i])) return 1;
    return 0;
}
/* A number that a vector reads whose lanes are computed by parts stays in an internal register. */
static int feeds_torn(const Term *t) {
    for (uint32_t i = 0; i < t->users.count; ++i) if (t->users.items[i]->torn == 1) return 1;
    return 0;
}
static int is_number_added(const Term *y, const Term *t) { return y->in[2].of != t && y->in[2].of->width == 1 && y->width == 3 && !term_is_leaf(y->in[2].of) && !y->in[2].of->secondary; }
/* A number by which a vector is scaled before it is added to one whose lanes are computed by parts is read wherever it lies. */
static int scales_beside_torn(const Term *t) {
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if (y->kind != TERM_MAD || !y->rooted || !((y->in[0].of->torn == 1) || (y->in[1].of->torn == 1) || (y->in[2].of->torn == 1) || (y->in[2].of->torn == 5) || is_number_added(y,t))) return 0;
    }
    return t->users.count > 0 && t->width == 1 && t->base == BASE_FLOAT && (term_is_pair(t) || t->kind == TERM_MAD) && !t->rooted && !t->target && !t->secondary;
}
static int is_free(const Select *s, const Term *t) { return t->bytes || (!s->p->cg->fragment && scales_beside_torn(t)) || (t->width == 1 && !feeds_torn(t) && !is_float_dot(s,t) && !(t->at && term_is_pair(t) && spread_width(t) > 2 && !is_block_factor(t) && !t->yields) && !t->rooted && !t->target && !is_leaf(s,t) && readers_allow(s,t,0)); }

/* The parts of a join are computed in its register. */
static Term *home(Term *t) { while (t->target) t = t->target; return t; }
/* Its first lane there. */
static unsigned home_lane(const Term *t) {
    unsigned lane = 0;
    for (; t->target; t = t->target) lane += t->shift;
    return lane;
}

/* Internal registers lose their values here. */
static int is_barrier(const Term *t) { return t->kind == TERM_SAMPLE || t->kind == TERM_JUMP || t->kind == TERM_LABEL || (t->kind == TERM_TEST && t->kills); }

/* A single value that nothing gives way to is copied to registers in front of the operation at p, and what reads it later takes it from there. */
static int is_number_pair(const Select *s, const Term *t) { return is_split(s,t) || (s->p->cg->fragment && !s->early && !s->jumps && t->width == 2 && (t->paired == 1 || t->paired == 2) && term_is_pair(t) && t->base == BASE_FLOAT); }
static int put_aside(Select *s, Slot *slot, Term *x, uint32_t p, int loaded) {
    Term *t = s->order.items[p];
    if (!s->p->cg->fragment || s->early) return 0;
    for (unsigned r = 0; r < 3; ++r) {
        Term *y = slot[r].term;
        int good = !is_leaf(s,y) && (y->width == 1 || is_number_pair(s,y)) && !y->target && !y->rooted && y->base == BASE_FLOAT && y->at < p && !(loaded && reads_inside(t,y)), later = 0;
        unsigned lane = LANE_NONE;
        for (uint32_t i = 0; i < y->users.count && good; ++i) {
            const Term *user = y->users.items[i];
            if (user->at <= p) continue;
            later = 1;
            good = legal(s,user,y);
            for (unsigned k = 0; k < user->count; ++k) good = good && !(user->in[k].of == y && user->in[k].copy);
            for (unsigned k = 0; k < user->count && y->width == 2; ++k) for (unsigned l = 0; l < term_reads(user) && user->in[k].of == y; ++l) if (user->in[k].lane[l] <= LANE_W) { /* one of two numbers */
                if (lane == LANE_NONE) lane = user->in[k].lane[l];
                good = good && lane == user->in[k].lane[l];
            }
        }
        for (uint32_t i = y->at; i < p && good; ++i) good = !is_barrier(s->order.items[i]);
        if (!good || !later) continue;
        Use u = plain_use(y);
        memset(u.lane,lane == LANE_NONE ? LANE_X : lane,4);
        Term *z = copy_of(s,&u,2);
        z->in[0].unified = 0;
        z->moves = z->set_aside = 1;
        z->formed = FORMED_FLOAT;
        z->stored = z->split = 1;
        z->web = new_web(s,BANK_NONE,2,z);
        uint32_t kept = 0;
        for (uint32_t i = 0; i < y->users.count; ++i) {
            Term *user = y->users.items[i];
            if (user->at <= p) { y->users.items[kept++] = user; continue; }
            for (unsigned k = 0; k < user->count; ++k) if (user->in[k].of == y) { user->in[k].of = z; user->in[k].unified = 1; }
            add_user(s,z,user);
        }
        y->users.count = kept;
        add_user(s,y,z);
        (void)PUSH(s->cg,s->order);
        memmove(s->order.items+p+1,s->order.items+p,(s->order.count-1-p)*sizeof *s->order.items);
        s->order.items[p] = z;
        for (uint32_t i = p; i < s->order.count; ++i) s->order.items[i]->at = i;
        for (uint32_t i = 0; i < s->holds.count; ++i) s->holds.items[i].at += s->holds.items[i].at >= p;
        slot[r] = (Slot){x,p+1,loaded};
        ++s->asides;
        return 1;
    }
    return 0;
}
static int is_left_outside(const Select *s, const Term *t);
static int can_lie_outside(const Select *s, const Term *t);
/* When that does not help either, the vector that is needed longest lies outside in the next attempt. */
static void leave_vector(Select *s, const Slot *slot, const Term *x, uint32_t p) {
    Hints *h = &s->cg->hints;
    const Term *best = NULL;
    uint32_t last = 0;
    s->failed = 1;
    if (s->early || h->settled || h->outside >= 8) return;
    for (unsigned r = 0; r < 4; ++r) {
        const Term *y = r < 3 ? slot[r].term : x;
        uint32_t end = p;
        if (!y || is_leaf(s,y) || !can_lie_outside(s,y) || is_left_outside(s,y)) continue;
        for (uint32_t i = 0; i < y->users.count; ++i) if (y->users.items[i]->at > end) end = y->users.items[i]->at;
        if (!best || (!h->loose && leaves_alpha(y) != leaves_alpha(best) ? leaves_alpha(best) : end > last)) { best = y; last = end; }
    }
    if (!best) return;
    h->from[h->outside] = 0;
    h->outs[h->outside++] = term_key(best);
    cg_retry(s->cg);
}
static unsigned registers_for(const Select *s, const Term *t, unsigned depth);
/* The last operation of one factor needs a register for a number, for the vector that it adds and for its result beside the alpha. The
 * other factor, which is put together before, waits in unified registers then. */
static void spill_row(Select *s, Term *t) {
    Term *row, *x = number_of_row(s,t,&row), *number = NULL;
    if (!x || x->kind != TERM_MAD || x->width != 3 || !is_leaf(s,x->in[2].of) || x->in[2].of->width < 3 || x->in[2].of->kind == TERM_LITERAL || row->at > x->at || row->stored || row->in[3].negative || row->in[3].absolute) return;
    if (!is_texel(t->in[3].of) && is_leaf(s,t->in[3].of) && x->at-row->at > 3 && registers_for(s,x,12) > 1) return; /* the first two lanes of a varying would stay where they are */
    for (unsigned k = 0; k < 2; ++k) if (!is_leaf(s,x->in[k].of) && x->in[k].of->width == 1 && is_even(x->in+k,3)) number = x->in[k].of;
    if (!number || x->in[0].of == x->in[1].of) return;
    row->stored = row->split = row->spilled = 1;
    row->web = new_web(s,BANK_NONE,4,row);
    row->returns = x->at;
}
/* Whether the vector t is written over the color x, which has its last lane and is not read any more. */
static int keeps_last(const Select *s, const Term *t, const Term *x, uint32_t p) {
    Term *row;
    return number_of_row(s,t,&row) && t->in[3].of == x && row->in[0].of == x && row->at < p;
}
/* Whether both factors of a sum are the number t, which lies in the first lane of the color x then. */
static int shares_register(const Select *s, const Term *t, const Term *x, uint32_t p) {
    const Term *y = t->users.count ? t->users.items[0] : NULL;
    if (t->width != 1 || !y || y->kind != TERM_MAD || y->width != 3 || y->in[0].of != t || y->in[1].of != t) return 0;
    for (uint32_t i = 1; i < t->users.count; ++i) if (t->users.items[i] != y) return 0;
    return y->target && keeps_last(s,y->target,x,p);
}
static int is_squared(const Term *t);
/* The last lane of a divided vector is computed between the others. */
static uint32_t read_at(const Term *user) { return user->torn == 2 && user->at ? user->at-1 : user->at; }
/* How many values lie in internal registers at place p, apart from x: those that are read there or later. The rows of a vector
 * count as one. A variable that was loaded before `start` and is not read until `next`, where x is, leaves its register to the others
 * when it does not have to be loaded again or there are too few registers at the start already (crowded is 1). All variables count when it is -1. */
static unsigned values_alive(const Select *s, const Term *x, uint32_t p, uint32_t start, uint32_t next, int crowded) {
    const Term *seen_here[16];
    unsigned during = 0, behind = 0, n = 0;
    for (uint32_t i = 0; i <= p; ++i) {
        const Term *t = s->order.items[i], *z = t->target ? t->target : t;
        int now = 0, later = t->target && t->target->at > p;
        uint32_t soon = FAR;
        unsigned k = 0;
        int leaves = z->kind == TERM_JOIN && z->split;
        for (unsigned l = 0; l < z->count && leaves; ++l) leaves = is_leaf(s,z->in[l].of);
        if (t->direct || leaves || (t->rooted && !t->users.count) || (z->stored && z != x)) continue;
        for (uint32_t j = 0; j < z->users.count; ++j) { /* a copy to an output follows the last operation that reads the value */
            if (z->users.items[j]->kind == TERM_PACK || z->users.items[j]->kind == TERM_KEEP) continue;
            now |= read_at(z->users.items[j]) == p;
            later |= read_at(z->users.items[j]) > p;
            if (read_at(z->users.items[j]) > p && read_at(z->users.items[j]) < soon) soon = read_at(z->users.items[j]);
        }
        if (z->split && z->at <= p && soon != FAR && soon > next && !is_inside(z)) continue; /* it leaves its register first */
        while (k < n && seen_here[k] != z) ++k;
        if (k < n || (!now && !later)) continue;
        if (n < COUNT(seen_here)) seen_here[n++] = z;
        during += i < p;
        behind += later;
    }
    for (uint32_t i = 0; i < s->leaves.count; ++i) { /* and loaded variables */
        const Term *leaf = s->leaves.items[i];
        int before = 0, now = 0, later = 0, loaded = 0, left = 1, freed = 1;
        if (leaf == x) continue;
        for (uint32_t j = 0; j < leaf->users.count; ++j) if (reads_inside(leaf->users.items[j],leaf)) {
            uint32_t at = read_at(leaf->users.items[j]);
            loaded |= at < start;
            left = left && (at <= start || at >= next);
            freed = freed && (at <= start || legal(s,leaf->users.items[j],leaf));
            before |= at < p;
            now |= at == p;
            later |= at > p;
        }
        if (loaded && left && (crowded > 0 || (freed && !crowded))) continue;
        during += now || (before && later);
        behind += (before || now) && later;
    }
    return during > behind ? during : behind;
}
/* The rows of a vector that lie in unified registers in the end had an internal one until other values needed it, and vectors that are computed
 * meanwhile take another one. */
static void hold_register(Select *s, Term *t) {
    uint32_t last = 0;
    if (t->kind != TERM_JOIN || !t->split || t->gives_way || (t->stored ? (!is_rotated(t) && !is_product(t)) || !is_left_outside(s,t) : is_inside(t) || !lies_beside_vector(t))) return;
    for (uint32_t i = 0; i < t->users.count; ++i) if (t->users.items[i]->kind == TERM_DOT && t->users.items[i]->at > last) last = t->users.items[i]->at;
    for (uint32_t p = t->at; p < last; ++p) if (values_alive(s,t,p,0,FAR,0) > 3) last = p;
    t->gives_way = last+1;
}
/* Variables that were loaded before place p and are not read until `next` give their registers to what is loaded for the operation there. */
static void send_away(Select *s, const Term *own, const Term *by, uint32_t p, uint32_t next) {
    for (uint32_t i = 0; i < s->leaves.count; ++i) {
        Term *x = s->leaves.items[i];
        int loaded = 0, good = x != own && x->kind == TERM_INPUT, freed = 1;
        Term *behind = NULL;
        for (uint32_t k = 0; k < x->users.count; ++k) if (reads_inside(x->users.items[k],x)) {
            Term *y = x->users.items[k];
            loaded |= y->at < p;
            if (y->at < p) continue;
            good = good && y->at >= next;
            freed = freed && legal(s,y,x);
            if (!behind || y->at < behind->at) behind = y;
        }
        if (!good || !loaded || !behind) continue;
        *PUSH(s->cg,s->holds) = (Hold){x,p,by};
        if (freed) { for (uint32_t k = 0; k < x->users.count; ++k) if (x->users.items[k]->at >= p) read_outside(x->users.items[k],x); }
        else for (unsigned k = 0; k < behind->count; ++k) if (behind->in[k].of == x) behind->in[k].cut = 1;
        shape_mads(s);
    }
}
/* A sum with the rows of a product of the position that lie in unified registers reads them there and loads its uniform. The attribute of the
 * product makes room for it, and is loaded again. */
static void read_rows(Select *s, Term *t) {
    for (unsigned k = 0; k < 2 && adds_rows(t) && !t->direct; ++k) {
        Use *row = t->in+k, *u = t->in+1-k;
        if (!row->of->stored || !is_product(row->of) || row->unified || u->of->kind != TERM_UNIFORM || !u->unified) continue;
        u->unified = 0;
        row->unified = 1;
        send_away(s,row->of,u->of,t->at,t->at+1);
        return;
    }
}
/* A difference with an attribute that operations behind it read as well, such as the view vector in front of the position, shares its copy with
 * them only when three registers are enough for everything between them. Otherwise it loads the uniform and reads the attribute where it lies. */
static void drop_attribute(Select *s, Term *t) {
    if (t->kind != TERM_ADD || t->width != 3 || t->direct || t->split || t->base != BASE_FLOAT) return;
    for (unsigned k = 0; k < 2; ++k) {
        Use *a = t->in+k, *u = t->in+1-k;
        uint32_t next = 0;
        int crowded = 0;
        if (a->of->kind != TERM_INPUT || a->unified || u->of->kind != TERM_UNIFORM || !u->unified || u->of->width < 3) continue;
        for (uint32_t i = 0; i < a->of->users.count; ++i) {
            const Term *y = a->of->users.items[i];
            if (y->at < t->at && reads_inside(y,a->of)) return; /* it is there already */
            if (y->at > t->at && reads_inside(y,a->of) && !next) next = y->at;
        }
        int early = values_alive(s,a->of,t->at,t->at,next,0) > 2;
        for (uint32_t p = t->at; p < next && !crowded; ++p) if (values_alive(s,a->of,p,t->at,next,early) > 2) crowded = (int)p+1;
        if (!crowded) return;
        a->unified = 1;
        u->unified = 0;
        if (crowded > (int)t->at+1 && !a->of->ghost) { /* the others choose their registers as if it was loaded */
            if (values_alive(s,a->of,t->at,t->at,next,-1) > 2) send_away(s,a->of,u->of,t->at,next);
            a->of->ghost = t;
            a->of->gives_way = (uint32_t)crowded;
        }
        return;
    }
}
static int is_argument(const Term *t);
/* A sum that changes the first lanes of an attribute reads it where it lies when the other lanes are loaded later. Until all registers are
 * needed the others choose theirs as if the attribute was there. */
static void hold_attribute(Select *s, Term *t) {
    if ((t->kind != TERM_ADD && t->kind != TERM_MAD) || t->width > 2 || t->direct || t->base != BASE_FLOAT || is_argument(t)) return;
    for (unsigned k = 0; k < t->count; ++k) {
        Term *x = t->in[k].of;
        uint32_t next = 0, last = 0;
        if (x->kind != TERM_INPUT || x->width != 4 || !t->in[k].unified || x->ghost) continue;
        for (uint32_t i = 0; i < x->users.count; ++i) {
            const Term *y = x->users.items[i];
            if (y->at < t->at) return;
            if (y->at > t->at && reads_inside(y,x) && (!next || y->at < next)) next = y->at;
        }
        for (last = t->at+1; last < next; ++last) if (values_alive(s,x,last,t->at,next,0) > 2) break;
        if (!next) return;
        x->ghost = t;
        x->gives_way = last+1;
        return;
    }
}
/* The rows of a product of the position lie outside when the sum that reads them would need a third register beside two other vectors. The
 * uniform of the sum is loaded for it. */
static void make_room(Select *s, Slot *slot, Term *t, uint32_t p) {
    unsigned others = 0;
    if (s->p->cg->fragment || s->early || !adds_rows(t) || t->direct || t->users.count < 2) return;
    for (unsigned k = 0; k < 2; ++k) {
        Term *x = t->in[k].of;
        Use *u = t->in+1-k;
        if (x->kind != TERM_JOIN || t->in[k].unified || x->users.count != 1 || u->of->kind != TERM_UNIFORM || !u->unified || u->of->users.count != 1) continue;
        for (unsigned r = 0; r < 3; ++r) others += slot[r].term && slot[r].term != x && slot[r].term->width > 1 && still_read(s,slot[r].term,p);
        if (others < 2) return;
        u->unified = 0;
        move_out(s,x,0);
        x->split = 1;
        for (unsigned r = 0; r < 3; ++r) if (slot[r].term == x) slot[r].term = NULL;
        return;
    }
}
/* A changed vector takes its last lane from the loaded attribute behind the others, so that both need a register at that time. When none is free a
 * uniform number that was loaded leaves, which later operations read where it lies. */
static void keep_for_lane(Select *s, Slot *slot, const Term *t, uint32_t p) {
    const Use *last = t->in+3;
    int held = 0;
    if (s->p->cg->fragment || s->early || s->cg->hints.single || t->kind != TERM_JOIN || t->width != 4 || t->target || last->of->kind != TERM_INPUT || last->unified || last->lane[0] != LANE_W || t->in[0].of == last->of || term_is_leaf(t->in[0].of) || t->in[0].of->target) return;
    for (int r = 0; r < 3; ++r) {
        if (!slot[r].term) return;
        if (slot[r].term == last->of) held = !still_read(s,last->of,p);
        else if (!still_read(s,slot[r].term,p)) return;
    }
    for (int r = 0; r < 3 && held; ++r) {
        Victim v;
        Term *y = slot[r].term;
        if (y->kind != TERM_UNIFORM || y->width != 1 || !examine(s,y,p+1,0,p,slot[r].since,&v) || !v.free) continue;
        *PUSH(s->cg,s->holds) = (Hold){y,p,NULL};
        move_out(s,y,p+1);
        slot[r].term = NULL;
        return;
    }
}
/* Whether t is the argument of a sine or cosine, whose series needs all internal registers. */
static int is_argument(const Term *t) {
    for (unsigned n = 0; n < 3; ++n) {
        if (t->kind == TERM_FRACTION) return n > 0 && t->width == 1;
        if (t->width != 1 || t->users.count != 1 || (t->kind != TERM_MAD && t->kind != TERM_MUL && t->kind != TERM_ADD)) return 0;
        t = t->users.items[0];
    }
    return t->kind == TERM_FRACTION && t->width == 1;
}
static void scan(Select *s) {
    Slot slot[3] = {{NULL,0,0},{NULL,0,0},{NULL,0,0}};
    for (uint32_t p = 0; p < s->order.count; ++p) {
        Term *t = s->order.items[p];
        make_room(s,slot,t,p);
        for (unsigned k = 0; k < t->count && !s->p->cg->fragment && !s->early && is_argument(t); ++k) if (t->in[k].of->kind == TERM_INPUT && !t->in[k].unified && legal(s,t,t->in[k].of)) read_outside(t,t->in[k].of);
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
            if (!released && !occupy(s,slot,x,p,1,1)) {
                if (put_aside(s,slot,x,p,1)) ++p;
                else if (!occupy(s,slot,x,p,1,0)) { leave_vector(s,slot,x,p); return; }
            }
        }
        keep_for_lane(s,slot,t,p);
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
        if (s->p->cg->fragment && !s->early && is_wide_map(t) && !t->rooted && t->split && !is_inside(t)) admit_map(s,slot,t,p);
        if (!s->p->cg->fragment && !s->early && !s->cg->hints.single && t->width == 1 && !t->stored && !t->direct && (t->kind == TERM_DOT || is_function(t)) && is_free(s,t)) admit_number(s,slot,p);
        if (t->stored || t->direct || is_free(s,t) || !is_inside(t) || slot[0].term == t || slot[1].term == t || slot[2].term == t) continue;
        int kept = 0;
        for (unsigned r = 0; r < 3 && !kept; ++r) if (slot[r].term && !is_leaf(s,slot[r].term) && keeps_last(s,t,slot[r].term,p)) { slot[r].term = t; kept = 1; }
        for (unsigned r = 0; r < 3 && !kept; ++r) kept = slot[r].term && !is_leaf(s,slot[r].term) && shares_register(s,t,slot[r].term,p);
        if (kept) continue;
        if (is_squared(t) && slot[0].term && slot[1].term && slot[2].term) { move_out(s,t,0); t->split = 1; continue; }
        if (!occupy(s,slot,t,p,0,1)) {
            if (put_aside(s,slot,t,p,0)) ++p;
            else if (!occupy(s,slot,t,p,0,0)) { leave_vector(s,slot,t,p); return; }
        }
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

/* A vector of three rows, as of the product with a matrix. */
static int holds_rows(const Term *t) {
    for (unsigned l = 0; l < t->width; ++l) if (t->in[l].of->kind != TERM_DOT || t->in[l].of->width != 1) return 0;
    return 1;
}
/* The third lane of a value of three lanes that is computed by halves stays internal, unless a whole operation reads the value. */
static int third_inside(const Term *t) {
    if (t->stored || t->kind == TERM_GUARD || is_guarded(t)) return 0;
    if (t->capped) return t->width == 3 && t->split && !(t->through>>2 & 1);
    if (t->kind == TERM_JOIN) for (uint32_t i = 0; i < t->users.count; ++i) if (term_is_scalar(t->users.items[i]) || is_half(t->users.items[i])) return 0;
    if (t->width != 3 || !t->split || t->rooted || t->half || (t->kind == TERM_JOIN && ((!is_mapped(t) && !(holds_rows(t) && t->split)) || t->in[2].of->target != t))) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *u = t->users.items[i];
        if (u->kind == TERM_DOT && u->lanes > 2) return 0; /* one instruction reads all of them */
        for (unsigned l = 0; l+1 < u->width && u->kind == TERM_JOIN; l += 2) if (u->in[l].of == t && u->in[l+1].of == t && (u->in[l].lane[0] == LANE_Z) != (u->in[l+1].lane[0] == LANE_Z)) return 0; /* and so does a copy of two */
        if (!u->direct && !u->split && !u->halved && u->width > 2) return 0;
        if (!u->color && u->base == BASE_HALF && u->width > 2 && t->base == BASE_FLOAT) return 0; /* one instruction makes halves of all lanes */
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

static int holds_half_dot(const Term *t);
/* The four lanes of an operand. Those that the operation does not have follow from its kind. */
/* The lanes of the reader that takes the first lane for a whole vector, or 0. */
static unsigned repeated_out(const Term *t) {
    for (uint32_t i = 0; i < t->users.count; ++i) for (unsigned k = 0; k < t->users.items[i]->count; ++k)
        if (t->users.items[i]->in[k].of == t && term_reads(t->users.items[i]) > 1 && !t->users.items[i]->in[k].lane[0] && !t->users.items[i]->in[k].lane[1]) return term_reads(t->users.items[i])+(t->users.items[i]->torn == 1);
    return 0;
}
/* A number that a sum of three lanes multiplies by itself. */
static int is_squared(const Term *t) {
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if (y->kind != TERM_MAD || y->width != 3 || y->in[0].of != t || y->in[1].of != t) return 0;
    }
    return t->width == 1 && t->users.count;
}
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
    if (width == 4 || (t->kind == TERM_FRACTION && t->exchanged)) return;
    if (t->kind == TERM_ONE && u->of->kind == TERM_FRACTION && u->of->exchanged) { memset(lane+width,first,4-width); return; }
    if (t->kind == TERM_ONE && (u->negative || u->absolute)) return;
    if (width == 1 && !t->half && term_is_pair(t) && spread_width(t) > 1 && (u->negative || t->kind == TERM_MIN || t->kind == TERM_MAX)) {
        for (unsigned i = 1; i < 4; ++i) lane[i] = (uint8_t)(i < spread_width(t) ? first : plain ? (int)i : LANE_X);
        return;
    }
    if (width == 2 && t->paired && term_is_pair(t) && (!same || (u->moved && t->paired < 3)) && first <= LANE_W && second <= LANE_W) {
        int natural = plain && sum && !u->negative ? 1 : is_float_texel(u) && sum && !u->negative ? 0 : (plain || (u->moved && !same)) && (t->paired == 3 || !repeated_out(t)), upper = first == LANE_Z && second == LANE_W && ((sum && !u->negative) || t->paired == 3);
        lane[2] = (uint8_t)(natural || upper ? LANE_Z : t->paired == 3 ? LANE_X : first);
        lane[3] = (uint8_t)(natural || upper ? LANE_W : t->paired == 3 ? LANE_X : first);
        int turned = first == LANE_Y && second == LANE_X && (t->kind == TERM_MIN || t->kind == TERM_MAX);
        if ((plain || turned) && !natural && t->paired < 3) for (unsigned i = repeated_out(t); i < 4; ++i) if (i > 1) lane[i] = (uint8_t)i; /* the reader has no more lanes */
        if (first == LANE_Y && is_float_texel(u) && sum && !u->negative) { lane[2] = second == LANE_Z ? LANE_W : LANE_X; lane[3] = second == LANE_Z ? LANE_0 : LANE_X; }
        return;
    }
    if (width == 3 && same && term_is_pair(t) && !t->half && (is_spread(u) || t->widened || (t->triple && (t->kind == TERM_MIN || t->kind == TERM_MAX)))) { lane[3] = first == LANE_X ? LANE_W : LANE_0; return; }
    if (width == 2 && u->moved && t->kind == TERM_FRACTION && first == LANE_X) { if (t->paired) { lane[2] = LANE_Z; lane[3] = LANE_W; } return; }
    if (width == 2 && (u->moved || ((term_is_pair(t) || t->kind == TERM_FRACTION) && first == LANE_Y && second == LANE_X && !term_is_leaf(u->of) && !u->of->secondary))) { lane[2] = LANE_Z; lane[3] = LANE_W; return; }
    if (width == 2 && same && t->kind == TERM_ADD && !k && u->negative && u->of->kind == TERM_LITERAL && u->of->width == 1) { lane[2] = lane[3] = LANE_Y; return; }
    if (width == 2 && same && first <= LANE_W && t->widened && (u->negative || t->kind == TERM_MIN || t->kind == TERM_MAX)) {
        lane[2] = first == LANE_X ? LANE_Z : LANE_0;
        lane[3] = first == LANE_X ? LANE_W : LANE_0;
        return;
    }
    if (width == 3 && t->again && u->lane[0] == LANE_1) return;
    if (t->kind == TERM_ONE || (!t->half && (t->kind == TERM_MUL || t->kind == TERM_ADD) && has_constant(u,width))) {
        plain = 1;
        for (unsigned i = 0; i < width; ++i) plain = plain && (u->lane[i] == i || u->lane[i] > LANE_W);
        if (t->kind == TERM_ONE && width == 2 && is_float_texel(u) && (first > LANE_W) != (second > LANE_W) && (first > LANE_W ? second : first) != LANE_X) { /* another lane of a texel is repeated */
            lane[2] = lane[3] = (uint8_t)(first > LANE_W ? second : first);
            return;
        }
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
        if (first == LANE_X && second == LANE_Z && t->secondary && u->of->kind == TERM_UNIFORM) return;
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
        if (y->torn == 2 && t->users.count > 1) continue;
        if (y->kind != TERM_MAD || (y->width != 4 && y->torn != 1) || y->base != t->base) return 0;
        for (unsigned k = 0; k < 3; ++k) for (unsigned l = 0; l < y->width; ++l) if (y->in[k].of == t && y->in[k].lane[l] != LANE_X) return 0;
    }
    return 1;
}
static int is_equal_literal(const Use *u, unsigned width) {
    uint32_t first = 0, next = 0;
    int equal = term_constant(u,0,&first);
    for (unsigned l = 1; l < width; ++l) equal = equal && term_constant(u,l,&next) && next == first;
    return equal;
}
/* A number that is clamped beside an output. */
static int is_beside_output(const Term *t) { return t->abreast && t->kind == TERM_MAX && !t->partner; }
/* An output that is clamped beside a number of its own: the two were one operation on four lanes, the output in the first register pair and the
 * number in the next one. The unwritten lanes still show that. */
static void fill_clamp(const Term *t, const Use *u, Read *r) {
    const Term *other = t->partner;
    r->at = r->natural = 0;
    if (!other) { /* the number */
        r->behind[0] = LANE_W;
        r->behind[1] = r->behind[2] = LANE_X;
        return;
    }
    uint8_t lane = LANE_X;
    for (unsigned k = 0; k < 2; ++k) if (other->in[k].of == u->of) lane = other->in[k].lane[0];
    unsigned n = 0;
    if (t->width == 1) r->behind[n++] = LANE_Y;
    r->behind[n++] = lane;
    r->behind[n++] = LANE_W;
    if (n < 3) r->behind[n] = LANE_X;
}
static void read_operand(Select *s, const Term *t, unsigned k, const Piece *q, unsigned shift, Read *r) {
    const Use *u = t->in+k;
    unsigned constants = 0, scalar = (t->widened && t->widened < 4 && !t->alike) || (!s->p->cg->fragment && !s->early && t->kind == TERM_MAD && (t->rooted || t->triple) && t->width < 4 && is_even(t->in,t->width) && is_even(t->in+1,t->width) && is_even(t->in+2,t->width)) || (t->kind == TERM_COPY && q->count == 1) || (term_reads(t) == 1 && !(t->alike && t->kind == TERM_ADD && s->p->cg->fragment && !s->early) && !is_wide_factor(t) && !(term_is_pair(t) && !t->placed && (spread_width(t) == 4 || (t->narrow && s->p->cg->fragment)))); /* reads literals from the pool */
    uint32_t bits = 0, first = 0;
    int equal = 1;
    if (term_is_choice(t) && t->masked && t->halved && k && u->of->kind == TERM_LITERAL && u->of->base == BASE_FLOAT && !is_half(t) && !is_equal_literal(u,t->width)) { /* every pair is one of its own, unless a slot has them all */
        uint32_t all[4];
        unsigned zero = 1;
        for (unsigned l = 0; l < t->width; ++l) (void)term_constant(u,l,all+l);
        int slot = t->width == 4 ? is_float_slot(all,4,0) : 0;
        for (unsigned i = 0; i < q->count; ++i) { r->value[q->lane[i]+shift] = all[q->lane[i]]; zero = zero && !all[q->lane[i]]; }
        r->used = 1;
        r->web = NULL;
        if (slot) r->slot = (uint8_t)(slot+q->lane[0]/2);
        else if (zero) r->immediate = 1;
        else {
            Term *of = NULL;
            for (uint32_t i = 0; i < s->p->terms.count && q->count == 1 && !of; ++i) { /* one lane is the first one of a pair that is there */
                Term *x = s->p->terms.items[i];
                if (x->kind == TERM_LITERAL && x->base == BASE_FLOAT && x->width == 2 && x->web && x->web->parts && x->bits[0] == all[q->lane[0]]) of = x;
            }
            r->web = leaf_web(s,of ? of : term_constants(s->p,BASE_FLOAT,all+q->lane[0],q->count));
            r->web->even = r->web->parts = 1;
            for (unsigned i = 0; i < q->count; ++i) r->lane[q->lane[i]+shift] = (uint8_t)i;
        }
        return;
    }
    if (((t->ahead || t->nested || t->paired == 2) && term_is_pair(t)) || (t->paired && t->paired < 3 && (is_half(t) || (t->kind == TERM_MAD && k))) || (t->sparse && t->kind == TERM_MAD && q->count == 1)) scalar = 1;
    if (t->kind == TERM_ADD && t->paired == 1 && !is_half(t) && s->p->cg->fragment && !s->early && t->in[!k].negative && !u->negative && u->of->kind == TERM_LITERAL && repeated_out(t) != 4) scalar = 1; /* a vector of four takes the constant of the hardware */
    if (t->kind == TERM_MAD && k == 1 && t->width == 4 && !is_half(t) && u->of->kind == TERM_LITERAL && is_even(t->in,4) && is_even(u,4) && term_stays(s->p,t->product)) scalar = 1; /* the product was one of single lanes */
    for (unsigned i = 0; i < s->cg->hints.joined && term_is_pair(t) && t->width == 1; ++i) scalar |= s->cg->hints.joins[i] == term_key(t);
    if (is_half(t) && u->of->kind == TERM_LITERAL && u->of->base == BASE_HALF) {
        const Use *other = t->in+(k ? 0 : 1);
        r->scalar = (uint8_t)(term_reads(t) == 1 || (t->sparse == 2 && t->split && q->count == 1) || (t->paired && t->paired < 3) || ((t->color || t->secondary) && term_is_pair(t) && other->of->kind != TERM_LITERAL && is_even(other,t->width)));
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
    if (t->aligned & 1) scalar = t->aligned == 3; /* constants of a row are those of the hardware */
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
    if (t->torn == 1) all[3] = is_even(u,3) ? u->lane[0] : LANE_W;
    if (t->paired && t->width == 2 && !k && (t->kind == TERM_MUL || t->kind == TERM_ADD || t->kind == TERM_MAD) && is_float_texel(u) && !u->negative && u->lane[1] == LANE_W && u->lane[0] && u->lane[0] < LANE_W) r->natural = u->lane[0] == LANE_Z ? 1 : 2;
    if (t->widened == 3 && q->count == 3 && t->kind != TERM_MIN && t->kind != TERM_MAX) all[3] = all[0];
    if (t->kind == TERM_ONE && q->count == 2 && !q->lane[0] && !u->negative && all[1] == all[0]+1 && (all[0] == LANE_X || all[0] == LANE_Z)) {
        all[2] = LANE_Z; /* half a register reads as a whole one */
        all[3] = LANE_W;
    } else if (t->kind == TERM_ONE && q->count == 2 && !q->lane[0] && all[0] == all[1] && all[0] <= LANE_W && (all[2] > LANE_W || all[3] > LANE_W)) all[2] = all[3] = all[0];
    int follows = (t->kind == TERM_MIN || t->kind == TERM_MAX) && is_leaf(s,u->of) && !listed(SWAPPED,u,t->width); /* the hidden lanes are those of the operand */
    if (!k && term_is_pair(t) && !follows && !(t->widened == 3 && !s->p->cg->fragment && (t->kind == TERM_MIN || t->kind == TERM_MAX)) && t->width > 2 && q->count == 2 && !q->lane[0] && !u->negative && fits_pair(NATURAL,u,q->lane,2)) {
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
    int third = t->torn == 1 && q->count == 1 && u->of->web && u->of->web->bank == BANK_INTERNAL && !u->unified; /* the third lane of a vector repeats it */
    if (third) memset(all,u->lane[q->lane[0]],sizeof all);
    for (unsigned i = 0, l = q->lane[q->count-1]+1u; i < 3; ++i, ++l) r->behind[i] = t->taken == 2 ? LANE_0 : l < 4 && !u->arranged && !t->taken ? all[l] : LANE_X;
    if (!k && t->width == 1 && term_is_pair(t) && t->users.count == 1 && t->users.items[0]->kind == TERM_JOIN && t->users.items[0]->abreast && t->users.items[0]->in[1].of == t) { /* the second one of two joined numbers */
        if (t->kind == TERM_MUL || t->kind == TERM_ADD) r->before = 3;
        else if (u->lane[0] == LANE_X) {
            r->behind[0] = LANE_Z;
            r->behind[1] = LANE_W;
        }
    }
    if (!s->p->cg->fragment && !s->early && t->width == 4 && q->count == 2 && q->lane[0] == 2 && u->of->secondary && u->of->kind == TERM_JOIN && u->of->width == 2) memset(r->behind,LANE_0,3); /* it is the upper half of a vector */
    int single = q->count == 1;
    if (term_is_pair(t) && t->width > 2 && q->lane[0] == 2 && (!single || k < 2)) for (unsigned i = 0; i <= k; ++i) {
        if (!is_beside_output(t->in[i].of) || (single && i)) continue; /* it was a lane of two, which its reader takes for a half of its own */
        if (i == k) memset(r->behind,LANE_0,3);
        if (i == k && single) r->behind[0] = LANE_Y;
        if (i < k && single) memset(r->behind,u->lane[2],3);
    }
    if (t->width == 1 && t->base == BASE_HALF && !is_half(t) && u->copy && u->copy->moved && r->lane[q->lane[0]+shift] <= LANE_W) /* those of the copy */
        memset(r->behind,r->lane[q->lane[0]+shift],3);
    if (t->kind == TERM_DOT && t->lanes == 3 && has_constant(u,3)) r->behind[0] = LANE_W;
    if (t->direct && t->first & 1 && !s->p->cg->fragment && !s->early && t->kind != TERM_DOT && ((q->count == 1 && !q->lane[0]) || (q->count == 1 && q->lane[0] == 2 && t->width == 3 && term_is_pair(t)) || (q->count == 2 && t->width == 3 && is_even(u,3)))) { /* an output that begins with the second lane of a register pair */
        memset(r->behind,LANE_X,3);
        r->lowest = q->count == 1 && !t->position;
    }
    if (t->direct && t->width == 1 && t->position == 3 && !s->p->cg->fragment && !s->early) r->before = 1;
    if (t->sparse == 4) for (unsigned l = 1; l < 3; ++l) r->gap[l] = (uint8_t)(t->replicated && !(u->lane[0] == LANE_X && u->lane[3] == LANE_1) ? u->lane[0] : l);
    if ((t->sparse || t->merged) && t->kind == TERM_ONE) { /* the lanes that are left out */
        int plain = (t->live & 13) == 9 && u->lane[0] == LANE_X && u->lane[3] == LANE_1 && (!(t->live & 2) || u->lane[1] == LANE_Y); /* xyz1 */
        if (t->merged) {
            plain = u->lane[0] <= LANE_W;
            for (unsigned l = 0; l < 4; ++l) plain = plain && (u->lane[l] == l || u->lane[l] > LANE_W);
        }
        for (unsigned l = 0; l < 4; ++l) if (!(t->live>>l & 1)) r->gap[l] = plain ? (uint8_t)l : t->merged ? (uint8_t)LANE_0 : u->lane[l];
        for (unsigned i = 0, l = q->lane[q->count-1]+1u; l < 4; ++i, ++l) r->behind[i] = t->merged ? plain ? (uint8_t)l : (uint8_t)LANE_0 : u->lane[l];
    }
    if (t->aligned && !k && t->width < 3 && term_is_pair(t) && r->lane[q->lane[q->count-1]+shift] <= LANE_W) { /* the lanes that the other register pair gets */
        int plain = (t->kind == TERM_MUL || t->kind == TERM_ADD) && !u->negative;
        if (t->aligned == 1) {
            memset(r->gap,r->lane[q->lane[0]+shift],q->lane[0]);
            memset(r->behind,LANE_0,3);
            if (is_even(u,t->width) && u->of->width == 1) memset(r->behind,r->lane[q->lane[0]+shift],3);
            else if (q->count == 1 && q->lane[0] && plain) memset(r->behind,r->lane[1+shift],3);
            else if (q->count == 1 && q->lane[0]) memcpy(r->behind,t->beyond[k],2);
            else if (q->count == 1) r->behind[0] = LANE_W;
        } else if (!plain) memset(r->behind,LANE_X,3);
    }
    int upper = shift+(t->target && t->target->target && t->target->kind == TERM_JOIN ? t->target->shift : 0)+(t->target && t->target->sides == 3 ? 2 : 0); /* its lane in the color */
    if (!k && t->width == 1 && term_is_pair(t) && t->target && t->target->web && upper >= 2 && r->lane[shift] <= LANE_W && !r->negative) { /* the varying below it is not read */
        memset(r->behind,LANE_X,3);
        if (upper > 2) r->before = 1;
        else if (t->target->width != 3 || (t->target->users.count && t->target->users.items[0]->kind == TERM_ONE)) r->behind[0] = LANE_W;
    }
    if (t->width == 1 && t->base == BASE_FLOAT && (term_is_pair(t) || t->kind == TERM_FRACTION) && s->p->cg->fragment && !s->early && t->target && t->target->web && r->lane[shift] <= LANE_W && upper < 4 && !holds_half_dot(t->target) &&
        (upper != 2 || t->target->width != 3 || (t->target->users.count && t->target->users.items[0]->kind == TERM_ONE))) r->at = (uint8_t)(upper+1);
    if (!k && t->width == 1 && t->shift == 1 && (t->kind == TERM_MIN || t->kind == TERM_MAX) && t->target && holds_half_dot(t->target) && !u->negative) { r->behind[0] = LANE_Z; r->behind[1] = LANE_W; } /* they keep their places */
    if (t->taken && q->count == 1 && q->lane[0]+upper == 1) r->at = 2;
    if (t->aligned == 4 && !k) { /* a part of a row whose other lanes are known */
        memcpy(r->behind,t->beyond[0],2);
        r->behind[2] = t->beyond[0][0] == LANE_0 && t->width == 1 ? LANE_0 : LANE_X;
        r->at = 0;
        if (constants == q->count) r->filled = 1;
    }
    if (t->aligned == 3 && !k && t->width == 3 && r->lane[q->lane[0]+shift] <= LANE_W) { /* one value for three lanes */
        memset(r->behind,LANE_X,3);
        if (q->count == 1) r->behind[0] = LANE_W;
        else if (u->negative) r->behind[1] = LANE_W;
        r->at = 0;
    }
    if (!k && ((t->target && t->target->opened) || is_squared(t)) && (t->kind == TERM_MIN || t->kind == TERM_MAX) && t->width == 1 && !r->negative) r->natural = 3;
    if (!k && t->width == 1 && term_is_pair(t) && !r->negative && t->target && t->target->kind == TERM_JOIN && t->shift+1u < t->target->width && t->target->in[t->shift+1].of == t) { /* the vector repeats this lane */
        if ((t->kind == TERM_MIN || t->kind == TERM_MAX) && !t->shift && r->lane[0] <= LANE_W && t->target->web) {
            unsigned run = 1;
            while (run < t->target->width && t->target->in[run].of == t) ++run;
            for (unsigned l = 1; l < 4; ++l) r->behind[l-1] = (uint8_t)(l < run ? r->lane[0] : r->lane[0] == LANE_X ? l : LANE_X);
            r->at = r->natural = 0;
        } else r->natural = t->target->opened && t->target->users.items[0]->kind == TERM_MUL ? 0 : 2;
    }
    if (t->color && t->kind == TERM_COPY && u->of->kind == TERM_LITERAL && u->of->base == BASE_HALF) {
        for (unsigned l = 0; l < 4; ++l) r->value[l] = u->of->bits[u->lane[l]];
        r->scalar = 0;
        r->web = is_half_slot(r->value,t->width) ? NULL : leaf_web(s,u->of);
        return;
    }
    if (is_switch(t) && k) { r->web = leaf_web(s,u->of); return; } /* the number comes from the pool */
    if ((t->kind == TERM_TEST || term_is_mask(t)) && u->of->kind == TERM_LITERAL && (u->of->base == BASE_FLOAT || u->of->base == BASE_HALF) && (!bits || (!t->folded && !is_half(t) && bits>>31 == 0 && is_hardware_constant(bits)))) {
        r->web = NULL;
        return;
    }
    if ((term_is_mask(t) || (t->kind == TERM_TEST && t->compared == TEST_ADD)) && !k && u->negative && u->of->kind == TERM_LITERAL && !is_half(t) && is_hardware_constant(bits^0x80000000u)) {
        for (unsigned l = 0; l < 4; ++l) r->value[l] ^= 0x80000000u; /* the comparison has the sign */
        r->web = NULL;
        return;
    }
    if (t->constant) {
        r->web = t->constant == CONSTANT_POOL ? leaf_web(s,u->of) : NULL;
        r->immediate = t->constant == CONSTANT_ZERO;
        r->slot = (uint8_t)(t->slot ? t->slot+q->lane[0]/2 : 0);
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
        int hardware = u->of->kind != TERM_LITERAL || selectors || (equal && !u->of->pooled && !(t->taken && t->secondary) && (!first || (!scalar && (is_half(t) && u->of->base == BASE_HALF ? first == 0x3f800000u || (term_is_choice(t) && t->width == 1) : is_hardware_constant(first))))) || (t->kind == TERM_ONE && t->secondary && !t->half && !t->taken && !u->of->pooled && u->of->width == 1 && is_hardware_constant(u->of->bits[0])) ||
                       (t->kind == TERM_COPY && t->stored && (t->width == 1 || t->upper) && !is_half(t) && cg_constant_lane(first) >= 0);
        if (t->kind == TERM_MAD && t->width == 2 && k < 2 && !is_half(t) && u->of->kind == TERM_LITERAL && !selectors && s->p->cg->fragment && is_leaf(s,t->in[2].of) && t->in[2].of->kind != TERM_LITERAL &&
            t->in[2].lane[0] == LANE_Z && t->in[2].lane[1] == LANE_W && !t->in[2].negative) hardware = 0;
        int alone = !k && t->apart && t->taken && t->kind == TERM_ONE && q->count == 1 && u->of->kind == TERM_LITERAL && cg_constant_lane(first) >= 0; /* one constant of a row that lies in two register pairs */
        if (alone) {
            hardware = r->filled = 1;
            memset(r->behind,LANE_X,3);
            memset(r->lane+shift,LANE_X,q->lane[0]);
        }
        if (hardware && !u->copy) {
            r->web = NULL;
            r->negative = selectors && (t->kind == TERM_ONE || t->taken) && u->negative;
            if (is_half(t) && t->kind == TERM_MAD && t->width == 3 && q->count == 3 && equal && !shift) r->value[3] = first; /* it writes four lanes */
            if (r->negative) for (unsigned i = 0; i < 4; ++i) r->value[i] ^= 0x80000000u; /* the operation takes the sign */
            r->absolute = 0;
            return;
        }
    }
    if (t->abreast && !s->early && !s->p->cg->fragment && u->of->kind != TERM_LITERAL) fill_clamp(t,u,r);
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
    return t->kind == TERM_DOT && t->lanes == 2 && !t->half && !is_leaf(s,t->in[1].of) && !in_order(t->in+1,2) &&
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
    int known = !term_is_choice(t) && (in_mad_tables(t,k) || listed(COPIED[t->width-2][k < 2 ? 0 : 2],u,t->width));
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
    x->web->settled = term_is_choice(t) && in_order(u,4) ? 2 : 1;
    x->web->choice = term_is_choice(t) ? t : NULL;
    for (unsigned l = 0; l < t->width; l += 2) {
        unsigned n = t->width-l < 2 ? 1 : 2;
        const Piece q = {{(uint8_t)l,(uint8_t)(l+1)},n};
        if (!(u->lane[l] & 1) && (n < 2 || u->lane[l+1] == u->lane[l]+1) && x->web->settled < 2) continue; /* there already */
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
    return from == FROM_UNIFORM || from == FROM_CONSTANT || (from == FROM_REGISTERS && !is_leaf(s,x) && x->direct && !x->target && !s->early && !(x->kind == TERM_COPY && is_half(x) && only_uniforms(x)));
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
        for (uint32_t j = 0; j < x->users.count; ++j) if (term_is_pair(x->users.items[j]) || x->users.items[j]->kind == TERM_MAD) pair->shadow = 1; /* as if it lay in an internal register until then */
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
static int is_replicated(const Use *u) { return u->lane[0] <= LANE_W && u->lane[1] == u->lane[0] && u->lane[2] == u->lane[0]; }
static void lanes_of_readers(const Term *t, uint8_t *rest) {
    int known = 0;
    memset(rest,LANE_NONE,4);
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        for (unsigned k = 0; k < y->count; ++k) {
            const Use *u = y->in+k;
            if (u->of != t) continue;
            int good = (term_is_pair(y) || y->kind == TERM_MAD || (y->kind == TERM_COPY && !y->moves)) && (y->width == 4 || (y->width == 3 && t->width == 1 && is_replicated(u)));
            if (t->width == 1) good = good && (y->base == BASE_HALF || (y->kind == TERM_MAD && k < 2 && y->in[1-k].of->base == BASE_HALF)) && !(u->negative && (y->kind == TERM_MUL || !term_is_leaf(y->in[!k].of)));
            uint8_t lane[4];
            memcpy(lane,u->lane,4);
            if (y->width == 3) lane[3] = LANE_NONE;
            if (!good || (known && memcmp(rest,lane,4))) { memset(rest,LANE_NONE,4); return; }
            memcpy(rest,lane,4);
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

/* The same for a mad with a predicate. */
static int guarded_factors(const Select *s, const Term *t, int upper, int exchanged) {
    const Term *a = t->in[0].of, *b = t->in[1].of, *base = t->target->in[1].of, *addend = t->in[2].of;
    const Web *w = t->target->web;
    int single = is_even(t->in+2,t->width), same = t->in[0].negative == t->in[1].negative, texel = (is_leaf(s,a) && is_texel(a)) != (is_leaf(s,b) && is_texel(b));
    if (w && w->over) { /* over the variable that it replaces */
        if (!single || upper || exchanged < 0 || (a != base && b != base)) return exchanged;
        return !same ? 0 : texel ? !exchanged : exchanged;
    }
    if (single && same && texel && upper && exchanged >= 0) return !exchanged;
    if (!single && !same && !texel && !upper && is_leaf(s,addend) && is_texel(addend)) return 1;
    return exchanged;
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
/* A color that the secondary program computes beside the last lane of an attribute. It is copied to the registers of that one. */
static int joins_attribute(const Select *s, const Term *t) {
    const Term *x = t->in[0].of;
    return !s->p->cg->fragment && !s->early && t->kind == TERM_JOIN && t->width == 4 && x->secondary && x->width == 3 && (x->kind == TERM_MUL || x->kind == TERM_ADD || x->kind == TERM_MAD) && t->in[1].of == x && t->in[2].of == x && t->in[3].of->kind == TERM_INPUT && t->in[3].lane[0] == LANE_W;
}
/* Halves of a join that are register pairs, or a register with a constant behind it, are read where they are. */
static void find_through(Select *s, Term *t) {
    if (t->kind != TERM_JOIN || !t->split || t->stored || s->p->cg->fragment || (t->width < 3 && !t->capped)) return; /* a stored one is read like a variable */
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if (t->capped) continue;
        if ((!term_is_pair(y) && y->kind != TERM_MAD) || !(y->direct || y->split) || y->width < 3 || (y->rooted && y->first & 1)) return; /* halves that begin at an odd register do not match */
        for (unsigned k = 0; k < y->count; ++k) if (y->in[k].of == t && (!is_plain(y->in+k,y->width) || y->in[k].negative || y->in[k].absolute)) return;
    }
    for (unsigned l = 0; l < t->width; l += 2) {
        const Use *a = t->in+l, *b = a+1;
        if (!is_leaf(s,a->of) || a->of->kind == TERM_LITERAL || a->negative || a->absolute || a->lane[0] & 1) continue;
        if (joins_attribute(s,t)) continue;
        if (l+1 < t->width && !(b->of == a->of && b->lane[0] == a->lane[0]+1 && !b->negative && !b->absolute) &&
            !(b->of->kind == TERM_LITERAL && !t->pooled && !t->capped && !b->negative && !b->absolute && cg_constant_lane(b->of->bits[b->lane[0]]) >= 0)) continue;
        t->through |= (uint8_t)(3u<<l);
    }
}
static int is_plain_float(const Select *s, const Use *u, unsigned width) { return is_leaf(s,u->of) && !holds_half(s,u->of) && is_plain(u,width) && !u->negative && !u->absolute; }
/* Whether the halves of a stored color exchange their operands. A texel comes behind variables and uniforms, then
   the result is 2: the operation has them in this order. */
/* A texel that the program reads, or some of its lanes. */
static int is_sampled(const Term *t) { return (t->texel ? t->texel : t)->kind == TERM_SAMPLE; }
static const Term *texel_of(const Term *t) {
    if (t && t->texel) t = t->texel;
    return t && is_texel(t) ? t : NULL;
}
static int is_same_texel(const Term *a, const Term *b) { return a == b || (a && b && is_texel(a) && (texel_of(a) == texel_of(b) || (a->web && a->web == b->web))); }
/* The order of the factors in half a multiply-add that a block computes from a texel, 1 when they change places, or -1. */
static int block_factors(const Select *s, const Term *t, int upper) {
    const Use *a = t->in, *b = t->in+1, *c = t->in+2;
    const Term *guard = t->target, *old = texel_of(guard->in[1].of->kind == TERM_COPY ? guard->in[1].of->in[0].of : NULL);
    int among = (old && texel_of(c->of) == old) || c->of->kind == TERM_LITERAL; /* the sum is one with a texel, or with a constant */
    if (is_half(t) || a->negative || b->negative || a->absolute || b->absolute || c->negative || c->absolute || t->base != BASE_FLOAT) return -1;
    for (unsigned k = 0; k < 2; ++k) {
        const Use *u = t->in+k, *v = t->in+!k;
        int first;
        if (!texel_of(u->of) || is_uniform(v->of) || only_uniforms(v->of)) continue;
        if (is_even(u,4)) { /* one lane for all */
            int picked = texel_of(u->of)->picked>>u->lane[0] & 1 && texel_of(v->of) != texel_of(u->of);
            if (is_sampled(u->of) && texel_of(u->of) != old) first = among == picked && !upper ? (int)k : !k;
            else if (texel_of(u->of) == old && old && texel_of(c->of) == old && !texel_of(v->of)) first = upper ? !k : (int)k;
            else continue;
        } else if (is_sampled(u->of) && texel_of(u->of) != old && is_plain(u,4)) {
            if (texel_of(v->of) && texel_of(v->of) == old) first = (int)k;
            else if (v->of->kind != TERM_INPUT) continue;
            else if (guard->in[1].of->kind == TERM_COPY && guard->in[1].of->in[0].of == v->of) continue;
            else first = !among ? (int)k : upper && (c->of->kind != TERM_LITERAL || is_even(v,4)) ? (int)k : !k;
        } else continue;
        (void)s;
        return first;
    }
    return -1;
}
static int turns_texel(const Select *s, const Term *t, int upper) {
    if (s->torn && t == s->alpha) return turns_texel(s,s->torn,1); /* as when it was the last lane of four */
    const Use *a = t->in, *b = t->in+1;
    if (is_guarded(t) && t->target->jump && (t->kind == TERM_MUL || t->kind == TERM_ADD) && t->base == BASE_FLOAT && (t->width != 3 || upper) && !a->negative && !b->negative && !a->absolute && !b->absolute) { /* a texel that the block reads comes in front of an earlier one, unless both lie in upper registers */
        const Term *base = texel_of(t->target->in[1].of->kind == TERM_COPY ? t->target->in[1].of->in[0].of : NULL);
        const Use *old = is_same_texel(a->of,base) ? a : b, *new = old == a ? b : a;
        unsigned lane = upper && t->width > 1 ? 2 : 0;
        if (base && is_same_texel(old->of,base) && is_sampled(new->of) && !is_same_texel(new->of,base) && old->of->base == BASE_FLOAT && new->of->base == BASE_FLOAT && old->lane[lane] <= LANE_W && new->lane[lane] <= LANE_W) return ((old->lane[lane] > LANE_Y && new->lane[lane] > (t->width == 1 ? LANE_X : LANE_Y)) ? old : new) == b ? 1 : t->width == 1 ? 2 : 0;
    }
    if (is_guarded(t) && (t->target->jump || (t->when && t->kind != TERM_MAD))) return !upper && (t->kind == TERM_MUL || t->kind == TERM_ADD) && t->width > 1 && is_texel(a->of) && !holds_half(s,a->of) && !a->negative && !b->negative && b->of->kind == TERM_LITERAL && is_even(b,t->width) && is_hardware_constant(b->of->bits[b->lane[0]]); /* a block keeps their order */
    if (!s->p->cg->fragment || s->early || is_half(t) || (t->width != 4 && !(s->torn && t == s->torn)) || !t->split) return 0;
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
/* A texel times a vector of a variable is added to the variable below the color. */
static int adds_below(const Term *t) {
    const Term *a = t->in[0].of, *b = t->in[1].of, *c = t->in[2].of;
    if (t->kind != TERM_MAD || !t->in[2].unified || t->in[0].negative || t->in[1].negative || c->kind != TERM_INPUT || !c->web || !c->web->under || a == c || b == c) return 0;
    return ((is_texel(a) && b->kind == TERM_INPUT) || (is_texel(b) && a->kind == TERM_INPUT)) && !is_even(t->in,3) && !is_even(t->in+1,3);
}
/* The third lane of a multiply-add with a texel among its factors that stays inside names them the other way round. */
static int turns_third(const Select *s, const Term *t, const Piece *q) {
    unsigned texels = 0;
    if (is_half(t) || t->kind != TERM_MAD || t->width != 3 || !s->p->cg->fragment || s->early || t->direct || t->split || q->count != 1 || q->lane[0] != 2 || t->in[0].negative || t->in[1].negative || adds_below(t)) return 0;
    for (unsigned k = 0; k < 3; ++k) {
        const Term *x = t->in[k].of;
        if (!is_leaf(s,x) || (k < 2 && (is_uniform(x) || x->secondary))) return 0;
        texels += (k < 2 || t->in[2].negative) && is_texel(x);
    }
    return texels > (unsigned)t->in[2].negative;
}
/* A multiply-add of three lanes that reads several texels, or a product or sum of two, names its factors the other way
 * round in the first two lanes. */
static int turns_factors(const Select *s, const Term *t, const Piece *q) {
    unsigned texels = 0;
    if (is_half(t) || t->width != 3 || !s->p->cg->fragment || s->early) return 0;
    if (adds_below(t)) return q->lane[0] || !t->in[2].negative;
    if (q->count != 2 || q->lane[0]) return 0;
    if (t->kind == TERM_MUL || t->kind == TERM_ADD) return is_float_texel(t->in) && is_float_texel(t->in+1) && t->in[0].unified && t->in[1].unified && !t->in[0].negative && !t->in[1].negative;
    if (t->kind != TERM_MAD) return 0;
    for (unsigned k = 0; k < 3; ++k) {
        const Term *x = t->in[k].of;
        if ((!t->halved && !t->in[k].unified && is_leaf(s,x)) || (k < 2 && (is_uniform(x) || x->secondary || x->kind == TERM_LITERAL))) return 0;
        texels += is_texel(x);
    }
    for (unsigned k = 0; k < 2 && texels == 1; ++k) if (is_texel(t->in[k].of)) { /* one texel beside a vector that no other one is added to */
        const Use *c = t->in+2, *other = t->in+!k;
        if (other->of->kind == TERM_INPUT && other->unified && (c->negative ? is_leaf(s,c->of) : (c->of->kind == TERM_INPUT || c->of->kind == TERM_UNIFORM || c->of->kind == TERM_LITERAL) && t->in[0].negative == t->in[1].negative && is_even(c,3) && !is_even(other,3))) return 1;
    }
    return texels > 1 && !equal_uses(t->in,t->in+2,3) && !equal_uses(t->in+1,t->in+2,3);
}
/* A product of a vector with a product that has the first lanes of a variable, of which the color takes the last one: the vector is the
 * first factor. */
static int follows_color(const Select *s, const Term *t) {
    const Term *join = t->target, *x = t->in[0].of;
    if (!s->p->cg->fragment || s->early || t->kind != TERM_MUL || t->width != 3 || is_half(t) || !join || join->kind != TERM_JOIN || join->width != 4 || join->in[0].of != t || !is_leaf(s,join->in[3].of) || join->in[3].lane[0] != LANE_W) return 0;
    for (uint32_t i = 0; i < t->in[1].of->users.count; ++i) if (t->in[1].of->users.items[i] == x) return 0;
    if (x->kind != TERM_MUL || is_leaf(s,x) || !is_leaf(s,t->in[1].of) || t->in[0].negative || t->in[1].negative || is_even(t->in+1,3)) return 0;
    while (x->kind == TERM_MUL && x->width == 3 && !is_leaf(s,x)) {
        if (x->in[0].of == join->in[3].of || x->in[1].of == join->in[3].of) return 1;
        x = is_leaf(s,x->in[0].of) ? x->in[1].of : x->in[0].of;
    }
    return 0;
}
/* The operation for the last lane of an internal vector whose other lanes are computed together. */
static int ends_row(const Term *t) {
    const Term *join = t->users.count == 1 ? t->users.items[0] : NULL;
    return join && join->kind == TERM_JOIN && join->width == 4 && join->in[3].of == t && !join->direct && !join->split && join->in[0].of->width == 3 && same_source(join,0) == 7;
}
/* A single lane of a float texel is the second operand of a product or sum with a hardware constant or with another texel. */
static int turns_single(const Select *s, const Term *t, const Step *x) {
    const Use *a = t->in, *b = t->in+1;
    if (!s->p->cg->fragment || s->early || t->width != 1 || is_half(t) || (t->kind != TERM_MUL && t->kind != TERM_ADD && t->kind != TERM_MAD) || !is_float_texel(a) || a->negative || (b->negative && t->kind != TERM_MAD)) return 0;
    return is_float_texel(b) ? !t->placed || is_guarded(t) || (x->mask == 8 && ends_row(t)) : t->kind == TERM_MAD ? x->mask == 8 && ends_row(t) && b->of->kind == TERM_INPUT && b->unified && !b->absolute : t->kind != TERM_MAD && b->of->kind == TERM_LITERAL && !x->in[1].web;
}
/* Neither factor of a mad with a predicate may be a uniform in the first source. The one that is copied for a half: a constant
 * or a lane of a vector for both of them, a scalar only for the upper one of four lanes, and else the second or the first vector. */
static int is_fixed(const Use *u, unsigned width) { return u->of->kind == TERM_LITERAL && is_even(u,width) && is_hardware_constant(u->of->bits[u->lane[0]]); }
static int copies_constant(const Term *t) { return t->in[0].negative == t->in[1].negative && !is_texel(t->in[2].of); }
static int is_odd(const Select *s, const Use *u);
static unsigned copied_factor(const Select *s, const Term *t, int upper) {
    for (unsigned k = 0; k < 2; ++k) if (is_fixed(t->in+k,t->width)) return upper || copies_constant(t) ? k : !k;
    int one[2] = {is_even(t->in,t->width),is_even(t->in+1,t->width)};
    if (one[0] == one[1]) return !upper || t->width == 3;
    const Term *x = t->in[one[1]].of;
    int alone = x->kind == TERM_UNIFORM && x->width == 1, tested = 0;
    const Term *test = t->target->in[0].of;
    for (unsigned k = 0; k < 2; ++k) tested = tested || test->in[k].of == x;
    if (tested && t->width == 4 && t->in[0].negative == t->in[1].negative && t->in[2].of == t->target->in[1].of) alone = 0; /* the condition has read it */
    if (alone && (t->width == 3 ? s->p->uniform_register[x->leaf] & 1 : !upper)) return !one[1];
    return one[1];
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
    int piece = s->torn && n == 1 && (t == s->torn || t == s->alpha), turn = n == 2 || piece ? turns_texel(s,t,q->lane[0] == 2) : 0;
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
    int factor = -1;
    unsigned copied = 3;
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
        if (is_guarded(t) && t->when && t->split && !whole && !copy[0] && !copy[1] && is_leaf(s,t->in[0].of) && is_leaf(s,t->in[1].of) && is_uniform(t->in[0].of) && is_uniform(t->in[1].of)) {
            factor = (int)copied_factor(s,t,q->lane[0] == 2);
            int one = is_even(t->in+factor,t->width), fixed = is_fixed(t->in+factor,t->width);
            if (fixed) { /* both halves have a constant of their own in one pair, or the upper one an internal one */
                int pair = copies_constant(t);
                copy[factor] = pair && s->factored == t ? s->factor : new_web(s,pair ? BANK_NONE : BANK_INTERNAL,pair ? 2 : 1,NULL);
                Step *y = new_step(s,MOP_OR,NULL);
                y->web = copy[factor];
                y->mask = (uint8_t)(1u<<(pair && q->lane[0] == 2));
                y->in[0].used = y->in[0].immediate = 1;
                y->in[0].value[0] = t->in[factor].of->bits[t->in[factor].lane[0]];
                s->factored = t;
                s->factor = copy[factor];
            } else if (one && s->factored == t) copy[factor] = s->factor;
            else {
                copy[factor] = arranged_pair(s,t,(unsigned)factor,one ? &(Piece){{q->lane[0]},1} : q);
                if (one) { copy[factor]->bank = BANK_INTERNAL; s->factored = t; s->factor = copy[factor]; }
            }
        }
        /* The first source names no output or uniform. */
        if (!s->p->cg->fragment && !s->early && !whole && !copy[0] && !copy[1] && is_far(s,t,0) && is_far(s,t,1) && is_leaf(s,t->in[0].of) != is_leaf(s,t->in[1].of)) {
            /* The uniform is copied beside another lane than the first one, for half a vector beside two lanes that are its first ones, and for the upper half of four. It is not when the program
             * has read it in front of a position mul(p, m) that gives the other lane. */
            unsigned k = is_leaf(s,t->in[0].of); /* the computed value */
            const Use *u = t->in+!k, *c = t->in+k;
            int even = is_even(c,t->width) && t->width > 2;
            int known = t->width == 1 && u->of->kind == TERM_UNIFORM && c->of->kind == TERM_MAD && c->of->width == 4 && c->of->rooted && !c->of->first && (is_uniform(t->in[2].of) && !term_is_leaf(t->in[2].of) ? is_lane_read_in_front(s->p,u,c->of->place) : is_read_in_front(s->p,u->of,c->of->place));
            if (even || known ? 0 : t->width < 3 ? c->lane[0] != LANE_X || (t->width == 2 && u->of->width > 2) : t->width == 4 && q->lane[0] == 2) k = !k;
            if (t->in[k].lane[q->lane[0]] <= LANE_W && t->in[k].of->kind != TERM_LITERAL) {
                int one = n == 2 && is_even(t->in+k,t->width);
                if (even && s->factored == t) copy[k] = s->factor;
                else copy[k] = one ? arranged_pair(s,t,k,&(Piece){{q->lane[0]},1}) : arranged_pair(s,t,k,q);
                if (one) copy[k]->bank = BANK_INTERNAL;
                if (even) { s->factored = t; s->factor = copy[k]; }
                copied = k;
            }
        }
        for (unsigned k = 0; k < 2 && !whole && !copy[0] && !copy[1] && is_far(s,t,0) && is_far(s,t,1); ++k)
            if (!is_leaf(s,t->in[k].of) && t->in[k].lane[q->lane[0]] <= LANE_W) copy[k] = arranged_pair(s,t,k,q);
    } else if (term_is_choice(t)) {
        for (unsigned k = 1; k < 3; ++k) if (!inside[k] && reads_settled(t,k)) {
            const Settled *y = settled_operand(s,t,k);
            if (y->mask>>q->lane[0] & 1) { copy[k] = y->web; settled |= 1u<<k; }
        }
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
    x->sync = (t->kind == TERM_DDX || t->kind == TERM_DDY) && t->target && t->target->kind == TERM_SLOPES;
    x->web = to;
    x->mask = (uint8_t)mask;
    if (t->kind == TERM_COPY && t->moves && !term_is_widening(t)) {
        x->op = (t->moves == 2 && (!is_half(t) || is_factor_copy(t))) || (t->upper && !s->early) ? MOP_OR : MOP_MOVE;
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
        if (to->half) {
            x->to = FORMAT_F16;
            if (to->bank != BANK_INTERNAL && to->words < 2) to->words = 2; /* all four halves */
        }
        if (is_half(t)) x->from = FORMAT_F16;
        if (t->width > 1) { /* in the secondary program for all lanes */
            x->mask = t->width == 2 && to->bank != BANK_INTERNAL && !to->half ? 3 : 15;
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
                if (t->secondary && q->count == 3 && q->lane[2] == LANE_Z) { x->mask = 15; x->in[0].lane[3] = LANE_X; }
                if (holds_half(s,t->in[0].of)) { x->op = is_guarded(t) && t->target->leave ? MOP_PACK : MOP_MOVE; x->from = FORMAT_F16; } /* the first one of two blocks converts it */
                return;
            }
            for (unsigned k = 0; k < 2; ++k) read_operand(s,t,k,t->width == 2 ? &(Piece){{(uint8_t)k},1} : &(Piece){{(uint8_t)(2*k),(uint8_t)(2*k+1)},2},shift,x->in+k);
            return;
        }
        if (!is_function(t)) x->from = FORMAT_F16;
    }
    if (t->kind == TERM_COPY && (t->stored || (is_guarded(t) && !t->in[0].negative && !t->in[0].absolute))) { x->op = t->stored && t->web && t->web->chained && n == 1 ? MOP_OR : !t->stored && t->width == 1 && !(is_guarded(t) && t->target->stored && t->when) && !has_place(t->target) && readers_allow(s,home((Term *)t),0) && !t->constant && !(home_lane(t) && to && to->bank == BANK_INTERNAL) && !(t->in[0].of->kind == TERM_INPUT && t->in[0].lane[0] & 1 && is_whole_color(t->target)) && !(is_guarded(t) && t->target->in[2].of->kind == TERM_COPY && t->in[0].lane[0] & 1) ? MOP_OR : MOP_MOVE; read_operand(s,t,0,q,shift,x->in); return; }
    x->single = t->kind == TERM_ONE || t->kind == TERM_COPY;
    x->apart = t->apart;
    x->turned = x->single && t->in[0].absolute && !t->in[0].negative && !q->lane[0] && (n < 3 || !term_is_leaf(t->in[0].of) || (!in_order(t->in,n) && !has_constant(t->in,n) && listed(cg_second_swizzles,t->in,n)));
    int turned = !s->early || !s->p->cg->fragment || t->width > 1 || !term_is_pair(t) || t->reversed; /* the second operand was completed for the readers */
    if (is_half(t) && n == t->width && turned) lanes_of_readers(t,x->rest);
    else memset(x->rest,LANE_NONE,4);
    if (t->kind == TERM_MAD) x->turned = t->turned && ((n == 2 && q->lane[0] == 2) || t->halved);
    int exchanged = t->kind == TERM_MAD && !is_half(t) && n == 2 && !(is_guarded(t) && t->target->jump) && (t->width != 3 ? t->direct || t->split : s->p->cg->fragment && t->in[0].negative != t->in[1].negative) && (t->in[2].unified || (t->halved && t->width == 3) || (is_guarded(t) && is_even(t->in+2,t->width))) ? exchanges_factors(s,t,q->lane[0] == 2) : -1;
    if (is_guarded(t) && !t->target->jump && t->kind == TERM_MAD && n == 2 && t->split) exchanged = guarded_factors(s,t,q->lane[0] == 2,exchanged);
    if (is_guarded(t) && t->target->jump && t->kind == TERM_MAD && n == 2 && t->width == 4) exchanged = block_factors(s,t,q->lane[0] == 2);
    if (exchanged < 0 && is_guarded(t) && t->target->jump && t->kind == TERM_MAD && n == 2 && !q->lane[0] && is_texel(t->in[0].of) && is_even(t->in,t->width) && !is_leaf(s,t->in[1].of) && t->in[2].of->kind == TERM_LITERAL && !t->in[0].negative && !t->in[1].negative) exchanged = 1; /* one lane of a texel comes behind a computed factor */
    x->detail = term_is_choice(t) ? t->in[0].of->bytes : t->kind != TERM_DOT ? 0 : (mask>>3 & 1 && !t->direct && !t->split) || is_half(t) ? 4 : t->lanes == 2 ? 3 : t->lanes;
    x->padded = (uint8_t)(x->detail > t->lanes ? t->narrow || t->reversed_dot ? 2 : 1 : 0);
    for (unsigned k = 0; k < t->count && k < 3; ++k) {
        read_operand(s,t,k,&lanes,t->kind == TERM_DOT ? 0 : shift,x->in+k);
        if (!k && (capped || (t->kind == TERM_ONE && q->lane[0] == 2 && third_inside(t->in[k].of) && (t->in[k].of->capped || s->early)))) memset(x->in[k].behind,LANE_0,3);
        if (settled>>k & 1) { x->in[k].web = copy[k]; for (unsigned i = 0; i < n; ++i) x->in[k].lane[q->lane[i]+shift] = q->lane[i]; }
        else if (copy[k]) use_pair(x->in+k,copy[k],q,shift);
        if (k == copied) x->in[k].uniform = 0;
        if (k == copied && copy[k] && copy[k]->words == 1) for (unsigned l = 0; l < 4; ++l) if (x->in[k].lane[l] <= LANE_W) x->in[k].lane[l] = LANE_X;
        if (t->kind == TERM_DOT) for (unsigned l = t->lanes; l < x->detail; ++l) x->in[k].lane[l] = LANE_0;
    }
    if (factor >= 0) { /* the copy is the first source */
        Read r = x->in[factor];
        for (unsigned i = 0; i < n && is_even(t->in+factor,t->width); ++i) r.lane[q->lane[i]+shift] = q->lane[0] == 2 && r.web->words == 2 ? LANE_Y : LANE_X;
        x->in[1] = x->in[!factor];
        x->in[0] = r;
        x->arranged = 1;
    }
    if (t->kind == TERM_DOT && copy[1]) { x->in[1].lane[0] = LANE_X; x->in[1].lane[1] = LANE_Y; x->in[1].web = copy[1]; }
    if (exchanged < 0 && s->p->cg->fragment && !s->early && t->kind == TERM_MAD && t->width == 1 && t->base == BASE_FLOAT && !is_half(t) && is_texel(t->in[0].of) && t->in[1].of->kind == TERM_INPUT && !t->in[0].negative && !t->in[1].negative && !t->in[2].negative &&
        is_leaf(s,t->in[2].of) && !is_texel(t->in[2].of) && t->in[2].of->kind != TERM_LITERAL && t->in[2].lane[0] <= LANE_W && t->in[2].lane[0] & 1 && x->in[2].web && x->in[2].web->bank != BANK_INTERNAL) exchanged = 1; /* a texel is the second factor beside an odd lane that is read where it lies */
    if (exchanged < 0 && s->p->cg->fragment && !s->early && t->kind == TERM_MAD && !is_half(t) && n > 2 && n == t->width && t->in[2].unified && t->in[0].negative != t->in[1].negative && !reads_outside(s,t)) exchanged = 1; /* the first factor has the sign, which belongs to the second source here */
    if (exchanged >= 0) {
        x->arranged = 1;
        if (exchanged) { Read r = x->in[0]; x->in[0] = x->in[1]; x->in[1] = r; }
    }
    if (turns_factors(s,t,q) || turns_third(s,t,q)) {
        Read r = x->in[0];
        x->in[0] = x->in[1];
        x->in[1] = r;
        if (r.negative != x->in[0].negative) { x->in[0].negative ^= 1; x->in[1].negative ^= 1; } /* the sign stays */
    }
    if (n == 1 && is_guarded(t) && t->target->jump) turn = turns_texel(s,t,q->lane[0] == 2);
    if (piece) { if (turn == 1) { Read r = x->in[0]; x->in[0] = x->in[1]; x->in[1] = r; } }
    else if (n == 1 && turn == 2) ; /* they keep their order */
    else if (!(n == 1 && turn == 1) && turns_single(s,t,x)) {
        Read r = x->in[0];
        x->in[0] = x->in[1];
        x->in[1] = r;
        if (r.negative != x->in[0].negative) { x->in[0].negative ^= 1; x->in[1].negative ^= 1; }
    } else if (turn == 1 || (n == 1 && turns_product(s,t,q->lane[0],shift))) { Read r = x->in[0]; x->in[0] = x->in[1]; x->in[1] = r; }
    if (is_half(t) && t->kind == TERM_MAD && n == 3 && is_texel(t->in[1].of) && !is_texel(t->in[0].of) && !t->in[1].negative && !is_even(t->in+1,3)) { Read r = x->in[0]; x->in[0] = x->in[1]; x->in[1] = r; }
    if (term_is_choice(t) && is_half(t) && n == 1 && x->mask == 3) for (unsigned k = 0; k < 3; ++k) { /* both lanes of the word get the value */
        x->in[k].lane[1] = (uint8_t)(k || x->in[k].lane[0] > LANE_W ? x->in[k].lane[0] : x->in[k].lane[0]+1);
        x->in[k].value[1] = x->in[k].value[0];
    }
    if (s->early && s->p->cg->fragment && t->kind == TERM_MUL && t->width == 4 && n == 1 && q->lane[0] == 3 && t->in[1].lane[3] == LANE_1 && t->in[0].of->width == 1 && t->in[1].of->width == 1 && is_unsigned(t->in) && is_unsigned(t->in+1)) { Read r = x->in[0]; x->in[0] = x->in[1]; x->in[1] = r; } /* the constant comes first */
    if (s->early && s->p->cg->fragment && t->kind == TERM_MUL && t->width == 4 && n == 1 && q->lane[0] == 3 && !shift) for (unsigned k = 0; k < 2; ++k) { /* the lane that is not written */
        const Use *u = t->in+k;
        Read *r = x->in+(x->in[0].web ? k : 0);
        if (u->of->width != 1 || (u->lane[2] <= LANE_W) == (u->lane[3] <= LANE_W) || (u->lane[2] > LANE_W ? !r->web : r->web != NULL)) continue;
        r->lane[2] = u->lane[2] > LANE_W ? u->lane[2] : k ? LANE_Z : u->lane[2];
    }
    if (s->early && s->p->cg->fragment && t->kind == TERM_MUL && t->width == 4 && n == 1 && !q->lane[0] && !shift && is_leaf(s,t->in[0].of) && t->in[1].of->width == 1 && is_even(t->in+1,4) && t->in[0].lane[0] <= LANE_W && t->in[0].lane[3] > LANE_W && x->in[0].web) x->in[0].behind[2] = t->in[0].lane[0];
    if (x->single) set_constant(x->in+1,mask,0x3f800000u);
    if (t->falling && t->kind == TERM_ONE && n == 2 && !q->lane[0] && t->in[0].lane[0] == LANE_X && t->in[0].lane[1] == LANE_Y) { /* a texel in its place is the second factor of the first half */
        Read r = x->in[0];
        x->in[0] = x->in[1];
        x->in[1] = r;
        x->in[0].lane[0] = x->in[0].lane[1] = LANE_X;
        x->single = 0;
    }
    if (t->kind == TERM_ONE && t->kept) x->arranged = 1;
    if (t->kind == TERM_ONE && t->in[0].of->shares && t->in[0].of->in[2].copy) {
        read_operand(s,t->in[0].of,2,&(Piece){{0,0,0,0},4},0,x->in+1);
        memset(x->in[1].lane,x->in[1].lane[0],4);
        x->single = 0;
        x->arranged = 1;
    }
    if (x->single && t->secondary && t->in[0].of->kind == TERM_LITERAL && !x->in[0].web && n == 2 && x->in[0].value[q->lane[0]] == x->in[0].value[q->lane[1]] && x->in[0].value[q->lane[0]] != 0x3f800000u && !t->taken) x->turned = 1;
    if (!is_half(t) && t->kind == TERM_DOT && t->lanes == 3 && n == 4 && s->p->cg->fragment && !s->early && !t->in[0].unified && !t->in[1].unified && !is_leaf(s,t->in[0].of) && !is_leaf(s,t->in[1].of)) { Read r = x->in[0]; x->in[0] = x->in[1]; x->in[1] = r; } /* of two computed vectors the later one stands first */
    if (is_half(t) && t->kind == TERM_DOT && t->lanes == 3 && (n == 4 || (n == 1 && t->color && t->base != BASE_HALF && !holds_half(s,t->in[0].of) && !holds_half(s,t->in[1].of))) && !t->extended) { Read r = x->in[0]; x->in[0] = x->in[1]; x->in[1] = r; } /* for the whole color */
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
/* A uniform number that is an output which begins in the second register of a pair. */
static int is_odd_number(const Select *s, const Term *t) {
    return !s->p->cg->fragment && !s->early && t->width == 1 && t->direct && t->first & 1 && !t->edge && t->in[0].of->secondary && is_whole_output(s->p,t->first);
}
static void emit_copy(Select *s, const Term *t, const Piece *q, unsigned shift, Web *to, int single) {
    Step *x = new_step(s,(single || (t->gathered == GATHER_TEXELS && t->base == BASE_FLOAT)) && q->count == 1 ? MOP_OR : MOP_MOVE,t);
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
    if (is_odd_number(s,t)) { /* it is copied as a pair as well, register by register. The second one is not known */
        Step *x;
        Piece one = {{0},1};
        emit_copy(s,t,&one,0,t->web,1);
        if (is_followed(s,t)) return;
        x = new_step(s,MOP_OR,t);
        x->web = new_web(s,BANK_OUTPUT,1,t);
        x->web->index = (uint16_t)(t->first+1u);
        x->mask = 1;
        x->edge = x->kept = 1;
        x->in[0].used = 1;
        x->in[0].lane[0] = 0;
        x->in[0].web = new_web(s,BANK_SA,1,t);
        x->in[0].web->index = 0;
        return;
    }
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
    const char *table = is_half(t) ? (t->kind == TERM_MAD ? HALF_MAD[k] : k ? cg_second_swizzles : NULL) : t->kind == TERM_MAD ? ANY : term_is_pair(t) || t->kind == TERM_DOT || (t->kind == TERM_FRACTION && k && t->width > 2 && !t->secondary) ? cg_second_swizzles : NULL;
    if (t->masked && !is_half(t) && k && t->in[k].of->kind == TERM_LITERAL && t->in[k].of->width == 1) return 1;
    if (table == ANY && t->width == 4 && listed("xyz1",t->in+k,4)) return 0;
    if (t->kind == TERM_DOT && t->lanes == 2 && !is_half(t) && (t->in[k].lane[0] || t->in[k].lane[1] != LANE_Y)) return 1;
    return table && t->width+t->lanes > 1 && !fits(table,t->in+k,t->kind == TERM_DOT ? (1u<<t->lanes)-1 : t->live);
}
/* The second operand of a fraction is copied from the first one when both read the same variable. */
static int loads_twice(const Term *t, unsigned k) { return k && t->kind == TERM_FRACTION && t->in[0].of == t->in[1].of && loads_swizzled(t,k); }
enum { LOAD_SWIZZLED, LOAD_VARIABLE, LOAD_TEXEL, LOAD_KNOWN, LOAD_CONSTANT, LOAD_ADDEND, LOAD_TURNS };
/* Swizzled variables are loaded first, then others, then texels, then the constants of the hardware and texels that are added to a product with one. */
static int is_upper_mad(const Term *t) { return t->kind == TERM_MAD && t->color && is_half(t) && t->width == 2 && t->first == 2; }
static unsigned load_turn(const Select *s, const Term *t, unsigned at) {
    const Term *x = t->in[at].of;
    int vector = 0;
    if (at && is_upper_mad(t) && t->in[at].lane[0] != t->in[at].lane[1]) return LOAD_SWIZZLED;
    if (loads_swizzled(t,at) && !loads_twice(t,at) && (is_half(t) || (at == 2 && t->kind == TERM_MAD && !s->p->cg->fragment))) return LOAD_SWIZZLED;
    for (unsigned k = 0; k < 2 && at == 2 && t->kind == TERM_MAD && (x->kind == TERM_SAMPLE || (is_texel(x) && s->p->cg->fragment)); ++k) if (load_turn(s,t,k) == LOAD_CONSTANT) return LOAD_ADDEND;
    if (is_half(t) && t->count == 2) { /* a variable that one of the blocks copies is loaded before their result */
        if (x->jump && is_block_copy(x,t->in[!at].of)) return LOAD_TEXEL;
        if (t->in[!at].of->jump && is_block_copy(t->in[!at].of,x)) return LOAD_SWIZZLED;
    }
    if (x->jump) return LOAD_SWIZZLED;
    if (is_texel(x) || x->stored || (t->masked && x->kind == TERM_LITERAL)) return LOAD_TEXEL;
    if (is_known(s,x) && !(is_half(t) && is_guarded(t) && t->target->jump)) return LOAD_KNOWN; /* a block starts anew */
    for (unsigned k = 0; k < t->count; ++k) for (unsigned l = 1; l < t->width; ++l) vector = vector || t->in[k].lane[l] != t->in[k].lane[0];
    if (t->rooted && t->width == 4 && t->base != BASE_HALF && term_is_pair(t) && s->p->cg->fragment && x->kind == TERM_LITERAL && x->width == 1 && !x->bits[0] && is_leaf(s,t->in[1-at].of) && is_even(t->in+1-at,4) && (!is_texel(t->in[1-at].of) || !t->in[1-at].lane[0])) return LOAD_CONSTANT; /* one lane that all others repeat */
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
        x->phantom_ends = x->gives_way ? x->gives_way-1 : term_is_choice(t) ? t->at : FAR;
        x->phantom = new_web(s,BANK_ANY,4,x);
        x->phantom->phantom = 1;
        Step *y = new_step(s,MOP_MOVE,x);
        y->web = x->phantom;
        y->mask = 7;
        *PUSH(s->cg,s->phantoms) = x;
    }
}
/* The register that the rows of a vector had, see hold_register. */
static void keep_rows(Select *s, Term *x, uint32_t at) {
    if (x->phantom) return;
    x->phantom_ends = x->gives_way-1;
    x->phantom = new_web(s,BANK_ANY,4,x);
    x->phantom->phantom = 1;
    Step *y = new_step(s,MOP_MOVE,x);
    y->web = x->phantom;
    y->mask = 7;
    for (uint32_t i = 0; i < s->phantoms.count; ++i) { /* they take the register of the variable that leaves now */
        Term *z = s->phantoms.items[i];
        if (!is_leaf(s,z) || z->phantom_ends != at) continue;
        y->ends[y->ends[0] != NULL] = z->phantom;
        z->phantom_ends = FAR;
        break;
    }
    *PUSH(s->cg,s->phantoms) = x;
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
/* A vector of halves that is changed in the register of a texel would lie in the copy of that, unless an operation
 * below it has needed another register. */
static void keep_changed(Select *s, Term *t) {
    if (t->sparse != 2 || !t->split || !is_half(t) || t->users.count != 1 || t->phantom) return;
    for (const Term *x = t; x; ) {
        const Term *next = NULL;
        unsigned leaves = 0;
        for (unsigned k = 0; k < x->count; ++k) {
            const Term *y = x->in[k].of;
            if (!is_leaf(s,y)) next = y;
            else if (y->kind != TERM_LITERAL) ++leaves;
            else { /* 0 and 1 are constants of the hardware */
                int c = cg_constant_lane(y->bits[x->in[k].lane[0] <= LANE_W ? x->in[k].lane[0] : 0]);
                leaves += c != LANE_0 && c != LANE_1;
            }
        }
        if (x != t && leaves > 1) return;
        x = next;
    }
    t->phantom_ends = t->users.items[0]->at;
    t->phantom = new_web(s,BANK_ANY,4,t);
    t->phantom->phantom = 1;
    Step *y = new_step(s,MOP_MOVE,t);
    y->web = t->phantom;
    y->mask = 7;
    *PUSH(s->cg,s->phantoms) = t;
}
static void end_phantoms(Select *s, uint32_t at) {
    for (uint32_t i = 0; i < s->phantoms.count && s->out->count; ++i) {
        Step *step = s->out->items+s->out->count-1;
        if (s->phantoms.items[i]->phantom_ends == at) step->ends[step->ends[0] != NULL] = s->phantoms.items[i]->phantom;
    }
}
static int shares_copy(const Select *s, const Term *t, unsigned k);
/* Whether everything else that reads x beside the vector t is a sum of four lanes that has to load it together with constants. */
static int copies_filled(const Term *t, const Term *x) {
    unsigned filled = 0;
    for (uint32_t i = 0; i < x->users.count; ++i) {
        const Term *y = x->users.items[i];
        if (y == t) continue;
        for (unsigned k = 0; k < y->count; ++k) if (y->in[k].of == x) {
            if (y->kind != TERM_MAD || y->width != 4 || y->in[k].unified || !has_constant(y->in+k,4) || !loads_swizzled(y,k)) return 0;
            filled = 1;
        }
    }
    return filled;
}
static void load_copies(Select *s, Term *t) {
    keep_ghost(s,t);
    for (unsigned k = 0; k < t->count && term_is_mask(t); ++k) for (uint32_t i = 0; i < t->in[k].of->users.count && is_leaf(s,t->in[k].of) && !t->in[k].unified; ++i) { /* the comparison that sets the predicate reads the same copy */
        Term *test = t->in[k].of->users.items[i];
        for (unsigned j = 0; j < 2 && test->kind == TERM_TEST && test->at > t->at; ++j) if (test->in[j].of == t->in[k].of && shares_copy(s,test,j)) test->in[j].unified = 0;
    }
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
            y->in[0].web = loads_twice(t,k) && t->in[0].copy ? t->in[0].copy : leaf_web(s,x);
            if (t->masked && x->kind == TERM_LITERAL) {
                unsigned lanes = 0;
                for (unsigned l = 0; l < x->width; ++l) lanes |= x->bits[l] != 0;
                y->in[0].immediate = !lanes;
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
        if (t->kind == TERM_JOIN && s->p->cg->fragment && copies_filled(t,x)) { u->unified = 1; continue; }
        uint32_t begin, end = 0;
        while (next_copy(x,&begin,&end)) {
            if (t->at < x->users.items[begin]->at || t->at > x->users.items[end-1]->at) continue;
            int placed = t->sparse == 3; /* the lanes of a vector lie in their places */
            for (uint32_t i = begin; i < end; ++i) placed = placed || (x->users.items[i]->kind == TERM_JOIN && x->users.items[i]->width > 2 && !x->users.items[i]->gathered);
            Web *w = new_web(s,BANK_INTERNAL,4,x);
            for (uint32_t i = begin; i < end; ++i) {
                Term *user = x->users.items[i];
                if (user->halved) continue;
                for (unsigned j = 0; j < user->count; ++j) {
                    if (user->in[j].of != x || user->in[j].unified || user->in[j].copy || loads_twice(user,j)) continue;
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
            copy.in[0] = (Use){x,{0,1,2,3},0,0,1,0,0,0,NULL,0,0};
            for (unsigned l = 0; l < 4; ++l) if (mask>>l & 1) q.lane[q.count++] = (uint8_t)l;
            Step *y = new_step(s,MOP_MOVE,x);
            if (x->base == BASE_HALF) { y->op = MOP_PACK; y->from = FORMAT_F16; }
            y->web = w;
            y->mask = (uint8_t)mask;
            read_operand(s,&copy,0,&q,0,y->in);
            /* The lanes of a texel are moved to the front, and the constant one lies in the second lane. */
            int one = x->kind == TERM_LITERAL && x->width == 1 && x->bits[0] == 0x3f800000u && !term_is_choice(t) && t->width > 1 && !(t->rooted && term_is_pair(t) && is_even(t->in+1-k,t->width) && t->in[1-k].lane[0] <= LANE_W && is_leaf(s,t->in[1-k].of));
            int upper = k && is_upper_mad(t) && q.count == 2; /* only the first operand of a mad of halves has a free swizzle */
            if (x->kind == TERM_LITERAL && x->width == 3 && mask == 7 && !(x->bits[0] | x->bits[1] | x->bits[2]) && x->base == BASE_FLOAT) y->in[0].slot = 1; /* from (0,0,0,1) */
            if ((is_texel(x) && t->spot[0] == t->spot[1] && !placed) || one || upper) {
                Read r = y->in[0];
                w->moved = 1;
                y->mask = 0;
                for (unsigned i = 0; i < q.count; ++i) {
                    unsigned to = q.count == 1 && t->width == 1 && x->base == BASE_HALF && t->base == BASE_HALF && t->kind != TERM_DOT ? q.lane[0] & 1u : is_texel(x) && !one && !upper ? (unsigned)(q.lane[i]-q.lane[0]) : i+(unsigned)one+2u*(unsigned)upper;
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
/* The copy of a varying or a uniform that is read again behind the statement which replaces it. */
static int copies_shared(const Select *s, const Term *t) {
    const Term *of = t->in[0].of, *x = t->target->in[2].of;
    if (t->kind != TERM_COPY || t->width < 3 || !is_leaf(s,of) || is_texel(of) || is_half(t)) return 0;
    for (unsigned k = 0; k < x->count; ++k) if (x->in[k].of == of || x->in[k].of == t) return 0;
    for (uint32_t i = 0; i < of->users.count; ++i) if (of->users.items[i]->at > x->at) return 1;
    return 0;
}
/* Whether a test reads the copy of a variable that the operations behind it need. */
static int shares_copy(const Select *s, const Term *t, unsigned k) {
    const Term *x = t->in[k].of;
    if (!s->p->cg->fragment || !t->guards || x->kind == TERM_LITERAL || x->base != BASE_FLOAT || t->in[k].lane[0] > LANE_W) return 0;
    for (uint32_t i = 0; i < x->users.count; ++i) {
        const Term *user = x->users.items[i];
        uint32_t at = t->at+1;
        if (user->kind == TERM_TEST || user->halved || user->at < at || !reads_inside(user,x)) continue;
        while (at < user->at && !is_barrier(s->order.items[at])) ++at;
        if (at == user->at) return 1;
    }
    return 0;
}
/* The number of guarding tests in front of the end of the order. */
static unsigned tests_before(const Select *s, uint32_t end) {
    unsigned n = 0;
    for (uint32_t i = 0; i < end; ++i) n += s->order.items[i]->kind == TERM_TEST && s->order.items[i]->guards;
    return n;
}
/* A test that loads the varying x does not pass the value that its statement replaces, unless that is a uniform. */
static void learn_order(Select *s, const Term *t, const Term *x) {
    unsigned n = tests_before(s,t->at);
    if (is_uniform(x) || s->cg->hints.settled || n > 31 || s->cg->hints.behind>>n & 1) return;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *guard = t->users.items[i];
        if (guard->kind != TERM_GUARD || !guard->body || guard->in[0].of != t || guard->in[1].of->at < t->at || only_uniforms(guard->in[1].of)) continue;
        s->cg->hints.behind |= 1u<<n;
        cg_retry(s->cg);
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

static int joins_attribute(const Select *s, const Term *t);
/* A copy of a single lane between even registers moves an integer. */
static int is_integer_copy(const Select *s, const Term *join, const Use *u, unsigned l) {
    const Term *x = u->of;
    int pair = s->p->cg->fragment && join->width == 2 && !join->rooted;
    if (join->sides || join->integers) return join->integers>>l & 1;
    if (join->gathered == GATHER_TEXELS) return 0; /* one instruction packs both */
    if (l == 3 && join->width == 4 && s->p->cg->fragment && !s->early && x->kind == TERM_UNIFORM && x->base == BASE_FLOAT && x->width == 4 && u->lane[0] == LANE_W && !u->negative && !u->absolute && same_source(join,0) == 7 && !is_leaf(s,join->in[0].of)) return 1; /* the last lane of a uniform goes to its own place */
    if (l & 1 || !is_leaf(s,x) || (x->kind == TERM_LITERAL && !join->rooted && !pair) || u->negative || u->absolute || u->lane[0] > LANE_W || u->lane[0] & 1) return 0;
    if (!s->p->cg->fragment) return 1; /* attributes begin at even registers */
    if (x->kind == TERM_INPUT || x->kind == TERM_QUERY) return pair || join->stored || !(x->web->index & 1);
    return join->width == 2;
}
/* Whether lanes l and l+1 of a vector are single lanes of two registers, which one copy reads at once. */
static int moves_twin(const Select *s, const Term *t, unsigned l) {
    unsigned groups = 0;
    if (t->kind != TERM_JOIN || t->width < 2 || l & 1 || l+1 >= t->width || t->base != BASE_FLOAT || is_half(t) || t->gathered) return 0;
    for (unsigned k = l; k < l+2; ++k) {
        const Use *u = t->in+k;
        if (!is_leaf(s,u->of) || !u->unified || u->negative || u->absolute || u->of->kind == TERM_LITERAL || holds_half(s,u->of) || lane_total(same_source(t,k)) != 1) return 0;
    }
    for (unsigned k = 0, seen = 0; k < t->width; ++k) if (!(seen>>k & 1)) { seen |= same_source(t,k); ++groups; }
    return groups < 4;
}
/* The same in a vertex program, for any lanes of an attribute that one operation changes. */
static Term *changed_part(const Term *join, unsigned *first) {
    for (unsigned l = 0; l < join->width; ++l) if (!term_is_leaf(join->in[l].of)) { *first = l; return join->in[l].of; }
    return NULL;
}
static unsigned kept_lanes(const Term *join) {
    unsigned lanes = 0;
    for (unsigned l = 0; l < join->width; ++l) lanes |= (unsigned)term_is_leaf(join->in[l].of)<<l;
    return lanes;
}
/* Writes the lanes of a value that is put together, except for those which are computed there. */
static void emit_lanes(Select *s, Term *t, unsigned lanes) {
    unsigned modified_lanes = 0;
    for (unsigned l = 0; s->early && t->secondary && l < t->width; ++l) if (lanes>>l & 1 && t->in[l].of->target != t && (t->in[l].negative || t->in[l].absolute)) modified_lanes |= 1u<<l;
    if (modified_lanes && modified_lanes != lanes && t->web->bank != BANK_INTERNAL) { /* lanes with a sign come before the copies */
        emit_lanes(s,t,modified_lanes);
        lanes &= ~modified_lanes;
    }
    int color = s->p->cg->fragment && !s->early, inside = t->web->bank == BANK_INTERNAL, row = s->p->cg->fragment && s->early && !inside;
    if (t->loads && inside && s->p->cg->fragment && lanes & 8 && !(t->web->done & 8)) { /* the whole row, over which the operation on three lanes writes */
        Use *u = t->in[0].of->in+t->loads-1;
        Term *copy = NEW(s->cg,Term);
        Piece q = {{0,1,2,3},4};
        copy->kind = TERM_COPY;
        copy->width = 4;
        copy->count = 1;
        copy->live = 15;
        copy->in[0] = plain_use(u->of);
        copy->in[0].unified = 1;
        emit_copy(s,copy,&q,0,t->web,0);
        s->out->items[s->out->count-1].edge = 0;
        t->web->done |= 8;
        u->copy = t->in[3].copy = t->web;
        u->unified = 0;
    }
    if (t->loads && inside && !s->p->cg->fragment && !(t->web->done & kept_lanes(t))) {
        unsigned first = 0, kept = kept_lanes(t);
        Term *part = changed_part(t,&first);
        const Term *of = NULL;
        for (unsigned l = 0; l < t->width; ++l) if (kept>>l & 1) of = t->in[l].of;
        Term *copy = NEW(s->cg,Term);
        Piece q = {{0},0};
        unsigned read = kept;
        for (unsigned k = 0; k < part->count; ++k) for (unsigned l = 0; l < part->width && part->in[k].of == of; ++l) read |= 1u<<part->in[k].lane[l];
        for (unsigned l = 0; l < t->width; ++l) if (read>>l & 1) q.lane[q.count++] = (uint8_t)l;
        copy->kind = TERM_COPY;
        copy->width = t->width;
        copy->count = 1;
        copy->live = (uint8_t)read;
        copy->in[0] = plain_use((Term *)of);
        copy->in[0].unified = 1;
        emit_copy(s,copy,&q,0,t->web,0);
        s->out->items[s->out->count-1].edge = 0;
        t->web->done |= (uint8_t)kept;
        for (unsigned k = 0; k < part->count; ++k) if (part->in[k].of == of) { part->in[k].copy = t->web; part->in[k].unified = 0; }
        for (unsigned l = 0; l < t->width; ++l) if (kept>>l & 1) t->in[l].copy = t->web;
    }
    for (unsigned l = 0; l < t->width; ++l) {
        const Use *u = t->in+l;
        if (!(lanes>>l & 1) || u->of->target == t || (t->web->covered|t->web->done|t->through)>>l & 1) continue;
        unsigned group = color || inside || row || joins_attribute(s,t) ? same_source(t,l) & (inside ? 15u : l < 2 ? 3u : 12u) : 1u<<l;
        int modified = u->negative || u->absolute;
        Term *copy = NEW(s->cg,Term); /* the steps name it */
        Piece q = {{0},0};
        copy->kind = modified ? TERM_ONE : TERM_COPY;
        copy->count = 1;
        copy->in[0] = *u;
        if (t->gathered && is_half(t)) { copy->base = BASE_HALF; copy->half = copy->formed = 1; }
        copy->taken = copy->secondary = t->secondary && t->taken;
        copy->stored = (t->gathered == 2 || t->sides == 4) && u->of->kind == TERM_LITERAL && cg_constant_lane(u->of->bits[u->lane[0]]) >= 0;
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
            if (modified) {
                emit_piece(s,copy,&q,l,t->web);
                Step *z = s->out->items+s->out->count-1;
                if (s->early && s->p->cg->fragment && l == 1 && !inside && u->negative && u->of->kind == TERM_UNIFORM && z->in[0].web) { /* the lane below it is not read */
                    if (u->of->width == 1) z->in[0].lane[0] = z->in[0].lane[1];
                    else z->in[0].gap[0] = LANE_0;
                }
                continue;
            }
            emit_copy(s,copy,&q,l,t->web,0);
            Step *x = s->out->items+s->out->count-1;
            x->edge = 0;
            if (copy->half) x->to = x->from = FORMAT_F16;
            if (joins_attribute(s,t)) continue;
            if (row && !(l & 1) && u->of->kind == TERM_UNIFORM && !(u->lane[0] & 1) && !(l && t->width == 3)) x->op = MOP_OR;
            if (!s->p->cg->fragment && l == 3 && is_gapped(t) && !inside && x->in[0].web && x->in[0].web->bank != BANK_INTERNAL) { x->op = MOP_OR; continue; }
            if (color && inside && moves_twin(s,t,l) && lanes>>(l+1) & 1 && !((t->web->covered|t->web->done)>>(l+1) & 1)) {
                Read r = {0};
                memset(r.lane,LANE_NONE,4);
                Term *next = NEW(s->cg,Term);
                *next = *copy;
                next->in[0] = u[1];
                read_operand(s,next,0,&q,l+1,&r);
                x->op = MOP_PACK;
                x->twin = 1;
                x->mask |= (uint8_t)(2u<<l);
                x->in[1] = r;
                t->web->done |= (uint8_t)(2u<<l);
                continue;
            }
            if (t->sides == 4 && !(l & 1) && l+1 < t->width && u->of->kind == TERM_LITERAL && u[1].of->kind == TERM_LITERAL) { /* two constants */
                uint32_t bits[2] = {literal_lane(u),literal_lane(u+1)};
                unsigned slot;
                uint8_t lane[2];
                if (cg_constant_pair(bits,&slot,lane) == 2) x->op = MOP_PACK;
                x->mask |= (uint8_t)(2u<<l);
                x->in[0].lane[l+1] = (uint8_t)(l+1);
                x->in[0].value[l+1] = bits[1];
                t->web->done |= (uint8_t)(2u<<l);
                continue;
            }
            if (inside ? color || (l+1 < t->width && lane_total(same_source(t,l+1)) > 1) : !color && (t->sides || !(t->direct && t->width == 2)) && !(t->split && !s->p->cg->fragment)) continue;
            const Use *v = u+1;
            int behind = t->behind && l+2 == t->width;
            if (behind && t->behind == 3) { x->op = MOP_OR; continue; }
            if (color && !t->sides && !behind && !(l & 1) && l+1 < t->width && !((t->web->covered|t->web->done)>>(l+1) & 1) && word_of(u) >= 0 && word_of(v) >= 0 && word_of(u)/2 == word_of(v)/2 && (u->of == v->of || word_of(v) > word_of(u))) { /* both lanes lie in one register pair */
                x->mask |= (uint8_t)(2u<<l);
                x->in[0].lane[l+1] = (uint8_t)(x->in[0].lane[l]+word_of(v)-word_of(u));
                if (v->of != u->of) {
                    x->in[0].beside = leaf_web(s,v->of);
                    x->in[0].beside_lane = v->lane[0];
                }
                t->web->done |= (uint8_t)(2u<<l);
                continue;
            }
            if (!inside && !behind && is_integer_copy(s,t,u,l)) {
                x->op = MOP_OR;
                if (x->in[0].web && x->in[0].web->bank == BANK_INTERNAL) { x->in[0].web = leaf_web(s,u->of); x->in[0].lane[l] = u->lane[0]; } /* only whole registers are copied */
                continue;
            }
            if (l & 1 || l+1 >= t->width || t->integers>>(l+1) & 1 || (t->web->covered|t->web->done)>>(l+1) & 1 || !is_leaf(s,v->of) || v->negative || v->absolute || !is_leaf(s,u->of)) continue;
            Read r = {0}; /* one instruction moves two lanes */
            memset(r.lane,LANE_NONE,4);
            copy->in[0] = *v;
            read_operand(s,copy,0,&q,l+1,&r);
            if (!r.web || !x->in[0].web || (r.web->bank == BANK_INTERNAL && r.lane[l+1] > LANE_Y) || (x->in[0].web->bank == BANK_INTERNAL && x->in[0].lane[l] > LANE_Y)) continue; /* it only names the first half */
            x->op = MOP_PACK;
            x->twin = behind && t->behind == 2 ? 2 : 1;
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
    if (t->steep && t->lookup != TEXTURE_GRADIENT) cg_fail(s->cg,NULL,"branches are not supported");
    if (s->diverged && (t->lookup == TEXTURE_PLAIN || t->lookup == TEXTURE_BIAS) && s->out->count && s->out->items[s->out->count-1].op == MOP_LABEL) (void)new_step(s,MOP_NOP,NULL); /* the pixels of a quad meet again */
    Step *x = new_step(s,MOP_SAMPLE,t);
    x->sync = s->diverged && (t->lookup == TEXTURE_PLAIN || t->lookup == TEXTURE_BIAS);
    int explicit_level = s->early && t->lookup == TEXTURE_PLAIN; /* there are no derivatives */
    x->to = t->base == BASE_HALF ? FORMAT_F16 : FORMAT_F32;
    x->detail = explicit_level ? TEXTURE_LEVEL : t->lookup;
    x->dimension = t->lanes-1u;
    x->mask = 15;
    x->web = leaf_web(s,(Term *)t);
    if (!x->web->bank && !x->web->half && x->web->words < 4) x->web->words = 4; /* it writes all lanes */
    else if (x->web->bank == BANK_PA && !x->web->half && x->web->words < 4) cg_fail(s->cg,NULL,"internal error: a texel does not fit into a variable");
    for (unsigned k = 0; k < t->count; ++k) {
        Read *r = x->in+(k ? 2 : 0);
        r->used = 1;
        r->web = is_register(s,t->in[k].of) ? leaf_web(s,t->in[k].of) : t->in[k].of->web ? t->in[k].of->web : home(t->in[k].of)->web;
        if (!r->web) cg_fail(s->cg,NULL,"internal error: a coordinate has no register");
        if (!k && (t->in[k].of->kind == TERM_JOIN || t->in[k].of->kind == TERM_ONE) && r->web) r->web->coordinate = 1;
        for (unsigned l = 0; l < (k ? t->lookup == TEXTURE_GRADIENT ? 4u : 1u : t->lanes); ++l) {
            r->lane[l] = t->in[k].lane[l];
            if (r->lane[l] != r->lane[0]+l || r->lane[l] > LANE_W) cg_fail(s->cg,NULL,"internal error: a coordinate is not in one register");
        }
    }
    x->in[1].used = 1;
    x->in[1].web = sampler_web(s,t);
    for (unsigned l = 0; l < 4; ++l) x->in[1].lane[l] = (uint8_t)l;
}
/* Compares two lanes and sets the predicate, the discard follows the last part of its condition. */
static void read_word(Select *s, Read *r, Web *w, const Use *u) {
    r->used = 1;
    r->web = u ? leaf_web(s,u->of) : w;
    r->lane[0] = u ? u->lane[0] : LANE_X;
}
static void read_flag(Select *s, Read *r, const Flags *f, unsigned name) {
    if (name >= FLAG_UNIFORM) read_word(s,r,NULL,f->uniform+(name-FLAG_UNIFORM));
    else read_word(s,r,name >= FLAG_JOIN ? f->join[name-FLAG_JOIN] : f->part[name],NULL);
}
/* Whether a join of a flag and a uniform waits for the next comparison. */
static int joins_late(const Flags *f, const FlagJoin *x) {
    if (x->after+1u >= f->parts || x->in[0] >= FLAG_JOIN || x->in[1] < FLAG_UNIFORM) return 0;
    for (unsigned i = 0; i < f->count; ++i) if (f->joins+i != x && f->joins[i].after == x->after) return 0;
    return 1;
}
static void emit_joins(Select *s, Flags *f, unsigned after, int late) {
    for (unsigned n = 0; n < f->count; ++n) {
        const FlagJoin *y = f->joins+f->order[n];
        if (y->after != after || joins_late(f,y) != late) continue;
        Step *x = new_step(s,y->either ? MOP_EITHER : MOP_AND,NULL);
        x->web = f->join[f->order[n]] = new_web(s,BANK_NONE,1,NULL);
        x->web->flag = 1;
        x->mask = 1;
        for (unsigned k = 0; k < 2; ++k) read_flag(s,x->in+k,f,y->in[k]);
    }
}
/* The flag of a comparison, the joins that it completes, and the predicate behind the last one. */
static void emit_flags(Select *s, const Term *t) {
    Flags *f = t->flags;
    if (t->flag) emit_joins(s,f,t->flag-1u,1);
    Web *w = f->part[t->flag] = new_web(s,BANK_NONE,1,NULL);
    w->flag = 1;
    for (unsigned k = 0; k < 2; ++k) {
        Step *x = new_step(s,MOP_OR,NULL);
        x->web = w;
        x->mask = 1;
        x->when = k ? WHEN_NOT_P0 : WHEN_ALWAYS;
        read_word(s,x->in,NULL,k ? &f->zero : &f->ones);
    }
    emit_joins(s,f,t->flag,0);
    if (t->flag+1u < f->parts) return;
    Step *x = new_step(s,MOP_TEST,NULL);
    x->mask = 1;
    x->relation = f->turned ? REL_EQ : REL_NE;
    x->detail = TEST_COMPARE;
    x->from = FORMAT_U8;
    read_flag(s,x->in,f,FLAG_JOIN+f->count-1);
    read_word(s,x->in+1,NULL,&f->zero);
}
static void emit_test(Select *s, const Term *t) {
    static const Piece one = {{0},1};
    Web *copy = NULL;
    const Use *b = t->in+1;
    if (is_leaf(s,b->of) && !is_uniform(b->of) && b->lane[0] & 1 && !holds_half(s,b->of)) { /* the second operand lies in an even register */
        Step *y = new_step(s,(t->compared == TEST_MIN || t->compared == TEST_MAX) && !is_texel(b->of) && b->lane[0] != t->in[0].lane[0] ? MOP_MOVE : MOP_OR,NULL); /* another lane is moved as a float */
        int inside = (b->of->texel ? b->of->texel : b->of)->kind == TERM_SAMPLE && b->of->base == BASE_FLOAT && s->p->cg->fragment && !s->early; /* the texel of a varying is tested before anything else */
        copy = inside ? new_web(s,BANK_INTERNAL,4,NULL) : new_web(s,BANK_NONE,1,NULL);
        copy->even = !inside;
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
    else if (is_switch(t)) x->from = t->in[0].of->base == BASE_INT ? FORMAT_S32 : FORMAT_U8;
    for (unsigned k = 0; k < 2; ++k) {
        read_operand(s,t,k,&one,0,x->in+k);
        if (x->in[k].web && (x->from == FORMAT_F16) != (holds_half(s,t->in[k].of) || t->in[k].of->base == BASE_HALF)) cg_fail(s->cg,NULL,"a value of this precision is not supported here");
        if (k && copy) {
            x->in[1].web = copy;
            x->in[1].lane[0] = LANE_X;
        }
    }
    if (t->flags) emit_flags(s,t);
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
/* A sum that needs one of its operands in an internal register loads the variable beside a computed value. */
static int loads_other(const Select *s, Term *t, const Term *x) {
    Use *u = NULL, *v = NULL;
    if (t->kind != TERM_ADD || t->width != 3) return 0;
    for (unsigned k = 0; k < 2; ++k) { if (t->in[k].of == x) u = t->in+k; else v = t->in+k; }
    if (!u || !v || !is_leaf(s,v->of) || (v->of->kind != TERM_INPUT && !is_texel(v->of)) || !v->unified) return 0;
    u->unified = 1;
    v->unified = 0;
    if (legal(s,t,x)) {
        for (uint32_t i = 0; i < v->of->users.count; ++i) { /* those behind it read the copy */
            Term *y = v->of->users.items[i];
            for (unsigned k = 0; k < y->count; ++k) if (y->at > t->at && y->in[k].of == v->of) y->in[k].unified = 0;
        }
        return 1;
    }
    u->unified = 0;
    v->unified = 1;
    return 0;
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
/* Whether an operation below t, or t itself, reads the texel or variable x. */
static int finds_source(const Select *s, const Term *t, const Term *x, Search q) {
    if (is_leaf(s,t)) return related(t,0) == related(x,0);
    if (!enters(visit_of(t),q,0)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (finds_source(s,t->in[k].of,x,q)) return 1;
    return 0;
}
static int reads_source(const Select *s, const Term *t, const Term *x) { return finds_source(s,t,x,new_search(t)); }
/* The copied lanes of a vector that are there before its first operation: those in front of it, and behind an
 * operation that comes first a variable whose lanes keep their places. */
static unsigned lanes_before(const Select *s, const Term *join) {
    unsigned at = 0, lanes = 0, next = 0;
    if (join->copied_last) return 0;
    for (; at < join->width && is_leaf(s,join->in[at].of); ++at) lanes |= same_source(join,at);
    if (at) return at < join->width ? lanes : 0;
    if (join->in[0].of->kind == TERM_ONE || join->in[0].of->kind == TERM_FRACTION || (is_function(join->in[0].of) && join->in[0].of->width > 1)) return 0;
    while (next < join->width && join->in[next].of == join->in[0].of) ++next;
    if (next == join->width || !is_leaf(s,join->in[next].of)) return 0;
    const Term *x = join->in[next].of;
    if (x->width < 3 || !(x->kind == TERM_INPUT || x->kind == TERM_UNIFORM || (x->stored && !is_texel(x) && x->kind != TERM_SAMPLE) || (is_texel(x) && (read_elsewhere(join,x) || reads_source(s,join->in[0].of,x))))) return 0;
    lanes = same_source(join,next);
    for (unsigned l = 0; l < join->width; ++l) if (lanes>>l & 1 && join->in[l].lane[0] != l) return 0;
    return lanes;
}
/* The first operation that computes t. */
static Term *first_below(const Select *s, Term *t) {
    Term *first = t;
    for (unsigned k = 0; k < t->count; ++k) {
        Term *x = t->in[k].of;
        if (is_leaf(s,x) || x->users.count != 1 || x->target || x->leads) continue;
        x = first_below(s,x);
        if (x->at < first->at) first = x;
    }
    return first;
}
/* The first operation on two numbers below t. */
static Term *first_pair(const Select *s, Term *t, unsigned depth) {
    Term *first = NULL;
    if (is_leaf(s,t) || !depth) return NULL;
    if (is_split(s,t)) first = t;
    for (unsigned k = 0; k < t->count; ++k) {
        Term *x = first_pair(s,t->in[k].of,depth-1);
        if (x && (!first || x->at < first->at)) first = x;
    }
    return first;
}
/* A texel is loaded before the operands of the last operation that need no more registers than its copy. */
static Term *opens_early(Select *s, const Term *join, unsigned lanes, Term *last) {
    const Term *x = NULL;
    Term *first = last;
    for (unsigned l = 0; l < join->width; ++l) if (lanes>>l & 1) x = join->in[l].of;
    if (!x || !is_texel(x)) return last;
    for (unsigned k = 0; k < last->count; ++k) {
        Term *y = last->in[k].of;
        if (is_leaf(s,y) || y->users.count != 1 || y->target || y->leads) continue;
        if (last->kind == TERM_RCP && y->kind == TERM_RSQ) return is_texel(y->in[0].of) ? last : y;
        if (!is_function(last) && label(s,y)) continue;
        y = first_below(s,y);
        if (y->at < first->at) first = y;
    }
    Term *pair = first_pair(s,last,12);
    return pair && pair->at < first->at ? pair : first;
}
/* Two rows of copies of which one variable has lanes in both. It has one copy when the other lanes of the row that begins
 * with it can wait until the other row has its lanes. */
static void share_row(Term *t) {
    Term *a = t->in[0].of, *b = t->in[1].of;
    if (a->at > b->at) { Term *x = a; a = b; b = x; }
    if (a->in[0].of->kind == TERM_JOIN || b->in[0].of->kind == TERM_JOIN) return;
    if (a->at+1 == b->at && (leads_both(b,a) || leads_both(a,b)) && (!leads_both(a,b) || leads_both(b,a))) { a->mate = b; b->mate = a; }
}
/* The register of a vector holds its copied lanes before the last operation writes the others. */
/* Internal registers for a number when every vector is loaded. */
static unsigned registers_for(const Select *s, const Term *t, unsigned depth) {
    unsigned need[4] = {0}, n = 0, high = 1;
    if (is_leaf(s,t) || !depth) return t->width > 2;
    for (unsigned k = 0; k < t->count; ++k) {
        const Term *x = t->in[k].of;
        int again = 0, beside = 0; /* the other operand of a dot product is enough */
        for (unsigned j = 0; j < t->count; ++j) { again = again || (j < k && t->in[j].of == x); beside = beside || (j != k && (!is_leaf(s,t->in[j].of) || j < k)); }
        unsigned value = again || (is_leaf(s,x) && beside && x->users.count == 1) ? 0 : registers_for(s,x,depth-1);
        unsigned at = n++;
        for (; at > 0 && need[at-1] < value; --at) need[at] = need[at-1];
        need[at] = value;
    }
    for (unsigned k = 0; k < n; ++k) if (need[k] && need[k]+k > high) high = need[k]+k;
    return high;
}
/* One factor of a color takes its last lane and the other one its first lanes from the same variable. When the copies are near each
 * other the later one is made in front of the earlier one, which reads it. */
static void lend_row(Select *s, Term *t) {
    Term *row, *x = number_of_row(s,t,&row), *first = NULL;
    int texel = x && is_texel(t->in[3].of);
    if (s->p->cg->fragment && !s->early && t->kind == TERM_JOIN && t->width == 4 && t->users.count == 1 && t->users.items[0]->kind == TERM_MUL) { /* a product that a discard has read is loaded once for both factors */
        const Term *y = t->users.items[0], *c = t->in[3].of;
        Term *other = y->in[y->in[0].of == t].of;
        if (c->stored && c->kind == TERM_MUL && c->firm && t->in[3].lane[0] == LANE_W && !t->in[3].negative && !t->in[3].absolute && other != t && other->kind == TERM_JOIN && other->width == 4 && other->in[0].of == c && same_source(other,0) == 7 && in_order(other->in,1) &&
            other->in[1].lane[0] == LANE_Y && other->in[2].lane[0] == LANE_Z && other->in[3].of != c && other->at > t->at) { t->lends = other; return; }
    }
    if (!x || (!texel && (t->in[3].of->kind != TERM_INPUT || t->in[3].of->width != 4))) return;
    if (is_function(x)) { /* it has written the other lanes before */
        if (!texel && row->at > t->at) t->lends = row;
        return;
    }
    for (uint32_t i = 0; i < s->order.count && !first; ++i) if (s->order.items[i]->leads == t) first = s->order.items[i];
    if (!first || first->led != 8) return;
    if (row->at < first->at) { /* a varying can also wait as long as one register is enough for the number */
        if (first->at-row->at <= 3 || (!texel && registers_for(s,x,12) < 2)) row->lends = t;
        else if (!texel) for (uint32_t i = row->at+1; i < first->at && !row->returns; ++i) { /* the register goes to the first operation that leaves its vector in use */
            const Term *y = s->order.items[i];
            for (unsigned k = 0; k < y->count; ++k) if (is_leaf(s,y->in[k].of) && y->in[k].of->width > 2) for (uint32_t j = 0; j < y->in[k].of->users.count; ++j) if (y->in[k].of->users.items[j]->at > i) row->returns = i;
        }
        return;
    }
    if (row->at-first->at > 3 || (x->kind == TERM_MAD && x->width == 3 && is_leaf(s,x->in[2].of))) return;
    unsigned held = 0;
    for (unsigned k = 0; k < x->count; ++k) {
        int again = 0;
        for (unsigned j = 0; j < k; ++j) again = again || x->in[j].of == x->in[k].of;
        held += !again && (!is_leaf(s,x->in[k].of) || (x->in[k].of->width > 1 && x->in[k].of->users.count > 1 && x->in[k].of->kind != TERM_LITERAL));
    }
    if (!texel && held > 1) return;
    t->lends = row;
    for (uint32_t i = 0; texel && i < first->at; ++i) { /* what has been computed has its register before the copies are there */
        Term *y = s->order.items[i];
        if (y->width == 1 && y->base == BASE_FLOAT && !is_leaf(s,y) && !y->bytes && !y->secondary && !is_half(y)) y->shadow = 1;
    }
}
/* Writes such a factor: two lanes at once, the third one as an integer and the last one. */
static void emit_spilled(Select *s, Term *t) {
    const Term *x = t->in[0].of;
    Web *from = t->lends ? t->lends->web : x->web;
    for (unsigned l = 0; l < 3; l += 2) {
        Step *y = new_step(s,MOP_MOVE,t);
        y->web = t->web;
        y->mask = l ? 4 : 3;
        y->in[0].used = 1;
        y->in[0].web = from;
        for (unsigned k = 0; k < 4; ++k) if (y->mask>>k & 1) y->in[0].lane[k] = (uint8_t)k;
        if (l && from->bank != BANK_INTERNAL) y->op = MOP_OR;
    }
    Term *copy = NEW(s->cg,Term);
    Piece q = {{0},1};
    copy->kind = TERM_COPY;
    copy->count = copy->width = copy->live = 1;
    copy->in[0] = t->in[3];
    emit_copy(s,copy,&q,3,t->web,0);
    s->out->items[s->out->count-1].edge = 0;
    t->web->done = 15;
}
/* Another register has been taken beside t at first, until the operation that it returns to. */
static void hold_place(Select *s, Term *t) {
    t->phantom_ends = t->returns;
    t->phantom = new_web(s,BANK_ANY,4,t);
    t->phantom->phantom = 1;
    Step *y = new_step(s,MOP_MOVE,t);
    y->web = t->phantom;
    y->mask = 7;
    *PUSH(s->cg,s->phantoms) = t;
}
/* Loads a whole variable into the register of one factor. */
static void load_whole(Select *s, Term *other, const Term *t) {
    Term *x = t->in[0].of;
    other->web = new_web(s,BANK_INTERNAL,4,other);
    Step *y = new_step(s,MOP_MOVE,x);
    y->web = other->web;
    y->mask = 15;
    y->in[0].used = 1;
    y->in[0].web = leaf_web(s,x);
    for (unsigned l = 0; l < 4; ++l) y->in[0].lane[l] = (uint8_t)l;
    other->web->done |= 8;
}
/* Loads the variable into the register of the other factor, and its lanes into that of t from there. */
static void load_lent(Select *s, Term *t) {
    Term *other = t->lends;
    unsigned lanes = same_source(t,t->in[3].lane[0] == LANE_W && related(t->in[3].of,0) == related(other->in[0].of,0) ? 3 : 0);
    Term *x = t->in[lanes == 8 ? 3 : 0].of;
    if (!other->web) other->web = new_web(s,BANK_INTERNAL,4,other);
    for (unsigned k = 0; k < 2; ++k) {
        Step *y = new_step(s,MOP_MOVE,x);
        y->web = k ? t->web : other->web;
        y->mask = (uint8_t)(k ? lanes : 15);
        y->in[0].used = 1;
        y->in[0].web = k ? other->web : leaf_web(s,x);
        for (unsigned l = 0; l < 4; ++l) if (y->mask>>l & 1) y->in[0].lane[l] = (uint8_t)l;
    }
    t->web->done |= (uint8_t)lanes;
    other->web->done |= (uint8_t)(15&~lanes);
    other->lent = lanes == 7 ? 1 : 2;
    t->lends = NULL;
}
static void lead_lanes(Select *s, Term *join) {
    if (!s->p->cg->fragment || s->early || join->kind != TERM_JOIN || join->width < 3 || join->base != BASE_FLOAT || is_half(join) || join->direct || join->split || join->color || join->target || join->web || join->rehosted) return;
    unsigned lanes = lanes_before(s,join);
    Term *first = NULL;
    for (unsigned l = 0; l < join->width; ++l) {
        Term *x = join->in[l].of;
        if (is_leaf(s,x)) continue;
        if (x->target != join || x->leads || is_guarded(x) || term_is_choice(x) || x->kind == TERM_GUARD) return;
        if (!first || x->at < first->at) first = x;
    }
    if (!lanes || !first) return;
    first = opens_early(s,join,lanes,first);
    if (first->leads) return;
    first->leads = join;
    first->led = (uint8_t)lanes;
    join->opened = 1;
    for (uint32_t i = 0; i < s->order.count && s->order.items[i] != first; ++i) { /* what is computed before has its register first */
        Term *x = s->order.items[i];
        for (uint32_t k = 0; k < x->users.count && x->width == 1 && x->base == BASE_FLOAT && !x->bytes && !is_half(x) && !x->rooted; ++k) if (x->users.items[k]->at >= first->at && x->users.items[k]->at < join->at) x->shadow = 1;
    }
}
static void emit_value(Select *s, Term *t);
static void build_vector(Select *s, Term *t);
static void emit_rows(Select *s, Term *a, Term *b);
/* Whether a step that writes lanes of w changes the lane of x, which may lie in the same variable. */
static int is_overwritten(const Web *w, unsigned mask, const Web *x, unsigned lane) {
    int from = 0, to = (int)lane;
    if (lane > LANE_W || w->half || x->half || w->bank == BANK_INTERNAL || x->bank == BANK_INTERNAL) return 0;
    if (w->over) { from = w->apart; w = w->over; }
    if (x->over) { to += x->apart; x = x->over; }
    return w == x && to >= from && to < from+4 && mask>>(to-from) & 1;
}
/* The copies in the steps from that place on that write the register w. Those of two lanes have two sources. */
/* A lane that a block copies between a texel of the iterator and one that the block reads. */
static int is_texel_copy(const Term *t) {
    if (!t || !is_guarded(t) || t->kind != TERM_COPY || t->target->in[1].of->kind != TERM_COPY || t->target->in[1].of->in[0].of->kind != TERM_QUERY) return 0;
    if (t->in[0].of->kind == TERM_SAMPLE) return 1;
    return t->in[0].of->kind == TERM_QUERY && t->target->in[2].of->kind == TERM_SAMPLE;
}
static void copy_twins(Select *s, const Web *w, uint32_t begin) {
    for (uint32_t i = begin; i < s->out->count; ++i) {
        Step *x = s->out->items+i;
        if (x->web != w || (x->op != MOP_MOVE && x->op != MOP_OR) || !x->in[0].web || x->in[0].web->bank == BANK_INTERNAL) continue;
        int one = !(x->mask & (x->mask-1)), lane = 0;
        while (!(x->mask>>lane & 1)) ++lane;
        x->op = !one ? MOP_PACK : (!(lane & 1) && !(x->in[0].lane[lane] & 1)) || is_texel_copy(x->term) ? MOP_OR : MOP_MOVE;
        if (!one && x->mask == 12 && x->term && x->term->falling && is_uniform(x->term->in[0].of)) { x->op = MOP_MOVE; continue; } /* beside lanes of a texel */
        if (!one && x->in[0].lane[lane] == x->in[0].lane[lane+1] && x->in[0].lane[lane] <= LANE_W && s->p->cg->fragment) { x->op = MOP_MOVE; continue; } /* one value for both */
        if (one || x->in[0].negative || x->in[0].absolute) continue;
        x->twin = 1; /* the second lane comes from the second source */
        x->in[1] = x->in[0];
        for (int l = 0; l < 4; ++l) x->in[l == lane].lane[l == lane ? lane : l] = LANE_NONE;
    }
}
/* The halves of a guarded operation, of which the steps begin at that place, and in front of each the half of the value that it replaces. */
static void emit_halves(Select *s, Term *base, Term *x, uint32_t begin) {
    uint32_t middle = s->out->count, whole = middle;
    emit_value(s,base);
    while (whole < s->out->count && !(s->out->items[whole].mask & 3 && s->out->items[whole].mask & 12)) ++whole;
    if (whole < s->out->count) { /* one step stands for both halves */
        Step upper = s->out->items[whole];
        s->out->items[whole].mask &= 3;
        upper.mask &= 12;
        *PUSH(s->cg,*s->out) = upper;
        for (unsigned l = 0; l < 4; ++l) s->out->items[l < 2 ? s->out->count-1 : whole].in[0].lane[l] = LANE_NONE;
    }
    copy_twins(s,home(x)->web,middle);
    for (uint32_t i = middle; i < s->out->count; ++i) {
        Step copy = s->out->items[i];
        uint32_t at = begin;
        while (at < i && !(s->out->items[at].web == home(x)->web && s->out->items[at].term == x && s->out->items[at].mask & copy.mask)) ++at;
        for (uint32_t k = i; k > at; --k) s->out->items[k] = s->out->items[k-1];
        s->out->items[at] = copy;
    }
}
static void emit_operation(Select *s, Term *t);
/* A product of a vector and a number in internal registers that is added to another output, or from which a vector in an internal register is subtracted. */
static int adds_output(const Select *s, const Term *t) {
    const Term *x = t->in[2].of;
    if (s->p->cg->fragment || s->early || t->kind != TERM_MAD || !t->direct || (t->width != 3 && t->width != 2) || t->base != BASE_FLOAT || t->in[2].absolute || t->in[2].lane[0] != LANE_X || t->in[2].lane[1] != LANE_Y || (t->width > 2 && t->in[2].lane[2] != LANE_Z)) return 0;
    if (t->in[2].unified ? (term_is_leaf(x) ? x->kind != TERM_INPUT && x->kind != TERM_UNIFORM : x->secondary || (x->rooted ? !x->direct || x->width != 3 : !x->split)) : !t->in[2].negative) return 0;
    for (unsigned k = 0; k < 2; ++k) if (t->in[k].unified || t->in[k].absolute) return 0;
    return is_even(t->in,t->width) != is_even(t->in+1,t->width);
}
static int is_misaligned(const Term *t, const Piece *q) { return q->count == 2 && t->in[2].unified && (t->in[2].of->first+t->in[2].lane[q->lane[0]]) & 1; }
/* The sign goes to the second factor, or to the first one when all operands are internal. The vector comes first when the output is subtracted, except for its last lane. Two lanes that do not begin
 * with an even register are copied for it. */
static void emit_sum(Select *s, Term *t, const Piece *q, unsigned shift, Web *to) {
    Use saved[3] = {t->in[0],t->in[1],t->in[2]};
    unsigned number = !is_even(t->in,t->width), first = saved[2].negative && !(q->count == 1 && q->lane[0] == 2) ? 1-number : number;
    t->in[0] = saved[first];
    t->in[1] = saved[1-first];
    t->in[saved[2].unified].negative = saved[0].negative^saved[1].negative;
    t->in[!saved[2].unified].negative = 0;
    if (is_misaligned(t,q)) {
        Term *copy = NEW(s->cg,Term);
        Piece two = {{0,1},2};
        copy->kind = TERM_COPY;
        copy->width = 2;
        copy->live = 3;
        copy->count = 1;
        copy->split = 1;
        copy->in[0] = plain_use(saved[2].of);
        for (unsigned l = 0; l < 2; ++l) copy->in[0].lane[l] = saved[2].lane[q->lane[l]];
        copy->in[0].unified = 1;
        copy->web = new_web(s,BANK_NONE,2,copy);
        emit_copy(s,copy,&two,0,copy->web,0);
        s->out->items[s->out->count-1].edge = 0;
        t->in[2].of = copy;
        for (unsigned l = 0; l < 2; ++l) t->in[2].lane[q->lane[l]] = (uint8_t)l;
    }
    emit_piece(s,t,q,shift,to);
    for (unsigned k = 0; k < 3; ++k) t->in[k] = saved[k];
}
/* The last lane of a vector that is computed on its own reads its operands like a part of the vector. */
static void repeat_operands(Select *s, const Term *t) {
    Step *x = s->out->items+s->out->count-1;
    int whole = t->torn == 2;
    for (unsigned k = 0; k < t->count; ++k) whole = whole || (t->in[k].of->width == 1 && !is_leaf(s,t->in[k].of));
    for (unsigned k = 0; k < t->count; ++k) for (unsigned l = 0; l < 4; ++l) if (x->mask>>l & 1) {
        if (whole) memset(x->in[k].behind,x->in[k].lane[l],sizeof x->in[k].behind);
        if (!k) x->in[k].before = whole ? 3 : 2;
    }
}
static void emit_term(Select *s, Term *t) {
    if (s->torn && t == s->alpha) { /* it stands between the other lanes */
        if (s->given) return;
        s->given = 1;
        emit_operation(s,t);
        if (!s->p->cg->fragment) {
            if (t->kind != TERM_DOT) repeat_operands(s,t);
            return;
        }
        for (unsigned k = 0; k < 2; ++k) { Read *r = s->out->items[s->out->count-1].in+k; r->gap[0] = r->lane[3]; memset(r->behind,r->lane[3],sizeof r->behind); r->at = r->before = 0; s->out->items[s->out->count-1].joined = 0; }
        return;
    }
    emit_operation(s,t);
    if (t->torn == 3) repeat_operands(s,t);
}
static void emit_operation(Select *s, Term *t) {
    uint32_t begin = s->out->count;
    const Web *w = home(t)->web;
    if (t->leads) {
        Term *join = t->leads;
        unsigned lanes = 0;
        for (unsigned l = 0; l < join->width; ++l) if (is_leaf(s,join->in[l].of) && (!t->led || t->led>>l & 1)) lanes |= 1u<<l;
        if (t->led && !join->loads) load_copies(s,join);
        if (t->users.count == 1 && term_is_choice(t->users.items[0]) && t->users.items[0]->in[0].of == t && only_uniforms(t)) keep_ghost(s,t->users.items[0]);
        if (!join->web) {
            join->web = new_web(s,BANK_INTERNAL,join->width,join);
            if (t->led) join->web->host = host_of(s,join,t);
            Term *part = only_part(s,join);
            if (t->led && !join->web->host && part && part != t && join->width == 4) join->web->host = host_of(s,join,part); /* the copy that the last operation reads takes its result */
        }
        if (join->lends) load_lent(s,join);
        emit_lanes(s,join,lanes);
    }
    if (is_ground(t) && t->kind == TERM_COPY && w && t->in[0].of->web == w) return; /* it is a texel in its place */
    if (t->kind == TERM_GUARD || t->kind == TERM_SLOPES || (is_ground(t) && t->kind == TERM_COPY && w && w->over && w->covered>>home_lane(t) & 1)) return; /* it is there */
    if (t->parted) return; /* each half comes in front of the operation that replaces it */
    emit_value(s,t);
    if (t->flips) { /* the row of ones is there */
        Step *x = new_step(s,MOP_MUL,t);
        x->web = home(t)->web;
        x->mask = t->flips;
        x->single = 1;
        x->in[0].used = x->in[0].negative = 1;
        x->in[0].web = x->web;
        for (unsigned l = 0; l < 4; ++l) if (x->mask>>l & 1) x->in[0].lane[l] = (uint8_t)l;
        x->in[0].natural = 3;
        for (unsigned l = 0; l < 3; ++l) x->in[0].behind[l] = (uint8_t)(l+1 < 4 ? l+1 : 3);
        set_constant(x->in+1,x->mask,0x3f800000u);
    }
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
    if (is_guarded(t) && t->when && t->kind == TERM_COPY && t->constant && !t->slot && t->width == 4 && s->out->count == begin+2) { /* the second half is a copy of the first one */
        Read *r = s->out->items[begin+1].in;
        memset(r,0,sizeof *r);
        memset(r->lane,LANE_NONE,4);
        r->used = 1;
        r->web = home(t)->web;
        r->lane[2] = LANE_X;
        r->lane[3] = LANE_Y;
    }
    if (is_guarded(t) && t->target->jump && !is_ground(t) && t->kind == TERM_COPY && t->base != BASE_HALF) copy_twins(s,home(t)->web,begin); /* what a block only copies */
    if (is_guarded(t) && t->target->jump && !is_ground(t)) for (uint32_t i = begin; i < s->out->count; ++i) for (uint32_t j = i+1; j < s->out->count; ++j) for (unsigned k = 0; k < 3; ++k) {
        const Read *r = s->out->items[j].in+k; /* no part reads what one before it has written */
        for (unsigned l = 0; l < 4; ++l) if (r->used && r->web && s->out->items[i].web && is_overwritten(s->out->items[i].web,s->out->items[i].mask,r->web,r->lane[l])) cg_fail(s->cg,NULL,"branches are not supported");
    }
    if (is_guarded(t) && t->when) for (uint32_t i = begin; i < s->out->count; ++i) if (s->out->items[i].web == home(t)->web) s->out->items[i].when = t->when;
    if (is_guarded(t) && t->when && t->target->in[1].of->parted) emit_halves(s,t->target->in[1].of,t,begin);
    if (t->kind == TERM_COPY && t->users.count == 1 && term_is_choice(t->users.items[0]) && t->users.items[0]->in[0].of == t) keep_ghost(s,t->users.items[0]);
}
/* A fraction of one lane or its operand. Both lie inside when that makes a pair. */
static int meets_fraction(const Term *t) {
    return t->width == 1 && !is_half(t) && (t->kind == TERM_FRACTION || (t->users.count == 1 && t->users.items[0]->kind == TERM_FRACTION && t->users.items[0]->width == 1));
}
/* Vectors in unified registers ---------------------------------------------- */

/* An operation that is not the last one of a color reads a vector of single variables in unified registers. The vector
 * takes those of a variable of which lanes lie in their places, or else new ones. Each pair of lanes is completed before
 * the other operands are loaded, and pairs that are only copied follow. */
typedef struct {
    Use in[2];
    Web *to;
    uint8_t at, count;
    uint8_t word;       /* moved as an integer */
    uint8_t late;
    uint8_t pair;       /* put together in the registers of another variable before */
} Move;

static int lies_there(Select *s, const Term *t, unsigned l) { return leaf_web(s,t->in[l].of) == t->web && t->in[l].lane[0] == l; }
static int is_varying(const Term *t) { return (t->kind == TERM_INPUT || is_texel(t)) && t->base == BASE_FLOAT; }
/* Whether t is all that reads x. */
static int reads_alone(const Term *t, const Term *x) {
    for (unsigned v = 0; v < 16; ++v) {
        const Term *y = related(x,v);
        for (uint32_t i = 0; y && i < y->users.count; ++i) if (y->users.items[i] != t) return 0;
    }
    return 1;
}
static unsigned words_held(Select *s, Term *x);
/* Whether lane l of a vector can be completed to a pair where it lies. */
static int holds_pair(Select *s, const Term *t, unsigned l) {
    const Use *u = t->in+l;
    if (!is_varying(u->of) || (u->lane[0] ^ l) & 1 || words_held(s,u->of) <= (u->lane[0] | 1u) || !reads_alone(t,u->of)) return 0;
    for (unsigned k = 0; k < t->width; ++k) if (k != l && t->in[k].of == u->of && (t->in[k].lane[0] ^ u->lane[0]) < 2) return 0;
    return 1;
}
/* The number of words of a varying or texel that the iterator writes. */
static unsigned words_held(Select *s, Term *x) {
    const Web *w = leaf_web(s,x);
    return w->room ? w->room : w->words;
}
/* Whether two lanes lie in one register pair. */
static int share_pair(const Use *x, const Use *y) { return word_of(x) >= 0 && word_of(y) >= 0 && word_of(x)/2 == word_of(y)/2; }
static unsigned plan_vector(Select *s, const Term *t, Move *m) {
    unsigned n = 0, first = same_source(t,0), uniforms = 0;
    int whole = first>>1 & 1;
    memset(m,0,8*sizeof *m);
    while (uniforms < t->width && is_uniform(t->in[uniforms].of)) ++uniforms;
    for (unsigned a = 0; a < t->width; a += 2) {
        const Use *x = t->in+a, *y = a+1 < t->width ? x+1 : NULL, *held = NULL;
        int there = lies_there(s,t,a), beside = y && lies_there(s,t,a+1);
        if (there && (!y || beside)) continue;
        if (y && (x->of == y->of || (a && share_pair(x,y)))) {
            int even = x->of == y->of ? !(x->lane[0] & 1) && y->lane[0] == x->lane[0]+1 : word_of(y) == word_of(x)+1;
            m[n++] = (Move){{*x,*y},t->web,(uint8_t)a,2,0,(uint8_t)(even && (!a || (whole && !is_uniform(x->of)))),0};
            continue;
        }
        if (y && !there && !beside) held = a && holds_pair(s,t,a) ? x : holds_pair(s,t,a+1) ? y : NULL;
        Web *to = held ? leaf_web(s,held->of) : t->web;
        unsigned at = held ? held->lane[0] & 2u : a;
        int word = !(x->lane[0] & 1) && !(t->built == 2 && !x->unified) && (first>>a & 1 || (is_uniform(x->of) ? uniforms > a : whole || beside || held));
        if (!there && held != x) m[n++] = (Move){{*x},to,(uint8_t)at,1,(uint8_t)word,(uint8_t)(word && a && !held && (!y || beside)),0};
        if (y && !beside && held != y) {
            if (a && !there && !held && !word) {
                m[n-1].in[1] = *y;
                m[n-1].count = 2;
            } else m[n++] = (Move){{*y},to,(uint8_t)(at+1),1,0,0,0};
        }
        if (held) {
            Move *pair = m+n++;
            *pair = (Move){{*held,*held},t->web,(uint8_t)a,2,0,(uint8_t)(a && whole),1};
            pair->in[0].lane[0] = (uint8_t)at;
            pair->in[1].lane[0] = (uint8_t)(at+1);
        }
    }
    return n;
}
/* Whether move i comes behind the other operands. */
static int is_last_move(const Move *m, unsigned n, unsigned i) {
    unsigned late = 0;
    for (unsigned k = 0; k < n; ++k) late += m[k].late;
    return m[i].late && (late < 2 || !m[i].at || m[i].pair);
}
static void emit_moves(Select *s, const Term *t, int last) {
    Move m[8];
    unsigned n = plan_vector(s,t,m);
    for (unsigned i = 0; i < n; ++i) {
        if (is_last_move(m,n,i) != last) continue;
        int one = m[i].count == 2 && m[i].in[0].of == m[i].in[1].of && (!m[i].pair || m[i].late);
        Term *copy = NEW(s->cg,Term);
        Piece q = {{0},1};
        copy->kind = TERM_COPY;
        copy->count = 1;
        copy->width = copy->live = 1;
        copy->in[0] = m[i].in[0];
        if (one) {
            copy->width = 4;
            copy->live = (uint8_t)(3u<<m[i].at);
            q.count = 2;
            for (unsigned l = 0; l < 2; ++l) { q.lane[l] = (uint8_t)(m[i].at+l); copy->in[0].lane[m[i].at+l] = m[i].in[l].lane[0]; }
        }
        emit_copy(s,copy,&q,one ? 0 : m[i].at,m[i].to,0);
        Step *x = s->out->items+s->out->count-1;
        x->edge = 0;
        if (m[i].word) x->op = MOP_OR;
        if (m[i].count < 2 || one) continue;
        Read r = {0};
        memset(r.lane,LANE_NONE,4);
        Term *next = NEW(s->cg,Term);
        *next = *copy;
        next->in[0] = m[i].in[1];
        read_operand(s,next,0,&q,m[i].at+1u,&r);
        x = s->out->items+s->out->count-1;
        x->op = MOP_PACK;
        x->twin = 1;
        x->mask |= (uint8_t)(2u<<m[i].at);
        x->in[1] = r;
    }
}
/* No move overwrites a lane that a later one reads. */
static int keeps_lanes(Select *s, const Term *t) {
    Move m[8];
    struct { const Web *web; unsigned lanes; } written[8];
    unsigned n = plan_vector(s,t,m), count = 0;
    for (int last = 0; last < 2; ++last) for (unsigned i = 0; i < n; ++i) {
        if (is_last_move(m,n,i) != last) continue;
        for (unsigned l = 0; l < m[i].count && !m[i].pair; ++l) for (unsigned k = 0; k < count; ++k) if (written[k].web == leaf_web(s,m[i].in[l].of) && written[k].lanes>>m[i].in[l].lane[0] & 1) return 0;
        written[count].web = m[i].to;
        written[count++].lanes = (m[i].count > 1 ? 3u : 1u)<<m[i].at;
    }
    return 1;
}
/* The variable of a lane, also of one that the secondary program puts beside others. */
static const Term *variable_of(const Use *u) { return related(u->of->kind == TERM_JOIN ? u->of->in[u->lane[0]].of : u->of,0); }
/* The variable that holds the half of a vector from lane a on when all of its registers are there. */
static Term *holder_of(Select *s, const Term *t, unsigned a) {
    const Use *x = t->in+a;
    Term *out = NULL;
    if (a >= t->width) return NULL;
    if (a+1 >= t->width || x->of == x[1].of || holds_pair(s,t,a)) out = x->lane[0] == a ? x->of : NULL;
    else if (holds_pair(s,t,a+1)) out = x[1].lane[0] == a+1 ? x[1].of : NULL;
    return out && is_varying(out) && words_held(s,out) == 4 ? out : NULL;
}
static void build_vector(Select *s, Term *t) {
    if (t->kind != TERM_JOIN || t->width < 3 || t->base != BASE_FLOAT || is_half(t) || t->rooted || t->inside || t->target || t->gathered || t->color || t->web || t->stored || t->secondary || t->users.count != 1 || is_color(t)) return;
    const Term *y = t->users.items[0];
    unsigned reads = 0, groups = 0, first = same_source(t,0);
    int varying = 0, shared = 0;
    if ((!term_is_pair(y) && y->kind != TERM_MAD && y->kind != TERM_DOT && y->kind != TERM_ONE) || is_half(y) || y->rooted || y->color || y->base != BASE_FLOAT || (y->kind == TERM_DOT ? y->lanes != 4 : y->width != 4 || y->live != 15 || y->sparse)) return;
    for (unsigned k = 0; k < y->count; ++k) if (y->in[k].of == t) {
        for (unsigned l = 0; l < 4; ++l) if (l < t->width ? y->in[k].lane[l] != l : y->in[k].lane[l] < LANE_0) return;
        if (y->in[k].negative || y->in[k].absolute || k > 1) return;
        ++reads;
    }
    if (reads != 1 || is_texel(t->in[0].of)) return;
    for (unsigned l = 0; l < t->width; ++l) {
        const Use *u = t->in+l;
        unsigned k = 0;
        if (!is_leaf(s,u->of) || u->of->base != BASE_FLOAT || u->negative || u->absolute || u->lane[0] > LANE_W || (!is_varying(u->of) && !is_uniform(u->of))) return;
        if (u->of->kind == TERM_LITERAL && cg_constant_lane(u->of->bits[u->lane[0]]) >= 0) return;
        if (first>>l & 1 && u->lane[0] != l && !(is_uniform(u->of) && first == 3 && u->lane[0] == l+2)) return;
        for (unsigned i = 0; i < y->count; ++i) if (y->in[i].of != t && related(y->in[i].of,0) == related(u->of,0)) {
            if (first>>l & 1 || !is_leaf(s,y->in[i].of) || y->kind == TERM_MAD) return;
            shared = 1;
        }
        varying |= is_varying(u->of);
        while (variable_of(t->in+k) != variable_of(u)) ++k;
        groups += k == l;
    }
    if (!varying || groups > 3 || !readers_allow(s,t,0)) return;
    Term *a = holder_of(s,t,0), *b = holder_of(s,t,2);
    if (a && b && (is_texel(a) != is_texel(b) ? is_texel(a) : b->web->index < a->web->index)) a = b;
    if (!a) a = b;
    if (a && !reads_alone(t,a)) return;
    t->web = a ? a->web : new_web(s,BANK_NONE,t->width,t);
    if ((a && is_uniform(t->in[0].of) && lies_there(s,t,1)) || !keeps_lanes(s,t)) { t->web = NULL; return; }
    t->built = (uint8_t)(1+shared);
    t->stored = t->split = 1;
    move_out(s,t,0);
}
static int is_steady_test(const Term *t) {
    for (unsigned k = 0; k < t->count; ++k) if (t->in[k].of->kind == TERM_TEST ? !is_steady_test(t->in[k].of) : !only_uniforms(t->in[k].of)) return 0;
    return 1;
}
static void emit_value(Select *s, Term *t) {
    if (t->kind == TERM_TEST) {
        for (unsigned k = 0; k < 2; ++k) if (is_leaf(s,t->in[k].of)) t->in[k].unified = !shares_copy(s,t,k);
        for (unsigned k = 0; k < 2; ++k) if (is_leaf(s,t->in[k].of) && !t->in[k].unified) learn_order(s,t,t->in[k].of);
        load_copies(s,t);
        emit_test(s,t);
        return;
    }
    if (t->kind == TERM_SET) {
        Step *x = new_step(s,MOP_TEST,t);
        x->mask = 1;
        x->relation = t->relation;
        x->detail = TEST_AND;
        x->to = x->from = FORMAT_U32;
        for (unsigned k = 0; k < 2; ++k) x->in[k].used = x->in[k].immediate = 1;
        return;
    }
    if ((t->kind == TERM_DDX || t->kind == TERM_DDY) && s->out->count && (s->out->items[s->out->count-1].op == MOP_BRANCH || s->out->items[s->out->count-1].op == MOP_LABEL)) (void)new_step(s,MOP_NOP,NULL);
    if (t->kind == TERM_JUMP || t->kind == TERM_LABEL) {
        Step *x = new_step(s,t->kind == TERM_JUMP ? MOP_BRANCH : MOP_LABEL,t);
        x->when = t->when;
        x->exit = t->exit;
        x->sync = t->sync;
        if (t->when && !is_steady_test(t->guard)) s->diverged = 1;
        return;
    }
    if (t->built) { if (t->built == 1) emit_moves(s,t,0); return; }
    if (t->kind == TERM_PACK) {
        if (!t->users.count) return;
        t->web = new_web(s,BANK_OUTPUT,t->width,t);
        t->web->index = t->first;
        return;
    }
    if (t->kind == TERM_KEEP) {
        Term *x = t->in[0].of;
        if (is_copied_behind(s,x)) return;
        if (!x->target) keep(s,x,x->web,0,t->first,1);
        else if (x->target->count == 1) keep(s,x,x->target->web,x->shift,t->first,1);
        return;
    }
    if (t->kind == TERM_SAMPLE) { emit_sample(s,t); return; }
    if (t->mate) { /* both are written in the place of the second one */
        if (t->at > t->mate->at) emit_rows(s,t->mate,t);
        return;
    }
    unsigned shift = home_lane(t);
    Term *owner = home(t);
    int parts = owner->direct || owner->split || t->halved, inside = owner->inside || ((term_is_choice(owner) || (is_ground(t) && term_is_choice(t) && !t->split)) && !owner->direct && !owner->split) || stays_inside(s,owner) || feeds_halves(s,owner);
    if (owner->loads && t->target == owner && !owner->web && !s->p->cg->fragment) { /* the whole attribute, over which the operation writes */
        owner->web = new_web(s,BANK_INTERNAL,owner->width,owner);
        emit_lanes(s,owner,kept_lanes(owner));
    }
    if (t->target && owner->inside && shift && !owner->web) {
        unsigned first = 0;
        while (first < shift && is_leaf(s,owner->in[first].of)) ++first;
        if (first == shift) {
            owner->web = new_web(s,BANK_INTERNAL,owner->width,owner);
            emit_lanes(s,owner,(1u<<shift)-1);
        }
    }
    if (owner->loads && t->target == owner && !owner->web && !shift && t->kind == TERM_MAD) { /* the whole row, over which the operation writes */
        owner->web = new_web(s,BANK_INTERNAL,4,owner);
        emit_lanes(s,owner,8);
    }
    if (t->target && !owner->web && !s->p->cg->fragment && !is_guarded(t) && !owner->direct && !owner->split && !(t->kind == TERM_ONE && has_constant(t->in,t->width))) { /* what lies in its place already comes first */
        unsigned lanes = 0;
        for (unsigned l = 0; l < owner->width; ++l) {
            const Use *u = owner->in+l;
            lanes |= (unsigned)(is_leaf(s,u->of) && u->lane[0] == l && !u->negative && !u->absolute)<<l;
        }
        if (lanes == 8 && t->triple && t->kind == TERM_DOT && is_varying(owner->in[3].of)) load_copies(s,t); /* its operands come before the last lane of a variable */
        if (lanes) {
            owner->web = new_web(s,BANK_INTERNAL,owner->width,owner);
            emit_lanes(s,owner,lanes);
        }
    }
    if (is_copied_row(s,t) && !t->web && !t->target && !parts) { /* a variable that has a copy is loaded when its first lane is needed */
        unsigned first = 0;
        while (first < 4 && t->in[first].unified) ++first;
        if (first && first < 4) {
            t->web = new_web(s,BANK_INTERNAL,4,t);
            emit_lanes(s,t,(1u<<first)-1);
        }
    }
    load_ahead(s,t);
    if (is_ground(t) && !t->target->jump && copies_shared(s,t)) load_copies(s,t->target->in[2].of);
    if (t->kind == TERM_COPY && t->base == BASE_HALF && t->moves == 1 && t->users.count == 1 && t->users.items[0]->returned && term_is_choice(t->users.items[0]) && only_uniforms(t)) load_copies(s,t->users.items[0]);
    if (t->moves == 4 && t->users.count == 1 && t->users.items[0]->returned && !t->in[0].of->secondary) load_copies(s,t->users.items[0]); /* the variable beside a texel or a constant is loaded first */
    if (!t->halved) load_copies(s,t);
    if (t->target && t->target->gives_way && t->target->in[0].of == t) keep_rows(s,t->target,t->at);
    for (unsigned k = 0; k < t->count; ++k) if (t->in[k].of->built) {
        if (t->in[k].of->built == 2) emit_moves(s,t->in[k].of,0);
        emit_moves(s,t->in[k].of,1);
    }
    if (t->kind == TERM_ADD && t->users.count == 1 && t->width > 1) { /* two varyings are loaded before the difference that selects one of them */
        Term *user = t->users.items[0];
        int varyings = term_is_choice(user) && user->color && !user->halved;
        for (unsigned k = 1; k < 3 && varyings; ++k) varyings = user->in[k].of->kind == TERM_INPUT && user->in[k].of->users.count == 1 && !user->in[k].unified && in_order(user->in+k,user->width);
        if (varyings) load_copies(s,user);
    }
    if (is_guarded(t) && !t->target->jump && t->kind == TERM_COPY && t->base == BASE_HALF && t->in[0].of->secondary) { /* it may lie in the registers of the variables that are loaded */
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
        owner->web = new_web(s,owner->direct && !s->early ? BANK_OUTPUT : parts && !inside ? BANK_NONE : mask_bank(s,owner,is_free(s,owner) || owner->within ? BANK_ANY : BANK_INTERNAL),term_is_mask(owner) && owner->width == 1 ? 2 : block_words(owner),owner);
        if (owner->direct && !s->early) owner->web->index = owner->first;
        if (owner->within && owner->web->bank == BANK_ANY) owner->web->half = 1;
        if (!s->p->cg->fragment && !s->early && !s->cg->hints.single && owner->web->bank == BANK_NONE && owner->split && !owner->stored && owner->width == 3 && !is_inside(owner) && lies_beside_vector(owner)) owner->web->bank = BANK_ANY; /* unless a pair needs it inside */
        if (owner->web->bank == BANK_INTERNAL) owner->web->host = host_of(s,owner,t);
        if (s->early && t == owner && t->kind == TERM_COPY && t->taken && t->width == 1) owner->web->even = 1; /* see move_odd */
        if (is_joined_operand(s,owner) && owner->web->bank == BANK_NONE) owner->web->either = 1; /* an operation that is issued with another one may compute them inside */
        owner->web->either |= (uint8_t)(owner->web->bank == BANK_NONE && s->p->cg->fragment && !s->early && t == owner && ((t->halved && t->kind == TERM_MAD && t->width > 2) || (t->paired && !is_half(t)) || meets_fraction(t)));
        if (!s->early && is_part(s,owner) && owner->users.count > 1 && !is_other_part(s,owner)) {
            owner->web->bank = BANK_ANY;
            owner->web->home = (uint16_t)(owner->first+1);
        }
        if (third_inside(owner)) {
            owner->rest = s->early ? new_web(s,BANK_NONE,1,owner) : owner->capped ? new_web(s,BANK_ANY,1,owner) : new_web(s,BANK_INTERNAL,4,owner);
            owner->rest->third = 1;
            if (owner->torn == 1) owner->web->words = 2; /* which is one pair among the others */
        }
    }
    if (t->target && owner->stored && shift && owner->kind != TERM_GUARD && owner->kind != TERM_SLOPES) emit_lanes(s,owner,(1u<<shift)-1); /* the lanes in front of it */
    else if (t->target && shift && s->p->cg->fragment && !s->early && owner->kind == TERM_JOIN && owner->base == BASE_FLOAT && owner->web && owner->web->bank != BANK_INTERNAL && !is_guarded(t)) {
        unsigned front = (1u<<shift)-1;
        if (same_source(owner,0)>>1 & 1 && shift > 1) front &= ~3u; /* a whole row follows the operation */
        emit_lanes(s,owner,front);
    }
    if (t->kind == TERM_COPY && t->direct && !is_half(t) && !term_is_widening(t)) { emit_copies(s,t); return; }
    if (t->spilled) {
        if (t->lends) load_whole(s,t->lends,t);
        emit_spilled(s,t);
        if (t->returns) hold_place(s,t);
        if (t->lends) t->lends->lent = 1;
        return;
    }
    if (t->kind == TERM_JOIN) {
        if (t->lends) load_lent(s,t);
        if (t->returns) hold_place(s,t);
        emit_lanes(s,t,is_gapped(t) && t->split ? 7 : 15);
        return;
    }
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
    if (parts) {
        if (follows_color(s,t)) { Use u = t->in[0]; t->in[0] = t->in[1]; t->in[1] = u; }
        q = pieces(t);
        if (t->falling == 2 && q.count == 2) { Piece x = q.item[0]; q.item[0] = q.item[1]; q.item[1] = x; }
    }
    else {
        q.count = 1;
        q.item[0].count = 0;
        for (unsigned l = 0; l < t->width; ++l) if (t->live>>l & 1) q.item[0].lane[q.item[0].count++] = (uint8_t)l;
    }
    int behind = 0;
    if (parts && !is_half(t)) for (unsigned i = 0; i < q.count && q.count < 4; ++i) {
        if (!mixes_third(t,q.item+i)) continue;
        memmove(q.item+i+2,q.item+i+1,(q.count-i-1)*sizeof *q.item);
        q.item[i+1] = (Piece){{q.item[i].lane[1]},1};
        q.item[i].count = 1;
        ++q.count;
        if (i == 1) { Piece x = q.item[0]; q.item[0] = q.item[1]; q.item[1] = x; behind = 1; }
        ++i;
    }
    if (parts && t->direct && t->first & 1 && !t->position && !s->p->cg->fragment && !s->early && q.count > 1 && !behind) { Piece x = q.item[0]; q.item[0] = q.item[1]; q.item[1] = x; } /* the lane behind the first one is written before it */
    if (t->first & 1 && !t->position && !s->p->cg->fragment && !s->early && parts && t->direct && !t->sparse && q.count == 2 && q.item[0].count == 2 && q.item[1].count == 1 && !behind && (adds_output(s,t) ? !t->in[2].unified || is_misaligned(t,q.item) : !pair_encodes(s,t,q.item))) { /* three single lanes, the first one behind the second */
        q.item[2] = (Piece){{q.item[0].lane[1]},1};
        q.item[0].count = 1;
        q.count = 3;
    }
    for (unsigned i = 0; i < q.count; ++i) {
        Piece *x = q.item+i;
        Web *to = owner->web;
        if (i == 1 && t->torn == 1 && t->kind == TERM_MAD && leads_pair(s,t)) { /* the variable comes first in the pair only */
            Use u = t->in[0];
            t->in[0] = t->in[1];
            t->in[1] = u;
        }
        if (adds_output(s,t)) { emit_sum(s,t,x,shift,to); continue; }
        for (unsigned k = 0; k < t->count && i+1 == q.count && !s->early; ++k) if (is_gapped(t->in[k].of) && t->in[k].of->web) emit_lanes(s,t->in[k].of,8); /* the last lane is copied in front of the half that reads it */
        if (s->torn && t == s->torn && i == 1) emit_term(s,s->alpha); /* the last lane comes before the third one */
        if (owner->rest && shift+x->lane[0] == 2) {
            emit_piece(s,t,x,0u-x->lane[0],owner->rest);
            if (t->torn == 1 && !(is_leaf(s,t->in[0].of) && is_leaf(s,t->in[1].of))) s->out->items[s->out->count-1].alone = 1;
            continue;
        }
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
            while (j < i && (t->taken || !equal_lanes(t,q.item+j,x))) ++j;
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
    keep_changed(s,t);
}

/* The rows a and b, of which a is the first one. */
static void emit_rows(Select *s, Term *a, Term *b) {
    int first = leads_both(a,b) && leads_both(b,a); /* a has the copy */
    Term *holder = first ? a : b, *other = first ? b : a, *x = holder->in[0].of;
    unsigned held = 0, taken = 0;
    for (unsigned l = 0; l < 4; ++l) {
        if (holder->in[l].of == x) held |= 1u<<l;
        else if (other->in[l].of == x) taken |= 1u<<l;
    }
    a->web = new_web(s,BANK_INTERNAL,4,a);
    b->web = new_web(s,BANK_INTERNAL,4,b);
    if (!first) emit_lanes(s,other,15&~taken);
    for (unsigned k = 0; k < 2; ++k) {
        Step *y = new_step(s,MOP_MOVE,x);
        y->web = k ? other->web : holder->web;
        y->mask = (uint8_t)(k ? taken : held|taken);
        y->in[0].used = 1;
        y->in[0].web = k ? holder->web : leaf_web(s,x);
        for (unsigned l = 0; l < 4; ++l) if (y->mask>>l & 1) y->in[0].lane[l] = (uint8_t)l;
        if (!k && first) emit_lanes(s,other,15&~taken);
    }
    other->web->done |= (uint8_t)taken;
    holder->web->done |= (uint8_t)held;
    emit_lanes(s,holder,15&~held);
}

static uint32_t last_reader(const Term *t) {
    uint32_t at = t->at;
    for (uint32_t i = 0; i < t->users.count; ++i) if (t->users.items[i]->kind != TERM_PACK && t->users.items[i]->kind != TERM_KEEP && !t->users.items[i]->secondary && t->users.items[i]->at > at) at = t->users.items[i]->at;
    return at;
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

/* The secondary program copies the first lane of a pair before it computes the second one. */
static void lead_copies(Select *s) {
    for (uint32_t i = 1; i < s->out->count; ++i) {
        Step *a = s->out->items+i-1, *b = s->out->items+i, *c = i+1 < s->out->count ? b+1 : NULL;
        if (c && a->term && c->term && a->web && a->web == c->web && a->mask == 1 && c->mask == 2 && !a->edge && !is_function(a->term) && b->op == MOP_RSQ && c->op == MOP_RCP && c->in[0].web == b->web && c->term->target && c->term->target->width == 2) { /* a root begins before the first lane */
            Step y = *a;
            *a = *b;
            *b = y;
            continue;
        }
        const Term *x = b->in[0].web ? b->in[0].web->term : NULL, *join = a->term ? a->term->target : NULL;
        if (!a->web || a->web != b->web || a->mask != 2 || b->mask != 1 || !join || join->width != 2 || b->op != MOP_MOVE || !x || !term_is_leaf(x)) continue;
        if (a->term->kind == TERM_ONE && x->width == 1) continue;
        Step y = *a;
        *a = *b;
        *b = y;
    }
}
/* Values whose lanes end up in a join are computed there. */
static int feeds_halves(const Select *s, const Term *t);
/* Whether everything else that reads the first lanes of a vector belongs to its last lane, which is put beside them. */
static int leads_vector(const Select *s, const Term *join, const Term *x) {
    if (!s->p->cg->fragment || s->early || join->web || (join->width == 4 && !join->inside && !feeds_halves(s,join)) || join->width < 3 || x->width+1u != join->width || (is_half(x) && is_half(join)) || x->stored || x->web) return 0;
    for (unsigned l = 0; l < x->width; ++l) if (join->in[l].of != x || join->in[l].lane[0] != l) return 0;
    const Term *last = join->in[x->width].of;
    if (is_leaf(s,last) || last == x) return 0;
    for (uint32_t i = 0; i < x->users.count; ++i) if (x->users.items[i] != join && !reaches(last,x->users.items[i])) return 0;
    return 1;
}
static void aim(Select *s, Term *join) {
    if (join->kind != TERM_JOIN || is_register(s,join)) return;
    for (unsigned l = 0; l < join->width; ++l) {
        Term *x = join->in[l].of;
        unsigned lane = join->in[l].lane[0], n = 0;
        if (is_leaf(s,x) || x->target || x->rooted || x->own || x->kind == TERM_JOIN || (x->users.count != 1 && x != s->alpha && !leads_vector(s,join,x)) || lane || join->in[l].negative || join->in[l].absolute) continue;
        while (l+n < join->width && n < x->width && join->in[l+n].of == x && join->in[l+n].lane[0] == n && !join->in[l+n].negative && !join->in[l+n].absolute) ++n;
        if (n != x->width) continue;
        for (unsigned k = 0; k < join->width; ++k) if ((k < l || k >= l+n) && join->in[k].of == x && join->in[k].lane[0] != LANE_NONE) n = 0; /* it is read in other places too */
        if (!n) continue;
        if (x->users.count != 1) { join->inside = 1; join->outside = 0; } /* the last lane reads the others there */
        x->target = join;
        x->shift = (uint8_t)l;
        if (s->alpha && x != s->alpha && join->in[3].of == s->alpha) x->split = 1; /* it is written beside the alpha */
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
/* Uniform lanes of which every two lie in a register pair, for products that outputs take. */
static int lies_in_pairs(const Term *t) {
    if (t->kind != TERM_JOIN || t->width != 4 || t->base != BASE_FLOAT || t->users.count != 1 || !term_is_pair(t->users.items[0]) || !t->users.items[0]->rooted || t->users.items[0]->width != 4) return 0;
    for (unsigned l = 0; l < 4; l += 2) {
        const Use *a = t->in+l, *b = a+1;
        if (a->of != b->of || a->lane[0] & 1 || b->lane[0] != a->lane[0]+1 || a->negative || b->negative || a->absolute || b->absolute || (a->of->kind != TERM_UNIFORM && !(a->of->secondary && a->of->kind == TERM_JOIN))) return 0;
    }
    return 1;
}
/* The other factor of such a vector is read by halves too. */
static int lies_beside_gap(const Term *t) {
    const Term *y = t->users.count == 1 ? t->users.items[0] : t;
    return t->kind == TERM_JOIN && t->width == 4 && t->base == BASE_FLOAT && term_is_pair(y) && y->width == 4 && y->rooted && is_gapped(y->in[y->in[0].of == t].of) && !is_gapped(t);
}
/* So is a number with a gap beside a uniform color that lies in the registers of an attribute. */
static int is_gap_beside(const Select *s, const Term *t) {
    const Term *y = t->users.count == 1 ? t->users.items[0] : t;
    return t->kind == TERM_JOIN && t->width == 4 && is_gapped(t) && term_is_pair(y) && y->rooted && joins_attribute(s,y->in[y->in[0].of == t].of);
}
/* An attribute with a uniform in its last lane beside another vector that is put together is loaded for the product. */
static int loads_attribute(const Term *t) {
    if (t->kind != TERM_JOIN || t->width != 4 || t->base != BASE_FLOAT || t->users.count != 1 || t->in[0].of->kind != TERM_INPUT || t->in[3].of->kind != TERM_UNIFORM) return 0;
    for (unsigned l = 0; l < 3; ++l) if (t->in[l].of != t->in[0].of || t->in[l].lane[0] != l) return 0;
    const Term *y = t->users.items[0];
    if (!term_is_pair(y) || y->width != 4 || !y->rooted) return 0;
    const Term *other = y->in[y->in[0].of == t].of;
    return other != t && other->kind == TERM_JOIN && !other->inside && !lies_in_pairs(other) && !is_gapped(other) && !other->secondary && other->in[3].of->kind == TERM_INPUT;
}
/* Whether a product with a matrix reads the lanes of t one by one. */
static int feeds_rows(const Term *t) {
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        for (unsigned k = 0; k < 2 && (y->kind == TERM_MUL || y->kind == TERM_MAD) && y->width == 4; ++k) if (y->in[k].of == t && is_even(y->in+k,4)) return 1;
    }
    return 0;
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
        if (!s->holds.items[i].by && !s->p->cg->fragment && !s->early) { /* or the operation whose result takes it, behind what is loaded for that */
            from = begin;
            while (from < s->out->count && s->out->items[from].term && is_leaf(s,s->out->items[from].term)) ++from;
        }
        Step *step = s->out->items+(from < s->out->count ? from : begin);
        if (!w) w = x->phantom;
        if (w && !step->ends[1]) step->ends[step->ends[0] != NULL] = w;
    }
}
/* Values that are read behind a texture access or a discard lie in unified registers. */
/* A vector for which an earlier attempt had no internal register. */
static int is_left_outside(const Select *s, const Term *t) {
    for (unsigned k = 0; k < s->cg->hints.outside; ++k) if (s->cg->hints.outs[k] == term_key(t)) return 1;
    return 0;
}
static int can_lie_outside(const Select *s, const Term *t) {
    return !is_leaf(s,t) && !t->target && !t->rooted && t->base == BASE_FLOAT && (term_is_pair(t) || t->kind == TERM_MAD || (t->width > 1 ? t->kind == TERM_JOIN : is_function(t) || t->kind == TERM_DOT)) && !t->web;
}
static void store_values(Select *s) {
    for (uint32_t i = 0; i < s->order.count && s->cg->hints.outside && !s->early; ++i) { /* it lies in registers like a variable, and what reads it loads it */
        Term *t = s->order.items[i];
        if (!is_left_outside(s,t) || !can_lie_outside(s,t)) continue;
        t->stored = t->split = 1;
        t->inside = 0;
        t->half = 0;
    }
    for (uint32_t p = 0; p < s->order.count; ++p) {
        if (!is_barrier(s->order.items[p])) continue;
        for (uint32_t i = 0; i < p; ++i) {
            Term *t = s->order.items[i], *x = home(t);
            int later = 0;
            if (x->stored || x->rooted || t->kind == TERM_KEEP || t->kind == TERM_PACK || t->kind == TERM_TEST) continue;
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
/* Whether the predicate has another value behind a label on the way that leads around the block. */
static int loses_test(const Select *s, uint32_t label, const Term *test) {
    const Term *set = NULL;
    for (uint32_t i = 0; i < label; ++i) {
        const Term *t = s->order.items[i];
        if (t->kind == TERM_TEST && t->guards) set = t;
        if (t->kind == TERM_JUMP && t->exit == s->order.items[label] && set != test) return 1;
    }
    return 0;
}
/* Whether the program can go from place p to place q. Every branch leads forward. */
static int leads_to(const Select *s, uint32_t p, uint32_t q) {
    const Term *exits[32];
    unsigned count = 0;
    int runs = 1;
    for (uint32_t i = p+1; i < q; ++i) {
        const Term *t = s->order.items[i];
        if (t->kind == TERM_LABEL) for (unsigned k = 0; k < count; ++k) runs |= exits[k] == t;
        if (t->kind != TERM_JUMP || !runs) continue;
        if (count == 32) return 1; /* too many to follow */
        exits[count++] = t->exit;
        if (!t->when) runs = 0;
    }
    return runs;
}
/* The register of lane l of a value, NULL when it has none. */
static const Web *register_of(const Select *s, const Term *t, unsigned l, int *lane) {
    int at = (int)l;
    for (; t->target && !is_register(s,t); t = t->target) at += t->shift;
    const Web *w = t->web;
    if (!w || w->half || w->parted) return NULL;
    for (; w->over; w = w->over) at += w->apart;
    *lane = at;
    return w;
}
/* The operation that has written what a term stands for. */
static const Term *written_by(const Term *t) { return t->viewed ? t->viewed : t->texel ? t->texel : t; }
/* Whether an operation in front of place j has loaded this internal copy already. */
static int is_loaded(const Select *s, const Web *copy, uint32_t j) {
    for (uint32_t i = 0; i < j && copy; ++i) for (unsigned k = 0; k < s->order.items[i]->count; ++k) if (s->order.items[i]->in[k].copy == copy) return 1;
    return 0;
}
/* No operation in front of a reader may have replaced the value that it reads. */
static void check_replaced(Select *s) {
    for (uint32_t j = 0; j < s->order.count && !s->early; ++j) {
        const Term *y = s->order.items[j];
        if (y->kind == TERM_GUARD || y->kind == TERM_JUMP || y->kind == TERM_LABEL) continue;
        for (unsigned k = 0; k < y->count; ++k) for (unsigned l = 0; l < term_reads(y); ++l) {
            const Use *u = y->in+k;
            int lane, other;
            const Web *w;
            if (u->lane[l] > LANE_W || is_loaded(s,u->copy,j) || !(w = register_of(s,u->of,u->lane[l],&lane))) continue;
            const Term *of = written_by(u->of);
            uint32_t begin = is_register(s,of) ? 0 : of->at+1;
            for (uint32_t i = begin; i < j; ++i) {
                const Term *z = s->order.items[i];
                if (z == of || z->kind == TERM_GUARD || z->kind == TERM_JUMP || z->kind == TERM_LABEL || z->kind == TERM_TEST || is_register(s,z) || !(s->jumps || is_guarded(z))) continue;
                if (is_guarded(z) && is_guarded(y) && z->when && y->when && z->when != y->when && z->target->in[0].of == y->target->in[0].of) continue;
                for (unsigned m = 0; m < z->width; ++m) {
                    if (register_of(s,z,m,&other) != w || other != lane) continue;
                    if (z->kind == TERM_COPY && written_by(z->in[0].of) == of && z->in[0].lane[m] == u->lane[l]) continue; /* it holds the same value */
                    if (leads_to(s,i,j)) avoid_guards(s,"internal error: a value is replaced before it is read");
                }
            }
        }
    }
}
/* An operation that is done by halves may not load a lane of the value that it changes once its first half has written it. */
static void check_halves(Select *s) {
    for (uint32_t j = 0; j < s->out->count && s->p->cg->fragment && !s->early; ++j) { /* nor may an operation read a lane that is only written behind it */
        const Step *y = s->out->items+j;
        for (unsigned k = 0; k < 3; ++k) {
            const Web *w = y->in[k].used ? y->in[k].web : NULL;
            unsigned lanes = 0, before = 0, behind = 0;
            if (!w || !w->term || is_register(s,w->term) || w->bank != BANK_NONE || w->over || y->op == MOP_BRANCH || y->op == MOP_LABEL) continue; /* a varying is there from the beginning */
            for (unsigned l = 0; l < 4; ++l) if (y->mask>>l & 1 && y->in[k].lane[l] <= LANE_W) lanes |= 1u<<y->in[k].lane[l];
            for (uint32_t i = 0; i < s->out->count; ++i) if (s->out->items[i].web == w) { if (i < j) before |= s->out->items[i].mask; else if (i > j) behind |= s->out->items[i].mask; }
            if (lanes & ~before & behind) avoid_guards(s,"internal error: a value is read before it is computed");
        }
    }
    for (uint32_t j = 1; j < s->out->count && s->p->cg->fragment && !s->early; ++j) {
        const Step *y = s->out->items+j;
        const Term *of = y->term;
        if (of && is_guarded(of) && (of->kind == TERM_MAD || term_is_pair(of)) && y->op != MOP_MOVE && y->op != MOP_OR && y->web) for (uint32_t i = 0; i < j; ++i) { /* the second half reads the value itself */
            const Step *x = s->out->items+i;
            if (x->web != y->web || x->term != of) continue;
            for (unsigned k = 0; k < 3; ++k) for (unsigned l = 0; l < 4; ++l)
                if (y->in[k].used && y->in[k].web == x->web && y->mask>>l & 1 && y->in[k].lane[l] <= LANE_W && x->mask>>y->in[k].lane[l] & 1) avoid_guards(s,"internal error: a value is replaced before it is read");
        }
        for (uint32_t n = j+1; !of && n < s->out->count; ++n) of = s->out->items[n].term; /* a load for the operation behind it */
        if (!of || !is_guarded(of) || (y->term && of->target->in[1].of != of) || y->op == MOP_BRANCH || y->op == MOP_LABEL) continue;
        for (uint32_t i = 0; i < j; ++i) {
            const Step *x = s->out->items+i;
            if (!x->web || x->web == y->web || !x->term || (y->term ? x->term == of || x->term->target != of->target : x->term != of)) continue;
            for (unsigned k = 0; k < 3; ++k) for (unsigned l = 0; l < 4; ++l)
                if (y->in[k].used && y->in[k].web == x->web && y->mask>>l & 1 && y->in[k].lane[l] <= LANE_W && x->mask>>y->in[k].lane[l] & 1) avoid_guards(s,"internal error: a value is replaced before it is read");
        }
    }
}
static void check_guards(Select *s) {
    const Term *test = NULL;
    for (uint32_t i = 0; i < s->order.count; ++i) {
        const Term *t = s->order.items[i];
        if (t->kind == TERM_LABEL && test && loses_test(s,i,test)) test = NULL;
        if (t->kind == TERM_TEST && t->guards && t->count == 3 && t->in[2].of != test) cg_fail(s->cg,NULL,"two conditions need the same predicate"); /* its first part is not the last one before it */
        if (t->kind == TERM_TEST && t->guards) test = t;
        if (t->kind == TERM_JUMP && t->when && t->guard != test) cg_fail(s->cg,NULL,"two conditions need the same predicate");
        if (!is_guarded(t) || !t->when || t->target->in[0].of == test) continue;
        if (s->cg->hints.settled) cg_fail(s->cg,NULL,"two conditions need the same predicate");
        s->cg->hints.unguarded = 1;
        cg_retry(s->cg);
    }
}
/* A texel that takes a lane of another one has nothing in its place that is read later. */
static void check_gathered(Select *s) {
    for (uint32_t i = 0; i < s->order.count; ++i) {
        const Term *t = s->order.items[i];
        if (!is_gathered(t)) continue;
        for (uint32_t j = i+1; j < s->order.count; ++j) {
            const Term *y = s->order.items[j], *before = y->after;
            while (before && before != t) before = before->after;
            for (unsigned k = 0; k < y->count && !before; ++k) for (unsigned l = 0; l < term_reads(y); ++l)
                if (y->in[k].of->web == t->web && y->in[k].lane[l] <= LANE_W && t->live>>y->in[k].lane[l] & 1) {
                    if (s->cg->hints.settled || !t->number || t->number > 32 || s->cg->hints.apart>>(t->number-1) & 1) cg_fail(s->cg,NULL,"a texel replaces lanes that are read later");
                    s->cg->hints.apart |= 1u<<(t->number-1);
                    cg_retry(s->cg);
                }
        }
    }
}
static int reads_of(const Term *t, const Term *x) {
    for (unsigned k = 0; k < t->count; ++k) if (t->in[k].of == x && !is_even(t->in+k,t->width)) return 1;
    return 0;
}
/* A varying that nothing else reads is overwritten where it is. */
static void place_guard(Select *s, Term *t) {
    Term *base = t->in[1].of, *x = t->in[2].of, *of = base->in[0].of;
    if (t->jump) return;
    unsigned written = 0, lanes = (unsigned)x->again<<x->shift;
    if (t->base == BASE_HALF || (lanes & 3 && lanes & 12 && x->live != 1)) return;
    int again = 0;
    for (unsigned k = 0; k < x->count; ++k) again = again || x->in[k].of == base;
    for (uint32_t i = 0; i < t->users.count && again; ++i) { /* one of two operands has to be loaded, and the variable is read twice */
        const Term *y = t->users.items[i];
        unsigned whole = 0;
        for (unsigned k = 0; k < y->count && y->count == 2 && t->width > 2 && !y->color; ++k) whole += y->in[k].of != t && is_leaf(s,y->in[k].of) && y->in[k].of->kind != TERM_LITERAL && !is_even(y->in+k,term_reads(y)) && !reads_of(x,y->in[k].of);
        if (whole) return;
    }
    if (t->inside || t->target || !readers_allow(s,t,0) || base->kind != TERM_COPY || of->kind != TERM_INPUT || !of->web || base->in[0].negative || base->in[0].absolute) return;
    int at = (int)base->in[0].lane[0], good = !((of->web->index+at) & 1);
    for (unsigned l = 0; l < t->width; ++l) good = good && base->in[0].lane[l] == at+l;
    for (uint32_t i = 0; i < of->users.count; ++i) good = good && (of->users.items[i]->at <= x->at || of->users.items[i] == t);
    for (unsigned k = 0; k < x->count && x->kind == TERM_DOT && x->width > 1; ++k) good = good && x->in[k].of != base && x->in[k].of != of;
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
    int factor = x->kind == TERM_MAD && x->in[1].of == base && !x->in[1].negative && !x->in[0].negative && is_leaf(s,x->in[0].of) && (is_uniform(x->in[0].of) || is_even(x->in,x->width));
    if (factor || (term_is_pair(x) && x->width > 2 && x->in[1].of == base && !x->in[0].negative && x->in[0].of->kind != TERM_LITERAL && is_leaf(s,x->in[0].of) && is_uniform(x->in[0].of) && x->in[0].of->users.count > 1)) { /* a loaded uniform */ /* the variable comes first where it lies */
        Use u = x->in[0];
        x->in[0] = x->in[1];
        x->in[1] = u;
    }
    move_out(s,t,0);
    move_out(s,base,0);
}
/* Lanes that a whole mad multiplies with vectors. */
static int is_mad_factor(const Term *t) {
    if (!t->paired || is_half(t)) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) if (t->users.items[i]->kind == TERM_MAD && t->users.items[i]->width > 2 && !is_half(t->users.items[i])) return 1;
    return 0;
}
/* A dot product of a vector of halves that another one reads as floats is one of floats too, because the vector lies in an internal register then. */
static void follow_format(Select *s, Term *t) {
    if (is_register(s,t) || t->kind != TERM_DOT || !t->half || t->width != 1 || t->color || t->secondary) return;
    for (unsigned k = 0; k < 2; ++k) {
        const Term *x = t->in[k].of;
        if (is_leaf(s,x) || x->secondary || !holds_half(s,x) || t->in[0].of == t->in[1].of) continue;
        for (uint32_t i = 0; i < x->users.count; ++i) {
            const Term *y = x->users.items[i];
            if (y == t || y->kind != TERM_DOT || y->half || y->in[0].of == y->in[1].of) continue;
            t->half = 0;
            t->formed = FORMED_FLOAT;
            return;
        }
    }
}
/* Two numbers side by side, one of them from a dot product of halves, which only an internal register takes as a float. */
static int holds_half_dot(const Term *t) {
    if (t->kind != TERM_JOIN || t->width != 2 || t->base != BASE_FLOAT) return 0;
    for (unsigned k = 0; k < 2; ++k) if (t->in[k].of->kind == TERM_DOT && is_half(t->in[k].of)) return 1;
    return 0;
}
/* Whether a texel would have to be copied for the operation that reads t from the unified registers. */
static int copies_sample(const Select *s, const Term *t) {
    if (!s->p->cg->fragment || s->early) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        for (unsigned k = 0; k < 2 && term_is_pair(y) && y->width == 4; ++k) if (y->in[k].of == t && y->in[1-k].of->kind == TERM_SAMPLE && is_leaf(s,y->in[1-k].of) && !holds_half(s,y->in[1-k].of) && legal(s,y,y->in[1-k].of)) return 1;
    }
    return 0;
}
/* A color with an alpha of its own, which is put together with the other lanes. */
static int gives_alpha(const Term *t) { return joins_alpha(t) && !(t->width == 4 && (t->in[0].lane[3] != LANE_1 || t->in[1].lane[3] != LANE_1)); }
/* An operation that took the place of others, which is not in the list, and a last lane that is copied beside the other ones. */
static int is_unlisted(const Term *t) {
    if (t->kind == TERM_JOIN) return t->width == 4 && is_constant_lane(t->in[3].of) && !is_constant_lane(t->in[0].of);
    return !t->sequence && t->torn != 2 && (term_is_pair(t) || t->kind == TERM_MAD) && !t->secondary && !t->abreast;
}
/* Two clamps of the same kind may become one operation. Whether they do depends on what stands between them, which is only known now. */
static void learn_clamps(Select *s) {
    Hints *h = &s->cg->hints;
    unsigned count[2] = {0}, inner = 0, n = 0;
    if (s->p->cg->fragment || s->early || h->clamped || h->single || h->settled) return;
    for (uint32_t i = 0; i < s->order.count; ++i) {
        const Term *t = s->order.items[i];
        if ((t->kind == TERM_MIN || t->kind == TERM_MAX) && (t->width == 1 || t->rooted)) { ++count[t->kind == TERM_MAX]; inner |= !t->rooted ? 1u<<(t->kind == TERM_MAX) : 0u; }
        n += (t->sequence > 0)+is_unlisted(t)+gives_alpha(t);
        if (t->sequence > 255) return;
    }
    if (!(count[0] > 1 && inner & 1) && !(count[1] > 1 && inner & 2)) return;
    if (n > COUNT(h->clamps)) return;
    for (uint32_t i = 0; i < s->order.count; ++i) {
        if (s->order.items[i]->sequence) h->clamps[h->clamped++] = (uint8_t)s->order.items[i]->sequence;
        if (is_unlisted(s->order.items[i])) h->clamps[h->clamped++] = 0;
        if (gives_alpha(s->order.items[i])) h->clamps[h->clamped++] = 0; /* it counts as two */
    }
    cg_retry(s->cg);
}
static void learn_texels(Select *s);
static void select_stream(Select *s) {
    if (s->p->cg->fragment && !s->early) {
        count_users(s);
        walk(s,note_widened);
        walk(s,view_lanes);
    }
    count_users(s);
    walk(s,move_sign);
    walk(s,fuse);
    count_users(s);
    walk(s,leave_rest);
    walk_up(s,pull_swizzle);
    walk(s,move_swizzle);
    walk(s,copy_fraction);
    if (s->p->cg->fragment && !s->early) {
        walk(s,note_placed);
    }
    walk(s,order_operands);
    walk(s,match_single);
    walk(s,choose_format);
    if (s->p->cg->fragment && !s->early) {
        count_users(s);
        walk(s,follow_format);
    }
    walk(s,extend_dot);
    walk(s,store_filled);
    walk(s,exchange_halves);
    walk(s,arrange_mad);
    walk(s,copy_swizzled);
    count_users(s);
    walk(s,share_one);
    walk(s,part_literal);
    count_users(s);
    hold_rows(s);
    walk(s,aim);
    if (!s->early) {
        add_packs(s);
        walk(s,read_packs);
        count_users(s);
        walk(s,leave_base);
        count_users(s);
    }
    sequence(s);
    learn_clamps(s);
    learn_texels(s);
    check_guards(s);
    check_gathered(s);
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
    if (s->p->cg->fragment && !s->early) for (uint32_t i = 0; i < s->order.count; ++i) build_vector(s,s->order.items[i]);
    for (uint32_t i = 0; i < s->order.count; ++i) {
        Term *t = s->order.items[i];
        if (!s->p->cg->fragment && !s->early && !t->rooted && !t->inside && !t->target && (lies_in_pairs(t) || lies_beside_gap(t) || is_gap_beside(s,t) || (t->kind == TERM_JOIN && t->beside_last && !t->secondary))) { /* like a variable */
            move_out(s,t,0);
            t->split = 1;
            continue;
        }
        if (!s->p->cg->fragment && !s->early && t == s->torn) { /* the sum reads it by parts as well */
            Term *x = t->users.items[0];
            if (x->rooted && !x->whole && has_parts(x)) x->direct = 1;
            if (readers_allow(s,t,0)) {
                move_out(s,t,0);
                t->split = 1;
            }
            else s->cg->hints.unsplit = s->cg->hints.changed = 1;
            continue;
        }
        if (!s->p->cg->fragment && !s->early && loads_attribute(t)) continue;
        if (!s->p->cg->fragment && !s->early && t->width == 2 && feeds_rows(t)) continue;
        if (t->rooted || t->inside || !(t->width == 2 || t->kind == TERM_JOIN) || t->target || spans(s,t) || is_wide_map(t) || is_matrix_operand(t) || is_mad_factor(t) || is_dotted(s,t) || !readers_allow(s,t,0)) continue;
        if (t->kind == TERM_MAX && feeds_shared(s,t)) continue; /* a joined clamp that such a number reads stays in an internal register */
        if (feeds_halves(s,t) || holds_half_dot(t)) continue;
        int outputs = 1; /* a whole operation prefers a wide operand in an internal register */
        for (uint32_t k = 0; k < t->users.count; ++k) outputs = outputs && t->users.items[k]->rooted && !is_dotted(s,t->users.items[k]);
        if (t->width > 2 && !outputs && !t->outside && (s->cg->hints.single || s->early || s->p->cg->fragment || !lies_beside_vector(t))) continue;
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
    for (uint32_t i = 0; i < s->order.count; ++i) hold_lanes(s,s->order.items[i]);
    place_roots(s);
    sort_leaves(s);
    release(s,0);
    for (uint32_t i = 0; i < s->order.count; ++i) { /* the other factors are read where they lie by now */
        Term *t = s->order.items[i];
        if (t->rooted || t->inside || t->target || !is_mad_factor(t) || !readers_allow(s,t,0)) continue;
        move_out(s,t,0);
        t->split = 1;
    }
    for (uint32_t i = 0; i < s->order.count; ++i) { /* the results of functions stay outside when no operand has to be copied for that */
        Term *t = s->order.items[i];
        if (t->kind == TERM_COPY && t->moves == 4) { move_out(s,t->in[0].of,0); t->in[0].of->split = 1; }
        if (t->rooted || t->target || !is_wide_map(t) || is_dotted(s,t) || !readers_allow(s,t,0) || copies_sample(s,t)) continue;
        move_out(s,t,0);
        t->split = 1;
    }
    for (uint32_t i = 0; i < s->order.count && s->p->cg->fragment && !s->early; ++i) { /* a dot product of three lanes reads one operand at least from an internal register, otherwise it would take four */
        Term *t = s->order.items[i];
        if (t->kind == TERM_DOT && t->lanes == 3 && t->in[0].unified && t->in[1].unified) t->in[0].unified = t->in[1].unified = 0;
    }
    for (uint32_t i = 0; i < s->order.count && !s->early; ++i) spill_row(s,s->order.items[i]);
    for (uint32_t i = 0; i < s->order.count && !s->p->cg->fragment && !s->early && !s->cg->hints.single; ++i) drop_attribute(s,s->order.items[i]);
    for (uint32_t i = 0; i < s->order.count && !s->p->cg->fragment && !s->early && !s->cg->hints.single; ++i) read_rows(s,s->order.items[i]);
    for (uint32_t i = 0; i < s->order.count && !s->p->cg->fragment && !s->early && !s->cg->hints.single; ++i) hold_register(s,s->order.items[i]);
    scan(s);
    s->finished = 1;
    for (uint32_t i = 0; i < s->order.count && !s->p->cg->fragment && !s->early && !s->cg->hints.single; ++i) hold_attribute(s,s->order.items[i]);
    if (s->failed) cg_fail(s->cg,NULL,"the expression needs too many registers");
    release(s,1);
    for (uint32_t i = 0; i < s->order.count; ++i) {
        Term *t = s->order.items[i];
        for (unsigned k = 0; k < t->count; ++k) if (is_leaf(s,t->in[k].of)) release_copies(s,t->in[k].of);
        if (t->halved && is_guarded(t) && !t->split && splits_guard(s,t)) { /* the other value lies there as well */
            Term *guard = t->target, *base = guard->in[1].of;
            t->split = base->split = guard->split = base->parted = 1;
            for (unsigned k = 0; k < 2 && is_even(t->in+2,t->width); ++k) if (is_leaf(s,t->in[k].of)) t->in[k].unified = 1;
            move_out(s,guard,0);
            move_out(s,base,0);
            move_out(s,t,0);
            continue;
        }
        if (t->halved && !t->direct && !term_is_choice(t) && is_inside(t) && !stays_inside(s,t) && readers_allow(s,t,0)) { move_out(s,t,0); t->split = 1; }
    }
    if (s->p->cg->fragment) for (uint32_t i = 0; i < s->order.count; ++i) { /* a texel of halves comes before a float when a copy of a texel is read beside it */
        Term *t = s->order.items[i];
        Use *a = t->in, *b = t->in+1, *c = t->in+2, x;
        if (t->kind != TERM_MAD || t->base != BASE_HALF || !t->half || t->width < 3 || is_leaf(s,a->of) || holds_half(s,a->of) || is_even(a,t->width) || a->absolute || b->absolute) continue;
        const Use *from = b->of->kind == TERM_COPY && !is_leaf(s,b->of) && b->of->half ? b->of->in : b;
        if (!is_leaf(s,from->of) || !is_texel(from->of) || !holds_half(s,from->of)) continue;
        if ((b->unified || from != b) && (c->unified || !is_leaf(s,c->of) || !is_texel(c->of))) continue;
        x = *a; *a = *b; *b = x;
        b->negative ^= a->negative;
        a->negative = 0;
    }
    for (uint32_t i = 0; i < s->order.count; ++i) lead_factor(s->order.items[i]);
    note_host(s);
    if (s->torn && !s->cg->hints.settled) for (uint32_t i = 0; i < s->torn->users.count; ++i) if (reads_inside(s->torn->users.items[i],s->torn) && !loads_other(s,s->torn->users.items[i],s->torn)) s->cg->hints.unsplit = s->cg->hints.changed = 1; /* its other lanes are loaded, and the alpha with them */
    for (uint32_t i = 0; i < s->order.count && s->p->cg->fragment; ++i) note_sign(s->order.items[i]);
    if (!s->p->cg->fragment && !s->early) for (uint32_t i = 0; i < s->order.count; ++i) { /* numbers keep vectors out of their register, except those of normalize */
        Term *t = s->order.items[i];
        if (!is_leaf(s,t) && t->width == 1 && t->base == BASE_FLOAT && !t->bytes && !t->secondary && !t->rooted && !t->target && !t->pack && !(t->kind == TERM_DOT && t->in[0].of == t->in[1].of) && t->kind != TERM_RSQ) t->shadow = 1;
    }
    if (s->p->cg->fragment) for (uint32_t i = 0; i < s->order.count; ++i) {
        Term *t = s->order.items[i];
        t->shadow = t->shadow || (!is_leaf(s,t) && t->width == 1 && t->base == BASE_FLOAT && !t->bytes && !t->secondary && (ends_vector(s,t) || is_shared_factor(t) || (spread_width(t) == 3 && !feeds_spread_number(t)) || (spread_width(t) == 4 && scales_colors(t))));
    }
    for (uint32_t i = 0; i < s->order.count; ++i) follow_first(s,s->order.items[i]);
    if (!s->early) move_parts(s);
    for (uint32_t i = 0; i < s->order.count; ++i) find_through(s,s->order.items[i]);
    for (uint32_t i = 0; i < s->order.count; ++i) {
        Term *t = s->order.items[i];
        lead_lanes(s,t);
        if (term_is_pair(t) && is_half(t) && is_copied_row(s,t->in[0].of) && is_copied_row(s,t->in[1].of) && !t->in[0].unified && !t->in[1].unified) share_row(t);
    }
    for (uint32_t i = 0; i < s->order.count && !s->early; ++i) lend_row(s,s->order.items[i]);
    for (uint32_t i = 0; i < s->order.count; ++i) {
        uint32_t begin = s->out->count;
        if (!s->p->cg->fragment && s->order.items[i]->target && s->order.items[i]->target->kind == TERM_GUARD) s->order.items[i]->target->web = leaf_web(s,s->order.items[i]->target->in[1].of->in[0].of); /* those of the attribute */
        for (Term *t = s->order.items[i]; t->target; t = t->target) if (t->target->kind == TERM_GUARD && t != t->target->in[1].of && t->target->in[1].of->kind == TERM_JOIN && !t->target->web) { /* a vector is changed where it lies, also by later selections */
            t->target->web = t->target->in[1].of->web;
            for (Term *y = t->target; y->target && y->target->kind == TERM_GUARD && y->target->in[1].of == y && !y->target->web; y = y->target) y->target->web = y->web;
        }
        emit_term(s,s->order.items[i]);
        if (begin < s->out->count) end_copies(s,i,begin);
        if (s->p->cg->fragment && is_guarded(s->order.items[i]) && s->order.items[i]->when && s->order.items[i]->target->stored && !s->order.items[i]->target->jump && s->out->count > 3) { /* every half is copied right before it is changed */
            Step *y = s->out->items+s->out->count-4;
            const Term *x = s->order.items[i], *base = x->target->in[1].of;
            if (base->kind == TERM_COPY && y[0].term == base && y[1].term == base && y[2].term == x && y[3].term == x && y[0].mask == 3 && y[1].mask == 12 && y[2].mask == 3 && (y[3].mask == 12 || y[3].mask == 4)) {
                Step z = y[1];
                y[1] = y[2];
                y[2] = z;
                copy_twins(s,y->web,(uint32_t)(y-s->out->items));
            }
        }
        if (!s->p->cg->fragment && s->order.items[i]->kind == TERM_COPY && s->order.items[i]->in[0].of->kind == TERM_GUARD && s->out->count > 3) { /* every half goes to the output at once */
            Step *y = s->out->items+s->out->count-4;
            const Term *x = s->order.items[i]->in[0].of->in[2].of;
            if (y[0].term == x && y[1].term == x && y[0].mask == 3 && y[2].term == s->order.items[i] && y[3].term == s->order.items[i] && y[2].mask == 3) {
                Step z = y[1];
                y[1] = y[2];
                y[2] = z;
                copy_twins(s,y[1].web,(uint32_t)(y-s->out->items));
            }
        }
        finish_part(s,s->order.items[i]);
        end_phantoms(s,i);
        if (s->order.items[i]->rooted && !is_copied_behind(s,s->order.items[i])) emit_root_copies(s,s->order.items[i],0,s->roots.count,0);
        for (uint32_t k = 0; k <= i && !s->p->cg->fragment && !s->early; ++k) if (is_copied_behind(s,s->order.items[k]) && last_reader(s->order.items[k]) == s->order.items[i]->at) emit_root_copies(s,s->order.items[k],0,s->roots.count,0);
    }
    for (uint32_t i = 0; i < s->order.count; ++i) { /* a selection and the value that it changes share their registers */
        const Term *t = s->order.items[i], *y = t->kind == TERM_GUARD ? t->in[1].of : NULL;
        const Web *w = t->kind == TERM_GUARD ? home((Term *)t)->web : NULL;
        if (t->kind == TERM_SAMPLE && t->target && t->target->kind == TERM_GUARD && (t->target->in[1].of == t || t->target->in[2].of == t) && t->web && home((Term *)t)->web && t->web != home((Term *)t)->web) cg_fail(s->cg,NULL,"internal error: a value lies in two places");
        if (y && (y->kind == TERM_GUARD || y->kind == TERM_JOIN) && w && ((y->web && y->web != w) || (t->web && t->web != w))) cg_fail(s->cg,NULL,"internal error: a value lies in two places");
    }
    check_replaced(s);
    check_halves(s);
    for (uint32_t i = 0; i < s->roots.count; ++i) emit_root_copies(s,s->roots.items[i].term,i,1,1);
    for (uint32_t i = 0; i < s->roots.count; ++i) if (s->roots.items[i].term->uniform) s->roots.items[i].term->web = s->roots.items[i].term->uniform;
    merge_copies(s);
    if (s->early && s->p->cg->fragment) lead_copies(s);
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
            for (uint32_t i = 0; i < s->levels.count && (k || s->p->cg->fragment) && !y; ++i) if (s->levels.items[i]->width == width && equal_uses(s->levels.items[i]->in,u,width) && (k || term_same_block(s->p,s->levels.items[i]->place,t->place))) y = s->levels.items[i];
            if (!y) {
                y = copy_of(s,u,width);
                y->secondary = (uint8_t)only_uniforms(u->of);
                *PUSH(s->cg,s->levels) = y;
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
/* Registers that the operands of halves need when the uniforms are still converted beside them. */
static unsigned packed_need(const Select *s, const Term *t) {
    unsigned high = 0, low = 0, count = 0;
    if (t->viewed) return packed_need(s,t->viewed);
    if (t->kind == TERM_LITERAL || t->kind == TERM_UNIFORM || t->secondary) return is_packed_row(t);
    if (term_is_leaf(t) || completes_texel(t)) return 1;
    for (unsigned k = 0; k < t->count; ++k) {
        const Term *x = seen(t->in[k].of);
        unsigned n, j = 0;
        while (j < k && seen(t->in[j].of) != x) ++j;
        if (j < k || (x->users.count > 1 && !x->secondary && x->kind != TERM_LITERAL && x->kind != TERM_UNIFORM)) continue; /* it is there already */
        n = packed_need(s,x);
        if (!count++ || n < low) low = n;
        if (n > high) high = n;
    }
    if (t->under) {
        unsigned n = packed_need(s,t->under);
        if (n > high) high = n;
    }
    return !count ? 1 : count == 1 ? high : high+(high == low);
}
static void find_early(Select *main, Select *early, Term *t);
/* Conversions follow the evaluation of the operation: those that several operations read, then the operand that needs more
 * registers. */
/* With a search only the values that several operations read. */
static void find_packed(Select *main, Select *early, Term *t, const Search *shared) {
    Term *kids[4];
    unsigned need[4], n = 0;
    if (t->viewed) t = t->viewed;
    if (term_is_leaf(t) || t->issued) return;
    if (shared && !enters(visit_of(t),*shared,0)) return;
    if (t->under) find_packed(main,early,t->under,shared);
    if (t->base != BASE_HALF || t->secondary) { if (!shared || (t->secondary && t->users.count > 1)) find_early(main,early,t); return; }
    int best = fused_operand(main,t);
    for (unsigned k = 0; k < t->count+(unsigned)(best >= 0); ++k) {
        Term *x = best < 0 ? t->in[t->reversed && t->count == 2 ? 1-k : k].of : k == 2 ? t->in[!best].of : t->in[best].of->in[k].of;
        unsigned v = packed_need(main,x), j = n++;
        for (; j > 0 && need[j-1] < v; --j) { need[j] = need[j-1]; kids[j] = kids[j-1]; }
        need[j] = v;
        kids[j] = x;
    }
    for (unsigned k = 0; k < n; ++k) {
        if (kids[k]->secondary && !kids[k]->reader) kids[k]->reader = t;
        find_packed(main,early,kids[k],shared);
    }
    if (shared) return;
    t->issued = 1;
    *PUSH(main->cg,main->found) = t;
}
/* Everything below t, through the values of the secondary program as well. */
static void gather_all(Select *s, Term *t) {
    if (t->issued) return;
    t->issued = 1;
    t->readers = 0;
    t->old_product = NULL;
    *PUSH(s->cg,s->found) = t;
    if (t->viewed) gather_all(s,t->viewed);
    if (t->under) gather_all(s,t->under);
    if (!term_is_leaf(t)) for (unsigned k = 0; k < t->count; ++k) gather_all(s,t->in[k].of);
}
/* The product that will join the sum t of the secondary program, or -1. */
static int uniform_product(const Term *t) {
    for (int k = 2; k-- > 0 && t->kind == TERM_ADD && !t->unfused;) {
        const Term *m = t->in[k].of;
        if (m->kind == TERM_MUL && m->secondary && m->readers == 1 && !t->in[k].absolute && m->width == t->width) return k;
    }
    return -1;
}
/* Registers that a uniform value needs (Sethi and Ullman), where every operand with one reader needs one. */
static unsigned uniform_need(const Term *t, int shared) {
    unsigned low = 0, high = 0, n = 0;
    int best = uniform_product(t);
    for (unsigned k = t->old_product ? 2 : 0; k < t->count+(unsigned)(best >= 0); ++k) { /* a product with other readers does not count */
        const Use *u = best < 0 ? t->in+k : k == 2 ? t->in+!best : t->in[best].of->in+k;
        const Term *x = u->of;
        unsigned j = 0, value;
        for (; j < k; ++j) if ((best < 0 ? t->in+j : j == 2 ? t->in+!best : t->in[best].of->in+j)->of == x) break;
        if (j < k || (x->readers != 1 && x->kind != TERM_LITERAL)) continue;
        value = x->kind == TERM_LITERAL ? 0 : term_is_leaf(x) ? 1 : uniform_need(x,shared);
        if (!n || value < low) low = value;
        if (!n || value > high) high = value;
        ++n;
    }
    if (!n && shared) return 2; /* variables that others read as well are values of their own */
    return n < 2 ? high ? high : 1 : high+(high == low);
}
/* The order of the main program is found before the uniform values leave it. A varying needs one register more there than a
 * uniform, so that this one is left out of both. */
static void note_weights(Select *s) {
    uint32_t first = s->found.count;
    for (uint32_t i = 0; i < s->tops.count; ++i) gather_all(s,s->tops.items[i]);
    for (uint32_t i = first; i < s->found.count; ++i) {
        Term *t = s->found.items[i];
        t->issued = 0;
        for (uint32_t k = first; k < s->found.count && t->secondary && t->kind == TERM_MAD && t->product; ++k) {
            Term *y = s->found.items[k];
            if (y->kind == TERM_MUL && y->secondary && y->place == t->product) t->old_product = y;
        }
        if (t->old_product) ++t->old_product->readers;
        if (!term_is_leaf(t)) for (unsigned k = t->old_product ? 2 : 0; k < t->count; ++k) {
            unsigned j = 0;
            while (j < k && t->in[j].of != t->in[k].of) ++j;
            t->in[k].of->readers += j == k;
        }
    }
    for (uint32_t i = first; i < s->found.count; ++i) {
        Term *t = s->found.items[i];
        if (!s->p->cg->fragment && t->kind == TERM_JOIN && t->width == 2 && t->secondary && t->beside_last && !term_is_leaf(t->in[0].of)) t->weighs = (uint8_t)(uniform_need(t->in[0].of,1)-1); /* like the color whose last lanes it has */
        if (!s->p->cg->fragment && t->kind == TERM_JOIN) continue; /* see pair_uniforms */
        t->weighs = 0;
        if (t->secondary && t->base != BASE_HALF && (term_is_pair(t) || t->kind == TERM_MAD || (!s->p->cg->fragment && (is_function(t) || t->kind == TERM_ONE))))
            t->weighs = (uint8_t)(uniform_need(t,!s->p->cg->fragment)-1);
    }
    s->found.count = first;
}
/* The operands of t in the order of their evaluation, uniform ones among them. */
static unsigned evaluated_kids(Select *s, const Term *t, Term **kids) {
    int best = fused_operand(s,t), value[5];
    unsigned n = 0, count = t->count+(unsigned)(best >= 0);
    if (!term_is_pair(t) && t->kind != TERM_MAD) return ordered_kids(s,t,kids);
    for (unsigned k = 0; k < count; ++k) {
        Term *x = seen(best < 0 ? t->in[evaluated(t,k)].of : k == 2 ? t->in[!best].of : t->in[best].of->in[k].of);
        unsigned j = 0;
        while (j < n && kids[j] != x) ++j;
        if (j < n || term_is_leaf(x)) continue;
        int v = x->secondary ? best < 0 && joins_sum(t,evaluated(t,k)) ? 0 : x->weighs : is_register(s,x) ? 0 : x->kind == TERM_JOIN && is_mapped(x) && x->width > 1 && !term_is_leaf(x->in[0].of->in[0].of) ? 2 : label_read(s,t,x);
        for (j = n++; j > 0 && (value[j-1] < v || (value[j-1] == v && kids[j-1]->secondary && kids[j-1]->width == 1 && x->width > 1)); --j) { /* one lane for all is the second operand */
            kids[j] = kids[j-1];
            value[j] = value[j-1];
        }
        kids[j] = x;
        value[j] = v;
    }
    return n;
}
static void find_early(Select *main, Select *early, Term *t) {
    if (t->viewed) { find_early(main,early,t->viewed); return; }
    if (term_is_leaf(t) || t->issued) return;
    if (t->under) find_early(main,early,t->under);
    if (t->base == BASE_HALF && !t->secondary && !main->samples && main->p->cg->fragment && !term_is_widening(t)) {
        Search q = new_search(t);
        find_packed(main,early,t,&q);
        find_packed(main,early,t,NULL);
        return;
    }
    t->issued = 1;
    *PUSH(main->cg,main->found) = t;
    if (term_is_widening(t)) {
        if (t->in[0].of->secondary ? t->moves == 4 : t->in[0].of->kind == TERM_GUARD) find_early(main,early,t->in[0].of);
        return;
    }
    if (t->secondary && t->aside) {
        for (unsigned k = 0; k < t->count; ++k) find_early(main,early,t->in[k].of);
        *PUSH(main->cg,main->aside) = t;
        return;
    }
    if (t->secondary) { add_root(early,t,early->tops.count,0); return; }
    if (t->kind == TERM_GUARD && t->leave) find_early(main,early,t->in[1].of);
    if (main->samples || main->p->cg->fragment) { /* in the order of evaluation */
        Term *kids[5];
        unsigned n = main->samples ? ordered_kids(main,t,kids) : evaluated_kids(main,t,kids);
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
        int shared = x->op == MOP_MOVE && w && x->in[0].web == w && x->mask == 12 && !w->choice && !(x->term && x->term->spread);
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
    if (x->half && term_is_pair(x) && x->in[0].absolute && !x->in[1].absolute && !is_leaf(s,x->in[0].of) && is_leaf(s,x->in[1].of)) { Use a = x->in[0]; x->in[0] = x->in[1]; x->in[1] = a; return x; }
    if (x->count < 2 || x->kind == TERM_JOIN || !is_leaf(s,x->in[0].of) || !is_leaf(s,x->in[1].of)) return x;
    Use a = x->in[0];
    if (x->kind == TERM_MAD && has_constant(&a,x->width)) return x; /* a copy selects them */
    if (a.negative || a.absolute ? !x->in[1].negative : !(!x->half && !t->half && a.of->base == BASE_FLOAT && has_constant(&a,x->width)) && !fits(cg_second_swizzles,&a,(1u<<term_reads(x))-1)) { x->in[0] = x->in[1]; x->in[1] = a; }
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
        *u = (Use){y,{0,1,2,3},u->negative,u->absolute,0,0,0,0,NULL,0,0};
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
    if (!plain || t->pooled) return;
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
        for (unsigned l = 0; l < join->width; ++l) lanes[l] = group>>l & 1 ? (Ref){y,(uint8_t)l,0,0,0,0} : (Ref){join->in[l].of,join->in[l].lane[0],join->in[l].negative,join->in[l].absolute,0,0};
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
        for (unsigned l = 0; l < join->width; ++l) lanes[l] = (Ref){join->in[l].of,join->in[l].lane[0],join->in[l].negative,join->in[l].absolute,0,0};
        for (unsigned l = 0, n; l < join->width; l += n) {
            n = 1;
            if (!lanes[l].negative || lanes[l].of->kind == TERM_LITERAL || !is_leaf(s,lanes[l].of)) continue;
            while (l+n < join->width && lanes[l+n].of == lanes[l].of && lanes[l+n].negative && lanes[l+n].absolute == lanes[l].absolute) ++n;
            Use u = term_use(s->p,lanes+l,n);
            Term *y = copy_of(s,&u,n);
            y->in[0].unified = 0;
            for (unsigned i = 0; i < n; ++i) lanes[l+i] = (Ref){y,(uint8_t)i,0,0,0,0};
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
        if ((u->of->kind != TERM_UNIFORM && !(u->of->kind == TERM_JOIN && u->of->secondary)) || u->of->base != BASE_FLOAT || !loads_swizzled(x,k) || fits("xyxy",u,15)) continue;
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
static int behind_literal(const Term *t) { return t->kind == TERM_LITERAL || (t->count == 1 && !term_is_leaf(t) && behind_literal(t->in[0].of)); }
static int finds_choice(const Select *s, const Term *t, unsigned depth, Search q) {
    if (is_register(s,t) || t->viewed || !depth) return 0;
    if (term_is_choice(t)) return 1;
    if (!enters(visit_of(t),q,depth)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (finds_choice(s,t->in[k].of,depth-1,q)) return 1;
    return 0;
}
static int holds_choice(const Select *s, const Term *t, unsigned depth) { return finds_choice(s,t,depth,new_search(t)); }
static void visit_halves(Select *s, Term *t, unsigned *n);
static int has_several_users(const Select *s, const Term *t);
static unsigned need_of(Select *s, const Term *t, const Term *user);
static int lies_below(const Select *s, const Term *t, const Term *x, unsigned depth, Search q) {
    if (t == x) return 1;
    if (term_is_leaf(t) || !depth) return 0;
    if (!enters(visit_of(t),q,depth)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (lies_below(s,seen(t->in[k].of),x,depth-1,q)) return 1;
    return 0;
}
static int is_below(const Select *s, const Term *t, const Term *x, unsigned depth) { return lies_below(s,t,x,depth,new_search(t)); }
static int is_view(const Term *y, const Term *t);
/* An operation reads the texel t, and not only the color. */
static int has_reader(const Term *t) {
    for (uint32_t i = 0; i < t->users.count; ++i) if (!is_view(t->users.items[i],t) && !(t->users.items[i]->color && t->users.items[i]->kind == TERM_COPY) && t->users.items[i]->kind != TERM_JOIN) return 1;
    return 0;
}
/* Halves with several users in the order of the source, those of one value or all. */
static void number_where(Select *s, const Term *t, int shared, unsigned base, unsigned *n) {
    const Program *p = s->p;
    for (;;) {
        const Term *next = NULL;
        for (uint32_t i = 0; i < p->queries.count; ++i) {
            const Query *q = p->queries.items+i;
            if (!q->number && q->term->base == base && (!shared || has_several_users(s,q->term) || (base == BASE_HALF && s->color && q->term->web == s->color && has_reader(q->term))) && (!t || is_below(s,t,q->term,16)) && (!next || q->term->place < next->place)) next = q->term;
        }
        if (!next) return;
        number_query(s,next,n);
    }
}
static void number_shared(Select *s, const Term *t, unsigned *n) { number_where(s,t,1,BASE_HALF,n); }
/* The values of a selection by one lane keep their order. */
static void number_below(Select *s, const Term *t, unsigned base, unsigned *n) { number_where(s,t,0,base,n); }
/* Whether t reads a varying that is not the coordinate of a lookup. */
static int finds_varying(const Select *s, const Term *t, Search q) {
    if (t->kind == TERM_INPUT) {
        for (uint32_t i = 0; i < s->p->queries.count; ++i) if (s->p->queries.items[i].input == t->leaf) return 0;
        return 1;
    }
    if (!enters(visit_of(t),q,0)) return 0;
    for (unsigned k = 0; k < t->count && !term_is_leaf(t); ++k) if (finds_varying(s,t->in[k].of,q)) return 1;
    return 0;
}
static int reads_varying(const Select *s, const Term *t) { return finds_varying(s,t,new_search(t)); }
/* A selection between constants whose condition reads no such varying is evaluated like other operations. */
static int finds_constants(const Select *s, const Term *t, unsigned depth, Search q) {
    if (is_leaf(s,t) || !depth) return 0;
    if (term_is_choice(t)) return only_uniforms(t->in[1].of) && only_uniforms(t->in[2].of) && behind_literal(t->in[1].of) && behind_literal(t->in[2].of) && !reads_varying(s,t->in[0].of);
    if (!enters(plain_of(t),q,depth)) return 1;
    for (unsigned k = 0; k < t->count; ++k) if (holds_choice(s,t->in[k].of,depth-1) && !finds_constants(s,t->in[k].of,depth-1,q)) return 0;
    return 1;
}
static int chooses_constants(const Select *s, const Term *t, unsigned depth) { return finds_constants(s,t,depth,new_search(t)); }
static void visit_floats(Select *s, Term *t, unsigned *n);
/* How often the operations below t read the texel x. */
static unsigned count_reads(const Select *s, const Term *t, const Term *x, unsigned depth) {
    unsigned n = 0;
    if (!depth || is_leaf(s,t)) return 0;
    for (unsigned k = 0; k < t->count; ++k) n += t->in[k].of == x ? 1 : count_reads(s,t->in[k].of,x,depth-1);
    return n;
}
static unsigned count_operations(const Select *s, const Term *t, unsigned depth) {
    unsigned n = 1;
    if (!depth || is_leaf(s,t)) return 0;
    for (unsigned k = 0; k < t->count; ++k) {
        unsigned j = 0;
        while (j < k && t->in[j].of != t->in[k].of) ++j;
        if (j == k) n += count_operations(s,t->in[k].of,depth-1);
    }
    return n;
}
/* Computed operands come before others. */
static void visit_below(Select *s, Term *t, unsigned *n, Search q) {
    if (!enters(issue_of(t),q,0)) return;
    for (unsigned k = 0; k < t->count && !is_leaf(s,t); ++k) if (!is_leaf(s,t->in[k].of)) visit_below(s,t->in[k].of,n,q);
    visit_floats(s,t,n);
}
static void visit_inner(Select *s, Term *t, unsigned *n) { visit_below(s,t,n,new_search(t)); }
/* The texels of a selection that every lane decides for itself: first those of values that need several registers, then the ones that are read more often. */
static int visit_lanes(Select *s, Term *t, unsigned *n) {
    if (!term_is_choice(t) || t->masked || t->width < 3 || t->base != BASE_FLOAT || t->in[0].of->width == 1 || is_even(t->in,t->width) || s->blocks || s->bounded || s->near) return 0;
    unsigned need[3] = {0,0,0};
    for (unsigned k = 1; k < 3; ++k) {
        const Term *x = t->in[k].of;
        if (is_leaf(s,x) && t->in[3-k].of->kind == TERM_LITERAL) return 0;
        if (!is_leaf(s,x)) need[k] = need_of(s,x,t);
    }
    unsigned first = need[2] > need[1] || (need[2] == need[1] && count_operations(s,t->in[2].of,8) > count_operations(s,t->in[1].of,8)) ? 2 : 1;
    if (need[first] > 1) visit_inner(s,t->in[first].of,n);
    if (need[3-first] > 1) visit_inner(s,t->in[3-first].of,n);
    for (;;) {
        Term *next = NULL;
        unsigned most = 0;
        for (uint32_t i = 0; i < s->p->queries.count; ++i) {
            const Query *q = s->p->queries.items+i;
            unsigned reads = q->number || q->term->base != BASE_FLOAT ? 0 : count_reads(s,t,q->term,8);
            if (reads > most || (reads && reads == most && q->term->place < next->place)) { most = reads; next = q->term; }
        }
        if (!next) return 1;
        number_query(s,next,n);
    }
}
static void visit_floats(Select *s, Term *t, unsigned *n) {
    if (t->kind == TERM_QUERY && t->base == BASE_FLOAT) number_query(s,t,n);
    if (t->viewed) { visit_floats(s,t->viewed,n); return; }
    if (is_register(s,t) || t->label == VISITED) return;
    t->label = VISITED;
    if (visit_lanes(s,t,n)) return;
    const Term *x = ordered_copy(s,t);
    if (t->base == BASE_FLOAT && t->kind != TERM_JOIN && !term_is_choice(t)) for (unsigned k = 0; k < x->count; ++k) { /* selections come first */
        Term *y = x->in[k].of;
        if (term_is_choice(y) && y->half && !is_register(s,y)) { number_shared(s,y,n); visit_halves(s,y,n); }
        else if (holds_choice(s,y,8) && !chooses_constants(s,y,8)) visit_floats(s,y,n);
    }
    if (t->masked) {
        visit_floats(s,t->in[0].of,n);
        number_below(s,t,BASE_FLOAT,n);
    }
    for (unsigned k = 0; k < 2 && x->kind == TERM_MAD && is_texel(x->in[2].of); ++k) /* a texel that a factor is computed from comes before the other factor */
        if (!is_leaf(s,x->in[k].of) && is_leaf(s,x->in[2].of) && is_below(s,x->in[k].of,x->in[2].of,8)) visit_floats(s,x->in[2].of,n);
    for (unsigned turn = 0; turn < 4; ++turn) for (unsigned k = 0; k < x->count; ++k) {
        Term *y = x->in[t->kind == TERM_JOIN && t->gathered != GATHER_TEXELS ? x->count-1-k : k].of;
        int row = t->kind != TERM_JOIN && t->kind != TERM_PACK && !is_wide_map(y) && (y->kind == TERM_JOIN || (is_leaf(s,y) && y->kind != TERM_LITERAL && has_constant(x->in+k,t->width))), behind = 0;
        for (unsigned j = 0; j < x->count && row; ++j) /* a row comes behind what needs more registers */
            behind = behind || (j != k && !is_leaf(s,x->in[j].of) && (y->kind == TERM_JOIN || !has_constant(x->in+j,t->width)) && need_of(s,x->in[j].of,t) > (is_leaf(s,y) ? 1u : need_of(s,y,t)));
        if (term_is_choice(y) && y->half && !is_register(s,y)) continue; /* with the halves */
        if (t->kind == TERM_JOIN && joins_reader(s,t,y)) continue;
        if ((behind ? 3u : t->kind == TERM_JOIN || is_wide_map(y) ? 0u : is_leaf(s,y) && !(row && t->kind == TERM_MAD) ? 1u : 2u) == turn) visit_floats(s,y,n);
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
/* A color with an alpha of its own whose lanes read one computed value: its texel is fetched first when the alpha is a product with it,
 * and behind the other texels of a multiply-add when it is the alpha. */
static void number_color(Select *s, Term *t, unsigned *n) {
    if (is_register(s,t)) return;
    for (unsigned k = 0; k < t->count && t->kind != TERM_JOIN; ++k) if (t->kind == TERM_PACK || (t->kind == TERM_COPY && t->color)) number_color(s,t->in[k].of,n);
    if (t->kind != TERM_JOIN || t->width != 4 || t->base != BASE_FLOAT) return;
    Term *a = t->in[3].of, *x = t->in[0].of;
    Term *g = a->kind == TERM_MUL && a->width == 1 ? a->in[0].of : a;
    if (is_leaf(s,g) || g->width != 4 || g->users.count < 2 || !(term_is_pair(g) || g->kind == TERM_MAD) || only_uniforms(g) || x->kind == TERM_JOIN || x->width != 3) return;
    if (a != g) {
        if (g->kind == TERM_MUL && is_texel(a->in[1].of)) visit_floats(s,g,n);
        return;
    }
    if (x->kind != TERM_MAD) return;
    for (unsigned k = 0; k < 2 && x->in[2].of == g; ++k) if (!is_leaf(s,x->in[k].of) && (x->in[k].of->old_product == g || is_below(s,x->in[k].of,g,8))) { visit_floats(s,x->in[k].of,n); return; }
    for (unsigned k = 0; k < 3; ++k) if (x->in[k].of == g) for (unsigned i = 0; i < 3; ++i) if (is_texel(x->in[i].of) || (x->in[i].of != g && !is_leaf(s,x->in[i].of) && x->in[i].of->users.count == 1)) visit_floats(s,x->in[i].of,n);
}
static int is_moved_half(const Term *t) { return t->kind == TERM_COPY && t->base == BASE_HALF && (t->moves == 1 || t->moves == 2); }
/* Whether a selection reads another lane of t than the first, which counts as a value of its own. */
static int is_view(const Term *y, const Term *t) {
    if (y->branch || is_moved_half(y)) return 1;
    if (!term_is_choice(y) || y->width > 1) return 0;
    for (unsigned k = 0; k < 3; ++k) if (y->in[k].of == t && !y->in[k].lane[0]) return 0;
    return 1;
}
static unsigned direct_users(const Select *s, const Term *t) {
    unsigned n = 0;
    for (uint32_t i = 0; i < t->users.count; ++i) n += !is_view(t->users.items[i],t) && !joins_reader(s,t->users.items[i],t);
    return n;
}
/* The registers that t needs when every texel and varying takes one (Sethi and Ullman). */
static unsigned measure_operand(Select *s, const Term *t, const Term *user, Search q) {
    unsigned list[4], n = 0, most = 0;
    if (t->kind == TERM_LITERAL || t->kind == TERM_UNIFORM || t->secondary) return 0;
    if (is_leaf(s,t)) return is_view(user,t) || direct_users(s,t) < 2;
    if (is_moved_half(t)) return t->users.count < 2;
    if (is_visited(visit_of(t),q)) return visit_of(t)->depth;
    for (unsigned k = 0; k < t->count; ++k) {
        unsigned j = 0, need;
        if (term_is_choice(t)) {
            Ref x = origin_of(t->in+k);
            for (; j < k; ++j) { Ref y = origin_of(t->in+j); if (x.of == y.of && x.lane == y.lane) break; }
        } else while (j < k && t->in[j].of != t->in[k].of) ++j;
        if (j < k) continue;
        need = measure_operand(s,t->in[k].of,t,q);
        for (j = n++; j > 0 && list[j-1] < need; --j) list[j] = list[j-1];
        list[j] = need;
    }
    for (unsigned k = 0; k < n; ++k) if (list[k] && list[k]+k > most) most = list[k]+k;
    note_visit(visit_of(t),q,NULL,most);
    return most;
}
static unsigned need_of(Select *s, const Term *t, const Term *user) { return measure_operand(s,t,user,new_search(t)); }
/* Texels that stay halves: the operand that needs more registers first. */
static void visit_halves(Select *s, Term *t, unsigned *n) {
    if (t->kind == TERM_QUERY) number_query(s,t,n);
    if (t->viewed) { visit_halves(s,t->viewed,n); return; }
    if (is_register(s,t) || t->label == VISITED) return;
    t->label = VISITED;
    int mixed = term_is_pair(t) && !t->in[0].negative && is_leaf(s,t->in[0].of) && is_leaf(s,t->in[1].of) && (has_constant(t->in,t->width) || has_constant(t->in+1,t->width)); /* some lanes of the color */
    const Term *x = mixed ? t : ordered_copy(s,t);
    unsigned need[4], done = 0;
    if (t->kind == TERM_GUARD) { /* the operation comes before a texel that it replaces, but not when both values are returned */
        int first = t->returned || t->in[1].of->kind != TERM_COPY;
        visit_halves(s,t->in[0].of,n);
        visit_halves(s,t->in[first ? 1 : 2].of,n);
        visit_halves(s,t->in[first ? 2 : 1].of,n);
        return;
    }
    if (t->kind == TERM_JOIN) {
        for (unsigned k = t->count; k-- > 0;) visit_halves(s,t->in[t->gathered == GATHER_TEXELS ? t->count-1-k : k].of,n);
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
static int has_several_users(const Select *s, const Term *t) {
    const Term *first = NULL;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if (is_moved_half(y) && y->users.count > 1) return 1;
        if (is_view(y,t) || joins_reader(s,y,t)) continue;
        if (y->gathers && !is_register(s,y)) return 1;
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
static int joins_texels(const Term *t) {
    for (unsigned k = 0; k < t->count; ++k) if (t->in[k].of->kind == TERM_JOIN && t->in[k].of->gathered >= GATHER_TEXELS) return 1;
    return 0;
}
/* What both lanes of a value of halves are computed from comes before the readers of single lanes. */
static void visit_pairs_below(Select *s, Term *t, unsigned *n, Search q) {
    if (t->label == VISITED || is_register(s,t)) return;
    if (t->paired && t->base == BASE_HALF && !joins_texels(t)) { visit_halves(s,t,n); return; }
    if (!enters(issue_of(t),q,0)) return;
    for (unsigned k = 0; k < t->count; ++k) visit_pairs_below(s,t->in[k].of,n,q);
}
static void visit_pairs(Select *s, Term *t, unsigned *n) { visit_pairs_below(s,t,n,new_search(t)); }
/* Values with several readers are computed in front of the others, and so is what a fraction reads twice. */
static void find_shared(Select *s, Term *t, TermList *found) {
    if (t->label == VISITED || is_register(s,t)) return;
    t->label = VISITED;
    for (unsigned k = 0; k < t->count; ++k) find_shared(s,seen(t->in[k].of),found);
    if (t->users.count > 1 && !is_leaf(s,t) && !term_is_choice(t)) *PUSH(s->cg,*found) = t;
}
/* The registers that a row of the color needs beside a texel that gives it other lanes. A sum with a product of two values needs one if its third operand is a uniform. */
static unsigned measure_beside(Select *s, const Term *t, Search q) {
    unsigned list[4], n = 0, most = 0, varying = 0;
    if (t->kind == TERM_LITERAL || t->kind == TERM_UNIFORM || t->secondary) return 0;
    if (t->viewed || is_leaf(s,t)) return t->users.count < 2;
    if (is_visited(visit_of(t),q)) return visit_of(t)->depth;
    for (unsigned k = 0; k < t->count; ++k) {
        Term *x = t->in[k].of;
        unsigned j = 0, need = measure_beside(s,x,q);
        varying += x->kind != TERM_LITERAL && x->kind != TERM_UNIFORM && !x->secondary && !only_uniforms(x);
        while (j < k && seen(t->in[j].of) != seen(x)) ++j;
        if (j < k) continue;
        for (j = n++; j > 0 && list[j-1] < need; --j) list[j] = list[j-1];
        list[j] = need;
    }
    for (unsigned k = 0; k < n; ++k) if (list[k] && list[k]+k > most) most = list[k]+k;
    if (t->kind == TERM_MAD && n && list[0] < 2) most = varying > 2 && n > 1 && list[1] ? 2 : list[0];
    note_visit(visit_of(t),q,NULL,most);
    return most;
}
static unsigned need_beside(Select *s, const Term *t) { return measure_beside(s,t,new_search(t)); }
/* A texel that stays a half for some lanes of the color comes before those that the other ones are computed from, unless these need more registers. */
static void number_beside(Select *s, unsigned *n) {
    const Term *lone = s->tail;
    unsigned last = 4, rows = 0, floats = 0;
    for (uint32_t i = 0; i < s->p->queries.count; ++i) floats += s->p->queries.items[i].term->base == BASE_FLOAT && !s->p->queries.items[i].number;
    if (!floats) return;
    for (uint32_t i = 0; i < s->tops.count; ++i) {
        const Term *t = s->tops.items[i];
        if (!t->color) return;
        if (t->kind == TERM_COPY && t->in[0].of->kind == TERM_QUERY && t->in[0].of->base == BASE_HALF && (!lone || t->in[0].of == lone)) {
            lone = t->in[0].of;
            last = t->first;
        } else if (need_beside(s,t) > 1) return;
        else rows |= (t->live & (0u-t->live))<<t->first;
    }
    if (!(rows & 1) || rows>>last) return; /* the last lanes are evaluated first */
    for (uint32_t i = 0; i < s->p->queries.count && !lone && s->color; ++i) if (s->p->queries.items[i].term->web == s->color && s->p->queries.items[i].term->base == BASE_HALF) lone = s->p->queries.items[i].term;
    if (lone) number_query(s,lone,n);
}
static int is_tested_value(const Term *t) {
    if (t->kind == TERM_TEST) return 1;
    for (uint32_t i = 0; i < t->users.count; ++i) if (!is_tested_value(t->users.items[i])) return 0;
    return t->users.count != 0;
}
/* How often colors read a texel: several lanes are loaded once for all operations, single ones by each of them unless it
 * reads others as well. */
static unsigned texel_reads(const Term *of) {
    unsigned n = 0, seen_masks = 0;
    const Term *x;
    for (unsigned v = 0; v < 16; ++v) if ((x = related(of,v)) != NULL && (!v || x != of)) for (uint32_t i = 0; i < x->users.count; ++i) {
        const Term *y = x->users.items[i];
        unsigned wide = 0, single = 0;
        int first = 1;
        for (uint32_t j = 0; j < i; ++j) first = first && x->users.items[j] != y;
        if (!first || is_tested_value(y)) continue;
        for (unsigned k = 0; k < y->count; ++k) if (y->in[k].of == x) {
            unsigned mask = 0;
            for (unsigned l = 0; l < (y->kind == TERM_JOIN ? 1 : term_reads(y)); ++l) if (y->in[k].lane[l] <= LANE_W) mask |= 1u<<y->in[k].lane[l];
            if (y->kind != TERM_JOIN && !(mask & (mask-1))) ++single;
            else wide |= mask;
        }
        if (!wide) n += single;
        else if (!(wide & (wide-1)) || !(seen_masks>>wide & 1)) ++n;
        if (wide & (wide-1)) seen_masks |= 1u<<wide;
    }
    return n;
}
/* Behind a discard the texel that the color reads most comes first. One that is only tested counts like one that is read
 * once, and goes before it. */
static void number_behind_tests(Select *s, unsigned *n) {
    Program *p = s->p;
    for (;;) {
        const Term *next = NULL;
        unsigned best = 0;
        for (uint32_t i = 0; i < p->queries.count; ++i) {
            const Query *q = p->queries.items+i;
            unsigned reads = texel_reads(q->term);
            if (!reads && s->color && q->term->web == s->color) reads = 1; /* its lanes are the color already */
            unsigned rank = 32*(reads || !q->term->tested ? reads : 1)+16*q->term->tested+reads;
            if (q->number || (next && (rank < best || (rank == best && q->term->place > next->place)))) continue;
            next = q->term;
            best = rank;
        }
        if (!next) return;
        number_query(s,next,n);
    }
}
/* Whether the texels below t are halves, of which there is one. */
enum { TEXELS_MIXED, TEXELS_HALF, TEXELS_NONE };
static unsigned kind_of_texels(const Term *t, Search q) {
    unsigned kind = TEXELS_NONE;
    if (t->texel) t = t->texel;
    if (t->kind == TERM_QUERY) return t->base == BASE_HALF ? TEXELS_HALF : TEXELS_MIXED;
    if (term_is_leaf(t) || only_uniforms(t)) return TEXELS_NONE;
    if (is_visited(visit_of(t),q)) return visit_of(t)->depth;
    for (unsigned k = 0; k < t->count && kind != TEXELS_MIXED; ++k) {
        unsigned x = kind_of_texels(t->in[k].of,q);
        if (x != TEXELS_NONE) kind = x;
    }
    note_visit(visit_of(t),q,NULL,kind);
    return kind;
}
static int reads_half_texels(const Term *t) { return kind_of_texels(t,new_search(t)) == TEXELS_HALF; }
static void number_queries(Select *s) {
    unsigned n = 0;
    Program *p = s->p;
    count_users(s);
    if (p->discards && !s->bounded && !s->blocks && !s->near) number_behind_tests(s,&n);
    walk(s,note_branches);
    for (unsigned k = 0; k < p->discards; ++k) for (uint32_t i = s->tops.count; i-- > 0;) { /* what discards read comes first */
        Term *t = s->tops.items[i];
        if (t->kind == TERM_TEST && p->tests.items[t->place].statement == k) visit_floats(s,t,&n);
    }
    if (s->bounded || s->blocks || s->near) number_beside_blocks(s,&n);
    for (uint32_t i = s->tops.count; i-- > 0;) visit_pairs(s,s->tops.items[i],&n);
    for (uint32_t i = 0; i < s->tops.count && !p->discards; ++i) number_color(s,s->tops.items[i],&n);
    TermList found = {0};
    for (uint32_t i = s->tops.count; i-- > 0;) find_shared(s,s->tops.items[i],&found);
    for (uint32_t i = 1; i < found.count; ++i) for (uint32_t k = i; k > 0 && found.items[k]->place < found.items[k-1]->place; --k) { Term *x = found.items[k]; found.items[k] = found.items[k-1]; found.items[k-1] = x; }
    count_users(s);
    walk(s,note_branches);
    int floats = 0; /* those that several operations read come first otherwise */
    for (uint32_t i = 0; i < p->queries.count; ++i) floats += !p->queries.items[i].number && p->queries.items[i].term->base == BASE_FLOAT && has_several_users(s,p->queries.items[i].term);
    for (uint32_t i = 0; i < found.count && floats; ++i) {
        const Term *x = found.items[i];
        int alone = 0; /* an operation reads it without a texel of floats, such as the length of a normal */
        for (uint32_t k = 0; k < x->users.count; ++k) alone |= reads_half_texels(x->users.items[k]);
        if (alone) visit_halves(s,found.items[i],&n);
    }
    count_users(s);
    walk(s,note_branches);
    number_where(s,NULL,1,BASE_FLOAT,&n);
    int chosen = 0;
    for (uint32_t i = 0; i < s->tops.count; ++i) chosen = chosen || holds_choice(s,s->tops.items[i],16);
    if (!s->tail && !chosen) number_shared(s,NULL,&n);
    for (unsigned turn = 0; turn < 2; ++turn) {
        count_users(s);
        walk(s,note_branches);
        for (uint32_t i = 0; i < found.count; ++i) if (turn) visit_halves(s,found.items[i],&n); else visit_floats(s,found.items[i],&n);
    }
    count_users(s);
    walk(s,note_branches);
    if (!chosen) number_beside(s,&n);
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
    for (unsigned n = 0; n < s->cg->hints.turned; ++n) { /* what an earlier attempt has evaluated first */
        uint32_t a = 0, b = 0;
        while (a < p->queries.count && p->queries.items[a].term->leaf != s->cg->hints.turns[n].first) ++a;
        while (b < p->queries.count && p->queries.items[b].term->leaf != s->cg->hints.turns[n].second) ++b;
        if (a == p->queries.count || b >= a) continue;
        Query q = p->queries.items[a];
        for (; a > b; --a) p->queries.items[a] = p->queries.items[a-1];
        p->queries.items[b] = q;
    }
    walk(s,forget_users);
}
/* Whether x is a texel or a view of some of its lanes. */
static int is_view_of(const Term *x, const Term *texel) { return x == texel || x->texel == texel; }
static int leads_to_texel(const Term *t, const Term *texel, Search q) {
    if (is_view_of(t,texel)) return 1;
    if (term_is_leaf(t) || !enters(visit_of(t),q,0)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (leads_to_texel(t->in[k].of,texel,q)) return 1;
    return 0;
}
/* The first operation in the order of evaluation that reads a texel, or the number of all of them. */
static uint32_t first_reader(const Select *s, const Term *texel) {
    uint32_t i = 0;
    for (; i < s->order.count; ++i) for (unsigned k = 0; k < s->order.items[i]->count; ++k) if (is_view_of(s->order.items[i]->in[k].of,texel)) return i;
    return i;
}
/* Whether several operations read t, none of them beside that texel: it is computed on its own. */
static int stands_alone(const Term *t, const Term *texel) {
    for (uint32_t i = 0; i < t->users.count; ++i) for (unsigned k = 0; k < t->users.items[i]->count; ++k) {
        const Term *x = t->users.items[i]->in[k].of;
        if (is_view_of(x->kind == TERM_COPY ? x->in[0].of : x,texel)) return 0;
    }
    return t->users.count > 1;
}
/* A texel of halves whose first reader is evaluated before that of the float in front of it comes first in the next attempt, unless
 * the float goes as it is into an operation that needs the other one. */
/* Whether the last lane of a color is one of the texel, as it is or in a product of its own. */
static int multiplies_texel(const Term *t, const Term *texel, unsigned depth) {
    if (is_view_of(t,texel)) return 1;
    if (!depth || t->width > 1 || (t->kind != TERM_MUL && t->kind != TERM_COPY)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (multiplies_texel(t->in[k].of,texel,depth-1)) return 1;
    return 0;
}
static int gives_last(const Select *s, const Term *texel) {
    for (uint32_t i = 0; i < s->order.count; ++i) {
        const Term *t = s->order.items[i];
        if (t->kind == TERM_JOIN && t->width == 4 && t->count == 4 && multiplies_texel(t->in[3].of,texel,3)) return 1;
    }
    for (uint32_t i = 0; i < s->tops.count; ++i) if (s->tops.items[i]->color && s->tops.items[i]->first == 3 && multiplies_texel(s->tops.items[i],texel,3)) return 1; /* it is written on its own */
    return 0;
}
/* Whether a computed number scales three lanes, which comes behind everything that the light map needs anyway. */
static int scales_lanes(const Select *s, const Term *t) {
    for (unsigned k = 0; k < t->count && t->width == 3; ++k) if (!is_leaf(s,t->in[k].of) && !only_uniforms(t->in[k].of)) return 1;
    return 0;
}
static void learn_texels(Select *s) {
    const Program *p = s->p;
    Hints *h = &s->cg->hints;
    if (!p->cg->fragment || s->early || h->settled || p->discards || s->blocks) return;
    for (uint32_t i = 0; i+1 < p->queries.count && h->turned < COUNT(h->turns); ++i) {
        const Term *x = p->queries.items[i].term, *y = p->queries.items[i+1].term;
        if (x->base != BASE_FLOAT || y->base != BASE_HALF) continue;
        uint32_t a = first_reader(s,x), b = first_reader(s,y);
        if (a == s->order.count || b >= a) continue;
        const Term *reader = s->order.items[a];
        if (reader->kind == TERM_COPY && reader->users.count) reader = reader->users.items[0];
        if (s->order.items[b]->kind == TERM_COPY || s->order.items[b]->kind == TERM_JOIN || (s->order.items[b]->kind == TERM_MUL && (gives_last(s,x) || scales_lanes(s,reader)))) continue;
        if (leads_to_texel(reader,y,new_search(reader)) && !stands_alone(s->order.items[b],x)) continue;
        int known = 0;
        for (unsigned k = 0; k < h->turned; ++k) known = known || (h->turns[k].first == y->leaf && h->turns[k].second == x->leaf) || (h->turns[k].first == x->leaf && h->turns[k].second == y->leaf);
        if (known) continue;
        h->turns[h->turned].first = y->leaf;
        h->turns[h->turned++].second = x->leaf;
        cg_retry(s->cg);
    }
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
        t->in[k] = (Use){r->of,{r->lane},r->negative,r->absolute,0,0,0,0,NULL,0,0};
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
    int plain = !y->half && is_leaf(s,b->of) && b->of->kind != TERM_LITERAL && !a->negative && !a->absolute && !b->negative && !b->absolute;
    int both = plain && is_odd(s,b) && is_odd(s,a);
    if (plain && !both && (is_odd(s,b) || (b->lane[0] == LANE_Z && a->lane[0] == LANE_X && is_leaf(s,a->of)))) { /* a > b is -b+a > 0 */
        Use u = *a;
        *a = *b;
        *b = u;
        a->negative = 1;
        t->compared = TEST_ADD;
    }
    unsigned negative = a->negative && t->compared == TEST_ADD && plain;
    if (negative) a->negative = 0;
    Term *x = copy_of(s,a,y->width);
    x->moves = 1;
    x->secondary = x->formed = 1;
    *a = plain_use(x);
    a->negative = (uint8_t)negative;
    if (plain && !is_odd(s,b)) b->unified = 1;
    else if (y->half || (is_leaf(s,b->of) && b->of->kind != TERM_LITERAL && b->lane[0])) {
        x = copy_of(s,b,both ? y->width : 1);
        x->moves = 1;
        x->secondary = x->formed = 1;
        if (b->of->kind == TERM_LITERAL && is_hardware_constant(b->of->bits[b->lane[0]])) x->constant = CONSTANT_BANK;
        *b = plain_use(x);
        if (!both) memset(b->lane,0,4);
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
        memset(c->lane,0,4);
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
/* No other operation of the main program loads this uniform. Its condition reads a copy of a lane other than the first one. */
static int is_read_once(const Term *t, const Use *u) {
    if (u->of->kind != TERM_UNIFORM || !t->masked) return 0;
    for (uint32_t i = 0; i < u->of->users.count && in_order(u,t->width); ++i) {
        const Term *y = u->of->users.items[i];
        if (y == t || y->secondary || only_uniforms(y)) continue;
        if (y != t->in[0].of && !(t->in[0].of->count == 1 && y == t->in[0].of->in[0].of)) return 0;
        for (unsigned k = 0; k < y->count; ++k) if (y->in[k].of == u->of && y->in[k].lane[0] == LANE_X) return 0;
    }
    return 1;
}
/* Puts the lanes of a value in an order that the instruction has a swizzle for. */
static int is_turned(const Use *u, unsigned width) {
    static const uint8_t three[2][4] = {{1,2,0},{2,0,1}}, four[2][4] = {{0,1,3,2},{2,0,1,3}};
    for (unsigned i = 0; i < 2; ++i) if (!memcmp(u->lane,width == 3 ? three[i] : four[i],width)) return 1;
    return 0;
}
/* A selection reads both values with one swizzle. It is that of the second value, or that of the first one when the second one has to be
 * copied anyway. The copies have their lanes in the order that this swizzle turns into the right one. */
static int turn_values(Select *s, Term *t) {
    if (t->width < 3 || !t->masked || t->base != BASE_FLOAT || is_half(t)) return 0;
    for (unsigned k = 1; k < 3; ++k) {
        const Use *u = t->in+k;
        if (!is_leaf(s,u->of) || (u->of->kind != TERM_UNIFORM && u->of->kind != TERM_INPUT && u->of->kind != TERM_QUERY) || u->of->base != BASE_FLOAT || u->of->width < 2 || u->negative || u->absolute || has_constant(u,t->width)) return 0;
    }
    const Use *from = is_turned(t->in+2,t->width) ? t->in+2 : !in_order(t->in+2,t->width) && is_turned(t->in+1,t->width) ? t->in+1 : NULL;
    if (!from) return 0;
    uint8_t order[4];
    memcpy(order,from->lane,4);
    for (unsigned k = 1; k < 3; ++k) {
        Use *u = t->in+k;
        Use v = *u;
        for (unsigned l = 0; l < t->width; ++l) v.lane[order[l]] = u->lane[l];
        if (in_order(&v,t->width)) { u->unified = 0; continue; }
        Term *y = copy_of(s,&v,t->width);
        if (only_uniforms(u->of)) {
            y->secondary = 1;
            y->spread = (uint8_t)is_even(&v,t->width);
            if (u->of->width > 1) y->chosen = t;
        } else {
            y->kind = TERM_COPY;
            y->moves = 3;
        }
        *u = plain_use(y);
        memcpy(u->lane,order,4);
    }
    return 1;
}
/* A selection by halves reads a uniform from pairs of the secondary program. */
static int reads_settled(const Term *t, unsigned k) {
    const Use *u = t->in+k;
    if (!k || !term_is_choice(t) || (t->width == 4 && !t->halved) || !t->masked || t->secondary || t->width < 2 || is_half(t)) return 0;
    if (t->width == 3 && !only_uniforms(t->in[3-k].of)) return 0; /* the selection is computed at once */
    if (t->width == 2 && is_even(u,2)) { /* one lane that is read together with a pair */
        const Use *o = t->in+3-k;
        return u->of->kind == TERM_UNIFORM && u->of->base == BASE_FLOAT && !u->negative && !u->absolute && !has_constant(u,2) && only_uniforms(o->of) && o->of->kind != TERM_LITERAL && !is_even(o,2);
    }
    if (t->width < 4 && (in_order(u,t->width) || (is_even(u,t->width) && u->of->width < 2))) return 0;
    return u->of->kind == TERM_UNIFORM && u->of->base == BASE_FLOAT && !u->negative && !u->absolute && !has_constant(u,t->width) && (!is_even(u,t->width) || (u->of->width > 1 && only_uniforms(t->in[3-k].of)));
}
static int is_zero_or_one(uint32_t bits) { return !bits || bits == 0x3f800000u; }
/* A selection of two lanes reads whole register pairs. Other lanes of a variable are copied into one, and so is a condition from
 * the secondary program. The condition lies in the lanes that it decides. */
static void settle_pair(Select *s, Term *t) {
    const Term *join = t->users.count == 1 ? t->users.items[0] : NULL;
    int upper = join && join->kind == TERM_JOIN && join->width == 4 && join->in[2].of == t && join->in[3].of == t && join->in[1].of != t;
    if (!term_is_choice(t) || t->width != 2 || !t->masked || is_half(t) || t->secondary || only_uniforms(t)) return;
    for (unsigned k = 1; k < 3; ++k) {
        Use *u = t->in+k;
        const Use *o = t->in+3-k;
        if (u->of->kind == TERM_LITERAL && is_even(u,2) && !is_zero_or_one(u->of->bits[u->lane[0]])) {
            uint32_t bits[2];
            bits[0] = bits[1] = u->of->bits[u->lane[0]];
            *u = (Use){term_constants(s->p,BASE_FLOAT,bits,2),{0,1,0,1},0,0,1,0,0,0,NULL,0,0};
            u->of->pooled = 1;
        }
        if (!term_is_leaf(u->of) || is_uniform(u->of) || u->negative || u->absolute || has_constant(u,2)) continue;
        int shared = upper && (join->in[0].of == u->of || join->in[1].of == u->of); /* the color loads it */
        if (!(u->lane[0] & 1) && u->lane[1] == u->lane[0]+1) {
            /* Both values are read with one swizzle, so lanes z and w do not go with x and y. */
            if (!upper || u->lane[0] != LANE_Z || o->lane[0] == LANE_Z || !term_is_leaf(o->of) || o->negative || o->absolute || (o->of->kind == TERM_LITERAL && is_even(o,2) && is_zero_or_one(o->of->bits[o->lane[0]]))) continue;
            if (!shared) {
                if (o->of->kind == TERM_LITERAL || (o->lane[0] == LANE_X && o->lane[1] == LANE_Y)) u->of->ghost = t; /* it is read where it lies, but its copy had a register */
                continue;
            }
        }
        Term *y = copy_of(s,u,2);
        y->kind = TERM_COPY;
        y->moves = 1;
        y->in[0].unified = (uint8_t)!shared;
        y->holds = (uint8_t)shared;
        *u = plain_use(y);
    }
    Use *c = t->in;
    if (upper) {
        if (c->of->kind == TERM_COPY && c->of->moves == 1 && c->of->users.count < 2) *c = c->of->in[0];
        Term *y = copy_of(s,c,4);
        memset(y->in[0].lane,c->lane[0],4);
        if (only_uniforms(c->of)) y->in[0].lane[3] = c->lane[1];
        y->kind = TERM_COPY;
        y->moves = 1;
        y->live = 12;
        y->in[0].unified = 1;
        *c = plain_use(y);
        c->lane[0] = LANE_Z;
        c->lane[1] = LANE_W;
    } else if (only_uniforms(c->of)) {
        Term *y = copy_of(s,c,2);
        y->kind = TERM_COPY;
        y->moves = 1;
        y->in[0].unified = 1;
        *c = plain_use(y);
    }
}
/* The integer copy of a condition lies in lane x, whichever lane of a vector it decides. */
static void place_condition(Select *s, Term *t) {
    const Term *x = t->in[0].of;
    if (term_is_choice(t) && !is_leaf(s,x) && x->kind == TERM_COPY && x->width == 1 && x->moves == 2) memset(t->in[0].lane,0,4);
}
/* The lane of a float color, behind the first one, that this selection of one lane gives, or 0. */
static unsigned chosen_lane(const Select *s, const Term *t) {
    const Term *join = t->users.count == 1 ? t->users.items[0] : NULL;
    if (!s->p->cg->fragment || t->width != 1 || is_half(t) || !join || join->kind != TERM_JOIN || join->in[0].of == t || join->base != BASE_FLOAT || join->users.count != 1 || !join->users.items[0]->color) return 0;
    for (unsigned l = 1; l < join->width; ++l) if (join->in[l].of == t) return l;
    return 0;
}
/* Its condition is a lane of a varying, which is compared with zero. */
static int is_plain_condition(const Select *s, const Use *u) { return is_leaf(s,u->of) && u->of->kind == TERM_INPUT && !holds_half(s,u->of) && !u->negative && !u->absolute; }
/* Both values of a selected lane are read in one lane, the lower one. The other value is copied there. Returns 1 when the
 * operands are final. */
static int align_values(Select *s, Term *t) {
    Use *a = t->in+1, *b = t->in+2;
    if (!chosen_lane(s,t)) return 0;
    for (unsigned k = 1; k < 3; ++k) {
        const Use *u = t->in+k;
        if (!is_leaf(s,u->of) || (u->of->kind != TERM_INPUT && u->of->kind != TERM_UNIFORM) || holds_half(s,u->of) || u->negative || u->absolute) return 0;
    }
    if (a->lane[0] == b->lane[0]) return 0;
    Use *x = a->lane[0] > b->lane[0] ? a : b;
    unsigned to = a->lane[0]+b->lane[0]-x->lane[0];
    int uniform = x->of->kind == TERM_UNIFORM, there = x->lane[0] == to+2; /* it lies in this lane of a register pair */
    if (there && !uniform) x->of->ghost = t;
    if (to != LANE_Y || (there && uniform && (only_uniforms(t) || a->of == b->of))) return 0;
    if (!there || uniform) {
        Use u = *x;
        memset(u.lane,u.lane[0],4);
        Term *y = copy_of(s,&u,2);
        y->live = 2;
        y->in[0].unified = 1;
        y->stored = y->split = y->moves = 1;
        y->secondary = (uint8_t)uniform;
        if (!uniform) y->ghost = t;
        *x = plain_use(y);
        memset(x->lane,LANE_Y,4);
    }
    for (unsigned k = 0; k < 3; ++k) {
        if (k && t->in[k].of->kind == TERM_INPUT) leaf_web(s,t->in[k].of)->even = 1;
        if (k) t->in[k].unified = 1;
        memset(t->in[k].lane,t->in[k].lane[0],4);
    }
    return 1;
}
/* A selection between a variable and other lanes of it puts them in order from the copy of the variable. */
static void share_variable(Select *s, Term *t) {
    if (!s->p->cg->fragment || s->early || !term_is_choice(t) || t->width != 4 || is_half(t) || t->direct || t->split) return;
    for (unsigned k = 1; k < 3; ++k) {
        Term *y = t->in[k].of;
        const Use *x = t->in+3-k;
        if (y->kind != TERM_COPY || y->width != 4 || y->secondary || y->users.count != 1 || y->in[0].of != x->of || !is_leaf(s,x->of) || holds_half(s,x->of) || !is_plain(x,4) || x->unified) continue;
        if (!has_constant(y->in,4) && !y->in[0].negative && !y->in[0].absolute) y->in[0].unified = 0;
    }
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
            parts = parts && (!t->masked || only_uniforms(u->of) || in_order(u,t->width)) && (u->of->users.count == 1 || is_read_once(t,u) || (t->masked && is_texel(u->of) && is_only_compared(s,u->of,t))) && (only_uniforms(u->of) || (is_leaf(s,u->of) && !same[k-1] && fits_pair(NATURAL,u,(const uint8_t[]){0,1},2) && (t->width == 3 || fits_pair(NATURAL,u,(const uint8_t[]){2,3},2))));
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
                *u = (Use){term_constants(s->p,BASE_FLOAT,bits,2),{0,1,0,1},0,0,1,0,0,0,NULL,0,0};
                continue;
            }
            u->of = term_constants(s->p,BASE_FLOAT,bits,1);
            memset(u->lane,0,4);
            u->unified = 0;
        }
        if (!parts && turn_values(s,t)) return;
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
        if (!only_uniforms(u->of) || (only_uniforms(t->in[3-k].of) && (t->masked ? parts || t->width < 4 || u->of->kind != TERM_UNIFORM || is_even(u,t->width) : is_even(u,t->width) && is_even(t->in+3-k,t->width))) || u->of->base != BASE_FLOAT || in_order(u,t->width) || (t->in[0].of->moves && !t->masked)) continue;
        if (t->masked && ((u->of->kind == TERM_LITERAL && !(t->width == 3 && is_zero(u))) || u->of->moves == 3)) continue;
        int even = is_even(u,t->width);
        if (reads_settled(t,k)) continue; /* its pairs are arranged where they are read */
        if (parts && t->width == 3 && is_zero(u) && even) continue;
        if (parts && even && (t->width == 3 || !is_uniform(u->of) || (u->of->kind == TERM_LITERAL && is_plain_constant(u->of->bits[u->lane[0]],4)))) { /* both parts read one pair */
            Term *y = copy_of(s,u,2);
            y->secondary = y->spread = 1;
            if (u->of->kind == TERM_LITERAL && t->width == 3) y->constant = CONSTANT_POOL;
            *u = (Use){y,{0,1,0,1},0,0,0,0,0,0,NULL,0,0};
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
        if (u->of->kind == TERM_UNIFORM && u->of->width > 1 && t->width > 2 && !u->negative && !u->absolute && !has_constant(u,t->width)) y->chosen = t;
        *u = plain_use(y);
    }
    if (t->width > 1 || t->base == BASE_HALF) return;
    u = t->in;
    int uniform = only_uniforms(t), plain = chosen_lane(s,t) && is_plain_condition(s,u);
    if (!plain && !u->of->bytes && !u->of->moves && !holds_half(s,u->of) && (is_odd(s,u) || (is_leaf(s,u->of) && is_uniform(u->of) && !uniform))) *u = moved_lane(s,u,uniform);
    if (align_values(s,t)) return;
    int odd[2] = {is_odd(s,a),is_odd(s,b)}, texel[2] = {odd[0] && is_texel(a->of),odd[1] && is_texel(b->of)};
    for (unsigned k = 0; k < 2; ++k) if (odd[k] && (texel[k] || ((!odd[1-k] || texel[1-k]) && !is_zero(t->in+2-k) && !(t->in[2-k].of->kind == TERM_LITERAL && !is_compared(t,1+k) && t->in[2-k].of->bits[t->in[2-k].lane[0]] == 0x3f800000u)))) t->in[1+k] = moved_lane(s,t->in+1+k,only_uniforms(t->in[1+k].of));
    for (unsigned k = (unsigned)plain; k < 3; ++k) if (t->in[k].of->kind == TERM_INPUT) {
        leaf_web(s,t->in[k].of)->even = 1;
        t->in[k].unified = t->in[k].lane[0] != LANE_X;
    } else if (k && is_leaf(s,t->in[k].of) && is_uniform(t->in[k].of) && t->in[k].lane[0] != LANE_X) t->in[k].unified = 1;
    for (unsigned k = 1; k < 3 && chosen_lane(s,t); ++k) for (unsigned i = 0; i < k; ++i) if (t->in[i].of == t->in[k].of && (t->in[k].of->kind == TERM_INPUT || t->in[k].of->kind == TERM_UNIFORM) && !holds_half(s,t->in[k].of)) t->in[i].unified = t->in[k].unified = 1; /* one variable is read where it lies */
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
    if (a->of->kind == TERM_UNIFORM && a->of->base != BASE_FLOAT && a->of->base != BASE_HALF) { a->unified = b->unified = 1; return; }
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
    if (s->p->cg->fragment && t->when == WHEN_ALWAYS && is_zero(b) && !is_register(s,a->of) && (a->of->kind == TERM_MIN || a->of->kind == TERM_MAX) && a->of->width == 1 && a->of->base == BASE_FLOAT && a->of->users.count == 1 && !a->negative && !a->absolute) {
        const Term *x = a->of; /* so is the lower or higher one of two values */
        Use p = x->in[0], q = x->in[1];
        if (!p.negative && !p.absolute && !q.negative && !q.absolute && p.of->kind != TERM_LITERAL && q.of->kind != TERM_LITERAL && p.of->base == BASE_FLOAT && q.of->base == BASE_FLOAT) {
            t->folded = 1;
            t->compared = x->kind == TERM_MIN ? TEST_MIN : TEST_MAX;
            if (p.lane[0] != LANE_X && q.lane[0] == LANE_X) { Use y = p; p = q; q = y; }
            *a = p;
            *b = q;
            if (!is_leaf(s,q.of) && q.lane[0] != LANE_X) {
                Term *y = copy_of(s,&q,1);
                y->moves = 1;
                *b = plain_use(y);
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
/* The operand of a sum that is the product of two uniforms. A predicate makes one operation of both. */
static int product_at(const Term *x) {
    if (x->kind != TERM_ADD || x->base != BASE_FLOAT || x->width < 2) return -1;
    for (int k = 0; k < 2; ++k) {
        const Term *m = x->in[k].of, *y = x->in[1-k].of;
        if (m->kind != TERM_MUL || m->base != BASE_FLOAT || m->users.count != 1 || x->in[k].absolute || has_constant(x->in+k,x->width) || !only_uniforms(m) || only_uniforms(y) || (y->kind == TERM_MUL && y->users.count == 1)) continue;
        if (term_is_leaf(m->in[0].of) && term_is_leaf(m->in[1].of) && !m->in[0].absolute && !m->in[1].absolute && m->in[0].of->base == BASE_FLOAT && m->in[1].of->base == BASE_FLOAT) return k;
    }
    return -1;
}
static void join_product(Term *x) {
    int k = product_at(x);
    if (k < 0) return;
    Use product = x->in[k], rest = x->in[1-k];
    const Term *m = product.of;
    uint8_t first[4] = {0};
    if (m->width > 1) memcpy(first,product.lane,4);
    for (unsigned i = 0; i < 2; ++i) x->in[i] = term_pick(m->in+i,first,x->width);
    x->in[0].negative ^= product.negative;
    x->in[2] = rest;
    x->kind = TERM_MAD;
    x->count = 3;
}
static int is_guardable(const Use *u, unsigned width, const Term *base, uint32_t body) {
    const Term *x = u->of;
    int product = product_at(x);
    int good = !u->negative && !u->absolute && x->users.count == 1 && x->width <= width && (term_is_pair(x) || x->kind == TERM_MAD || x->kind == TERM_FRACTION || ((width == 1 || (x->width == 1 && is_even(u,width))) && x->kind == TERM_DOT));
    for (unsigned l = 0; l < width; ++l) good = good && u->lane[l] <= LANE_W;
    for (unsigned k = 0; k < x->count && good; ++k) good = (int)k == product || x->in[k].of == base || (body && x->in[k].of->place < body && x->in[k].of->kind != TERM_GUARD) || (term_is_leaf(x->in[k].of) && !(x->in[k].of->base == BASE_HALF && x->in[k].of->kind != TERM_LITERAL));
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
/* Whether y is one of the comparisons of a condition. */
static int decides_with(const Term *mask, const Term *y) {
    for (; mask; mask = mask->count == 3 && term_is_chain(mask) ? mask->in[2].of : NULL) if (mask == y) return 1;
    return 0;
}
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
        if (y == t || decides_with(mask,y)) continue;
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
static int is_moved_lane(const Use *u) { return (term_is_leaf(u->of) || u->of->kind == TERM_SAMPLE) && u->of->kind != TERM_LITERAL && !u->negative && !u->absolute; }
static int changed_lanes(const Use *u, const Use *first, unsigned width, Use *op, unsigned *at) {
    const Term *join = u->of;
    unsigned low = 0, n = 0, same = 0;
    if (join->kind != TERM_JOIN || u->negative || u->absolute || !in_order(u,width)) return 0;
#define KEEPS(l) (join->in[l].of == first->of && join->in[l].lane[0] == first->lane[l] && join->in[l].negative == first->negative && join->in[l].absolute == first->absolute)
    while (low < width && KEEPS(low)) ++low;
    if (low == width || (!is_value(join->in+low) && !is_moved_lane(join->in+low))) return 0;
    if (!is_value(join->in+low) || (join->in[low].of->kind == TERM_SAMPLE && (low+1 == width || join->in[low+1].of != join->in[low].of))) { /* one lane comes from another variable */
        for (unsigned l = low+1; l < width; ++l) if (!KEEPS(l)) return 0;
        *op = join->in[low];
        *at = low;
        return 1;
    }
    unsigned from = join->in[low].of->kind == TERM_SAMPLE ? join->in[low].lane[0] : 0;
    while (low+n < width && join->in[low+n].of == join->in[low].of && join->in[low+n].lane[0] == from+n && !join->in[low+n].negative && !join->in[low+n].absolute) ++n;
    if (n == 1 && join->in[low].of->width == 1) while (low+n < width && join->in[low+n].of == join->in[low].of && !join->in[low+n].lane[0] && !join->in[low+n].negative && !join->in[low+n].absolute) { ++n; same = 1; } /* one value for several lanes */
    for (unsigned l = low+n; l < width; ++l) if (!KEEPS(l)) return 0;
#undef KEEPS
    if (n != join->in[low].of->width && !same && join->in[low].of->kind != TERM_SAMPLE) return 0;
    memset(op,0,sizeof *op);
    op->of = join->in[low].of;
    for (unsigned l = 0; l < n; ++l) op->lane[l] = (uint8_t)(same ? 0 : from+l);
    *at = low;
    return n;
}
/* Whether only the selection and what it replaces read its first value. */
static int is_replaced(const Term *base, const Term *t, const Term *op, const Term *join, const Term *mask) {
    for (uint32_t i = 0; i < base->users.count; ++i) {
        const Term *y = base->users.items[i];
        if (y != t && y != op && y != join && !decides_with(mask,y)) return 0;
    }
    return 1;
}
/* The lanes that a statement moves from their places in another variable, up to the last one. */
static int moved_lanes(const Use *u, const Use *first, unsigned width, Use *op, unsigned *at, int values) {
    const Term *join = u->of, *of;
    unsigned low = 0;
    if (join->kind != TERM_JOIN || width != 4 || join->width != 4 || u->negative || u->absolute || !in_order(u,4)) return 0;
    while (low < 4 && join->in[low].of == first->of && join->in[low].lane[0] == first->lane[low] && !join->in[low].negative && !join->in[low].absolute) ++low;
    if (!low || low == 4 || !(is_moved_lane(join->in+low) || (values && (is_value(join->in+low) || join->in[low].of->kind == TERM_JOIN) && !join->in[low].negative && !join->in[low].absolute))) return 0;
    of = join->in[low].of;
    memset(op,0,sizeof *op);
    op->of = (Term *)of;
    for (unsigned l = low; l < 4; ++l) {
        unsigned from = join->in[l].lane[0], other = join->in[low].lane[0];
        if (join->in[l].of != of || join->in[l].negative || join->in[l].absolute || (from != l && !(low == 2 && term_is_leaf(of) && (from == other || (from == other+1 && from & 1))))) return 0;
        op->lane[l-low] = (uint8_t)from;
    }
    *at = low;
    return (int)(4-low);
}
static void guard(Select *s, Term *t);
static int is_whole_row(const Use *u) { return term_is_leaf(u->of) && u->of->kind != TERM_LITERAL && u->of->base == BASE_FLOAT && u->of->width == 4 && is_plain(u,4); }
/* Whether a statement gives lanes of a value constants of the hardware and leaves the others in their places. */
static int adds_constants(const Use *u, const Use *first) {
    if (u->of != first->of || u->negative || u->absolute || first->of->width != 4 || !is_plain(first,4) || !has_constant(u,4)) return 0;
    for (unsigned l = 0; l < 4; ++l) if (u->lane[l] <= LANE_W && u->lane[l] != l) return 0;
    return 1;
}
/* When a statement moves the first lanes from their places in another variable, the other lanes are copied over that one
 * under the condition, and the old value without it. */
static int swap_lanes(Select *s, Term *t) {
    static const uint8_t masks[2][4] = {{TERM_MASK_EQ,TERM_MASK_NE,TERM_MASK_LT,TERM_MASK_LE},{TERM_MASK_NE,TERM_MASK_EQ,TERM_MASK_GE,TERM_MASK_GT}};
    int compares = term_is_mask(t->in[0].of), arm = !compares && t->in[1].of->kind != TERM_JOIN ? 2 : 1; /* else the value itself is compared with zero */
    const Use *yes = t->in+arm, *no = t->in+3-arm;
    const Term *join = yes->of;
    unsigned n = 0;
    if (!s->p->cg->fragment || !t->body || t->both || t->base != BASE_FLOAT || t->width != 4 || join->kind != TERM_JOIN || join->width != 4 || !is_plain(yes,4)) return 0;
    int built = no->of->kind == TERM_JOIN;
    if (!is_whole_row(no) && !((is_value(no) || built) && no->of->width == 4 && is_plain(no,4))) return 0;
    Use of = plain_use(join->in[0].of);
    int short_row = of.of->kind == TERM_UNIFORM && of.of->base == BASE_FLOAT && of.of->width == 3;
    if ((!is_whole_row(&of) && !short_row) || is_texel(of.of) || of.of == no->of) return 0;
    while (n < 4 && join->in[n].of == of.of && join->in[n].lane[0] == n && !join->in[n].negative && !join->in[n].absolute) ++n;
    if (n == 4) return 0;
    if (short_row) { /* a vector of three lanes lies in registers of its own */
        Term *y = copy_of(s,&of,4);
        y->live = 7;
        y->in[0].lane[3] = LANE_Z;
        y->in[0].unified = 1;
        y->stored = y->split = 1;
        y->web = new_web(s,BANK_NONE,4,y);
        y->web->chained = 1; /* it takes what the other values leave */
        of = plain_use(y);
    }
    for (unsigned l = n; l < 4; ++l) if (built ? !equal_uses(join->in+l,no->of->in+l,1) : join->in[l].of != no->of || join->in[l].lane[0] != l || join->in[l].negative || join->in[l].absolute) return 0;
    Term *g = NEW(s->cg,Term), *mask = t->in[0].of;
    if (!compares) {
        Ref zero = term_literal(s->p,BASE_FLOAT,0);
        if (t->in[0].negative || t->in[0].absolute || mask->base != BASE_FLOAT || !is_even(t->in,4)) return 0;
        mask = NEW(s->cg,Term);
        mask->kind = masks[arm == 2][t->kind-TERM_IF_EQ];
        mask->base = BASE_FLOAT;
        mask->width = mask->live = 1;
        mask->count = 2;
        mask->place = t->place;
        mask->in[0] = t->in[0];
        mask->in[1] = term_use(s->p,&zero,1);
    }
    *g = *t;
    g->kind = TERM_IF_NE;
    g->in[0] = plain_use(mask);
    g->in[1] = *yes;
    g->in[2] = of;
    g->carries = (uint8_t)(is_value(no) || built);
    if (built || short_row) { /* it takes the other lanes from what has been put together */
        Term *y = NEW(s->cg,Term);
        *y = *join;
        memset(&y->users,0,sizeof y->users);
        for (unsigned l = 0; l < 4; ++l) if (l < n ? short_row : built) { y->in[l] = plain_use(l < n ? of.of : no->of); y->in[l].lane[0] = (uint8_t)l; }
        g->in[1] = plain_use(y);
    }
    memset(&g->users,0,sizeof g->users);
    guard(s,g);
    g->both = 1; /* what the statement moves is not read in front of it */
    if (g->kind != TERM_GUARD) cg_fail(s->cg,NULL,"this condition is not supported");
    if (!term_is_chain(mask) && !is_switch(g->in[0].of) && !is_texel(no->of)) g->in[2].of->in[0].unified = 0; /* the selection has loaded the old value */
    t->in[arm] = plain_use(g);
    if (!term_is_chain(mask) && !is_switch(g->in[0].of)) t->fills = g;
    return 1;
}
/* The comparison of a selection as one that sets a predicate. */
static Term *test_of(Select *s, Term *mask, int first) {
    static const uint8_t relations[] = {REL_EQ,REL_NE,REL_LT,REL_LE,REL_GT,REL_GE};
    Term *test = first ? NULL : mask->guard; /* the first part of a condition is always tested right before the other one */
    if (!test) {
        test = NEW(s->cg,Term);
        if (!first) mask->guard = test;
        test->kind = TERM_TEST;
        test->base = BASE_BOOL;
        test->width = test->live = 1;
        test->count = 2;
        test->guards = 1;
        test->place = mask->place;
        test->relation = relations[mask->kind-TERM_MASK_EQ];
        if (mask->base != BASE_FLOAT && mask->base != BASE_HALF) test->base = mask->base;
        test->in[0] = mask->in[0];
        test->in[1] = mask->in[1];
        test->flags = mask->flags;
        test->flag = mask->flag;
        if (mask->count == 3) {
            if (!mask->flags && mask->when == WHEN_ALWAYS) cg_fail(s->cg,NULL,"internal error: a condition has lost its flags");
            test->count = 3;
            test->when = mask->when;
            test->in[2] = plain_use(test_of(s,mask->in[2].of,1));
        }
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
    Term *test = test_of(s,mask,0), *x, *base, *leaf = first->of;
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
/* The copy of a value that a predicate allows. Four constants lie in one row or in neighbouring slots. */
static Term *moved_value(Select *s, const Use *u, unsigned n) {
    if (u->of->kind == TERM_LITERAL && is_equal_literal(u,n)) {
        uint32_t first = 0;
        Term *x = copy_of(s,u,n);
        (void)term_constant(u,0,&first);
        if (is_hardware_constant(first)) x->constant = CONSTANT_BANK;
        return x;
    }
    if (u->of->kind != TERM_LITERAL || n != 4) {
        Term *x = copy_of(s,u,n);
        if (u->of->kind == TERM_ONE) x->moves = 1;
        return x;
    }
    uint32_t bits[4];
    for (unsigned l = 0; l < 4; ++l) (void)term_constant(u,l,bits+l);
    int slot = is_float_slot(bits,4,0);
    Use row = plain_use(term_constants(s->p,BASE_FLOAT,bits,4));
    Term *y = copy_of(s,&row,4);
    if (slot) {
        y->constant = CONSTANT_BANK;
        y->slot = (uint8_t)slot;
    }
    return y;
}
/* What only one value of a selection needs. The SDK computes it behind the condition. */
enum { MOST_INNER = 64 };
typedef struct { Term *of[MOST_INNER]; unsigned count, cost; } Inner;
static int is_inner(const Inner *x, const Term *t) {
    for (unsigned i = 0; i < x->count; ++i) if (x->of[i] == t) return 1;
    return 0;
}
static int is_result(const Select *s, const Term *t) {
    for (uint32_t i = 0; i < s->p->results.count; ++i) for (unsigned l = 0; l < s->p->results.items[i].width; ++l) if (s->p->results.items[i].lane[l].of == t) return 1;
    return 0;
}
static int is_read_by(const Term *t, const Inner *x, const Term *top) {
    for (uint32_t i = 0; i < t->users.count; ++i) if (t->users.items[i] != top && !is_inner(x,t->users.items[i])) return 0;
    return 1;
}
/* The result of a statement in front of the one that t stands for. */
static int is_earlier(const Term *t, const Term *y) {
    if (y->kind == TERM_SAMPLE) return !y->part && t->body; /* a lookup stays where the source has it */
    return t->body && y->body && (y->kind == TERM_GUARD || term_is_choice(y)) && y->body < t->body;
}
static void find_inner(const Select *s, const Term *t, const Use *u, Inner *x) {
    x->count = x->cost = 0;
    if (term_is_leaf(u->of) || is_result(s,u->of) || is_earlier(t,u->of) || t->in[1].of == t->in[2].of || !is_read_by(u->of,x,t)) return;
    x->of[x->count++] = u->of;
    for (int more = 1; more;) {
        more = 0;
        for (unsigned i = 0; i < x->count; ++i) for (unsigned k = 0; k < x->of[i]->count; ++k) {
            Term *y = x->of[i]->in[k].of;
            if (term_is_leaf(y) || is_inner(x,y) || is_result(s,y) || is_earlier(t,y) || !is_read_by(y,x,NULL) || x->count == MOST_INNER) continue;
            x->of[x->count++] = y;
            more = 1;
        }
    }
    x->cost = has_constant(u,t->width);
    for (unsigned i = 0; i < x->count; ++i) x->cost -= product_at(x->of[i]) >= 0;
    for (unsigned i = 0; i < x->count; ++i) {
        unsigned kind = x->of[i]->kind;
        x->cost += kind == TERM_SAMPLE || kind == TERM_GUARD ? 2 : kind == TERM_ONE ? has_constant(x->of[i]->in,x->of[i]->width) && !term_is_leaf(x->of[i]->in[0].of) : kind != TERM_COPY; /* constants and other lanes are put beside a value */
    }
}
static void leave_term(Term *x, Term *t, unsigned at) {
    x->users.items = NULL;
    x->users.count = 0;
    x->placed = x->width == 1 && term_is_pair(x) && !x->alike && !x->narrow;
    x->shift = (uint8_t)at;
    x->split = 1;
    x->target = t;
}
/* Whether a value is the first lanes of a texel that only the block reads. */
static int gives_first_lanes(const Use *u, const Inner *inner, unsigned n) {
    return n < 4 && inner->count && inner->of[0] == u->of && u->of->kind == TERM_SAMPLE && u->of->base == BASE_FLOAT && u->of->part && !u->negative && !u->absolute && in_order(u,n);
}
/* The operation that gives lanes of a value in its block, or a copy of what others compute. */
static Term *block_value(Select *s, Term *t, const Use *u, const Inner *inner, unsigned at, unsigned n) {
    Term *of = u->of, *x;
    if (gives_first_lanes(u,inner,n) && !at && n == t->width) { /* it writes behind them as well */
        x = NEW(s->cg,Term);
        *x = *of;
    } else if (of->base == BASE_HALF && t->base == BASE_FLOAT && inner->count && inner->of[0] == of && !u->negative && !u->absolute && (term_is_pair(of) || of->kind == TERM_MAD)) { /* halves are converted behind their operation */
        x = copy_of(s,u,n);
        x->base = BASE_FLOAT;
        x->formed = 1;
        x->moves = 4;
        x->in[0].unified = 1;
        of->half = of->formed = of->split = of->stored = 1;
    } else if (inner->count && inner->of[0] == of && !u->negative && !u->absolute && !has_constant(u,n) && !only_uniforms(of) && of->kind != TERM_JOIN && of->kind != TERM_COPY && of->kind != TERM_ONE && !(term_is_choice(of) && (n > 1 || term_is_mask(of->in[0].of)))) {
        int plain = of->width == n && in_order(u,n);
        x = NEW(s->cg,Term);
        *x = *of;
        if (!plain && !(of->width == 1 && is_even(u,n)) && !(term_is_pair(of) || of->kind == TERM_MAD || of->kind == TERM_FRACTION)) x = copy_of(s,u,n);
        else if (!plain) { /* one value for all lanes or lanes in another order */
            x->width = (uint8_t)n;
            x->live = (uint8_t)((1u<<n)-1);
            for (unsigned k = 0; k < x->count && x->kind != TERM_DOT; ++k) x->in[k] = term_pick(of->in+k,u->lane,n);
        }
    } else if (of->kind == TERM_LITERAL) {
        Use v = *u;
        x = moved_value(s,u,n);
        if (n < 2 || is_equal_literal(u,n)) {
            Term *y = copy_of(s,&v,n > 1 ? 2 : 1); /* both halves read one pair */
            y->secondary = 1;
            y->spread = n > 1;
            if (n == 1 && is_hardware_constant(of->bits[u->lane[0]])) y->constant = CONSTANT_BANK;
            v = plain_use(y);
            for (unsigned l = 2; l < 4; ++l) v.lane[l] = (uint8_t)(n > 1 ? l-2 : 0);
            x = copy_of(s,&v,n);
        }
        x->in[0].unified = 1;
    } else {
        x = copy_of(s,u,n);
        x->in[0].unified = (uint8_t)(term_is_leaf(of) && x->kind == TERM_COPY);
    }
    if (t->base == BASE_FLOAT && x->base == BASE_FLOAT && !x->formed && (term_is_pair(x) || x->kind == TERM_MAD)) x->formed = FORMED_FLOAT;
    leave_term(x,t,at);
    return x;
}
static Term *jump_to(Select *s, Term *t, Term *exit, unsigned when) {
    Term *x = NEW(s->cg,Term);
    x->kind = exit ? TERM_JUMP : TERM_LABEL;
    x->exit = exit;
    x->when = (uint8_t)when;
    x->guard = when ? t->in[0].of : NULL;
    return x;
}
/* Whether nothing but the block and the condition reads lanes of the value that the block changes. */
static int is_changed(const Select *s, const Term *t, const Term *of, unsigned lanes, const Inner *inner, const Term *join) {
    for (uint32_t i = 0; i < of->users.count; ++i) {
        const Term *y = of->users.items[i];
        if (y == t || y == join || is_inner(inner,y) || reaches(t->in[0].of,y)) continue;
        if (is_ground(y) && y->target->jump && y->target->in[2].of != y && reaches(y->target,t)) continue; /* the statement around it keeps the variable on the other side */
        for (unsigned k = 0; k < y->count; ++k) for (unsigned l = 0; l < term_reads(y); ++l) if (y->in[k].of == of && y->in[k].lane[l] <= LANE_W && lanes>>y->in[k].lane[l] & 1) return 0;
    }
    for (uint32_t i = 0; i < s->p->results.count; ++i) for (unsigned l = 0; l < s->p->results.items[i].width; ++l) {
        const Ref *u = s->p->results.items[i].lane+l;
        if (u->of == of && u->lane <= LANE_W && lanes>>u->lane & 1) return 0;
    }
    return 1;
}
/* The operations and copies that change lanes of the first value, two of them at most. Returns 0 for other values. */
typedef struct { Use use; unsigned at, width; } Change;
static unsigned find_changes(const Use *u, const Use *first, unsigned n, Change *out) {
    const Term *join = u->of;
    unsigned count = 0;
    if (join->kind != TERM_JOIN || u->negative || u->absolute || !in_order(u,n)) return 0;
    for (unsigned l = 0, w; l < n; l += w) {
        const Use *x = join->in+l;
        w = 1;
        if (x->of == first->of && x->lane[0] == first->lane[l] && x->negative == first->negative && x->absolute == first->absolute) continue;
        if (count == 2 || x->negative || x->absolute || x->lane[0] > LANE_W) return 0;
        if (is_value(x)) {
            if (x->lane[0]) return 0;
            while (l+w < n && join->in[l+w].of == x->of && !join->in[l+w].negative && !join->in[l+w].absolute && join->in[l+w].lane[0] == (x->of->width == 1 ? 0 : w)) ++w;
            if (x->of->width != 1 && x->of->width != w) return 0;
        } else {
            if (!term_is_leaf(x->of)) return 0;
            while (l+w < n && join->in[l+w].of == x->of && !join->in[l+w].negative && !join->in[l+w].absolute && join->in[l+w].lane[0] == (x->of->kind == TERM_LITERAL ? x->lane[0] : x->lane[0]+w)) ++w;
        }
        Change *c = out+count++;
        memset(c,0,sizeof *c);
        c->use.of = x->of;
        for (unsigned i = 0; i < w; ++i) c->use.lane[i] = join->in[l+i].lane[0];
        c->at = l;
        c->width = w;
    }
    return count;
}
/* Takes the operation to the front of the list. */
static int bring_first(Inner *x, const Term *of) {
    for (unsigned i = 0; i < x->count; ++i) if (x->of[i] == of) { x->of[i] = x->of[0]; x->of[0] = (Term *)of; return 1; }
    return 0;
}
/* One value is changed in its registers when the other one is selected. */
/* Whether anything behind the selection t or its operation x reads what x changes of the variable whose registers w names. */
static int is_read_later(const Select *s, const Term *t, const Term *x, const Web *w) {
    const Term *of = !w ? NULL : w->over ? w->over->term : w->term;
    if (!of || (of->kind != TERM_INPUT && of->kind != TERM_QUERY)) return 0;
    unsigned low = w->over ? (unsigned)w->apart : 0, lanes = (((1u<<x->width)-1)<<x->shift)<<low;
    for (unsigned k = 0; k < x->count; ++k) if (x->in[k].of == of) return 1;
    for (uint32_t i = 0; i < of->users.count; ++i) {
        const Term *y = of->users.items[i];
        if (reaches(t,y)) continue;
        for (unsigned k = 0; k < y->count; ++k) for (unsigned l = 0; l < term_reads(y); ++l) if (y->in[k].of == of && y->in[k].lane[l] <= LANE_W && lanes>>y->in[k].lane[l] & 1) return 1;
    }
    for (uint32_t i = 0; i < s->p->results.count; ++i) for (unsigned l = 0; l < s->p->results.items[i].width; ++l) {
        const Ref *u = s->p->results.items[i].lane+l;
        if (u->of == of && u->lane <= LANE_W && lanes>>u->lane & 1) return 1;
    }
    return 0;
}
/* How an operation outside of blocks reads the result of the selection t: 2 beside another vector, 1 beside single lanes, 0 when
 * there is none or it reads something that the operation x has read as well. */
static int computes_with(const Term *t, const Term *x) {
    int most = 0;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        int both = 0, narrow = 1;
        if (y->kind == TERM_GUARD || y->kind == TERM_TEST || y->kind == TERM_COPY || y->kind == TERM_PACK || y->kind == TERM_KEEP || (is_guarded(y) && y->target->jump)) continue;
        for (unsigned k = 0; k < x->count; ++k) for (unsigned j = 0; j < y->count; ++j) both = both || (x->in[k].of == y->in[j].of && x->in[k].of != t->in[1].of);
        for (unsigned j = 0; j < y->count; ++j) narrow = narrow && y->width > 1 && (y->in[j].of == t || is_even(y->in+j,y->width));
        if (!both && most < 2-narrow) most = 2-narrow;
    }
    return most;
}
/* The selections that change the result of a block do so in its registers, where their operations read it, or in an internal copy.
 * That takes one word for the copy and one for each of them, against two for every vector in the registers. */
static void keep_registers(Select *s, Term *t) {
    while (t->target && t->target->kind == TERM_GUARD && t->target->in[1].of == t) {
        Term *last = t;
        unsigned words = 0, count = 0;
        int copied = 0;
        for (Term *z = t; z->target && z->target->kind == TERM_GUARD && z->target->in[1].of == z && !z->target->jump; z = last) {
            const Term *x = z->target->in[2].of;
            copied = copied || (x->kind == TERM_MAD && x->in[2].of != z && !is_even(x->in+2,x->width)) || is_read_later(s,z->target,x,t->web);
            words += x->width > 1 ? 2 : 1;
            ++count;
            last = z->target;
        }
        if (count && !(last->target && is_block_result(last->target) && last->target->in[1].of == last)) {
            int read = computes_with(last,last->in[2].of);
            copied = copied || (read ? words+(read == 2) >= count+1 : words > count+1);
        }
        Term *next = t->target, *x = next->in[2].of;
        if (count && copied) {
            Use u = plain_use(t);
            Term *copy = copy_of(s,&u,t->width);
            copy->target = next;
            copy->split = 1;
            for (unsigned k = 0; k < x->count; ++k) if (x->in[k].of == t) { x->in[k].of = copy; x->in[k].unified = 0; }
            next->in[1] = plain_use(copy);
            t->target = NULL;
            return;
        }
        if (!count) last = next; /* a block */
        for (; t != last; t = next) {
            next = t->target;
            x = next->in[2].of;
            next->stored = next->split = 1;
            if (!next->web) next->web = t->web;
            for (unsigned k = 0; k < x->count && !next->jump && term_is_pair(x); ++k) if (term_is_leaf(x->in[k].of) || x->in[k].of == t) x->in[k].unified = 1;
        }
    }
}
/* A varying or a texel that has been read before. Blocks change it in its registers. */
static int is_variable_value(const Inner *inner, const Term *t) { return t->kind == TERM_QUERY || t->kind == TERM_INPUT || (t->kind == TERM_SAMPLE && !is_inner(inner,t)); }
/* A vector with three lanes of a variable where they are only gets the other lane, when nothing else reads that. */
static void fill_variable(Select *s, Term *t, int texels) {
    Term *of = NULL;
    unsigned there = 0, other = 0;
    if (t->width != 4 || t->web) return;
    for (unsigned l = 0; l < 4; ++l) if ((t->in[l].of->kind == TERM_INPUT || (t->in[l].of->kind == TERM_QUERY && texels)) && t->in[l].of->base == BASE_FLOAT && t->in[l].of->width == 4) {
        unsigned n = 0;
        for (unsigned k = 0; k < 4; ++k) n += t->in[k].of == t->in[l].of && t->in[k].lane[0] == k && !t->in[k].negative && !t->in[k].absolute;
        if (n == 3) of = t->in[l].of;
    }
    if (!of) return;
    for (unsigned l = 0; l < 4; ++l) if (t->in[l].of == of && t->in[l].lane[0] == l && !t->in[l].negative && !t->in[l].absolute) ++there; else other = l;
    for (uint32_t i = 0; i < of->users.count; ++i) {
        const Term *y = of->users.items[i];
        if (y != t) return;
    }
    for (uint32_t i = 0; i < s->p->results.count; ++i) for (unsigned l = 0; l < s->p->results.items[i].width; ++l) if (s->p->results.items[i].lane[l].of == of) return;
    if (there == 3 && t->in[other].of != of) t->web = leaf_web(s,of);
}
/* Whether the computation of t inside of a block reads these lanes of a variable. */
static int reads_range(const Term *t, const Term *of, unsigned lanes, const Inner *inner) {
    if (term_is_leaf(t) || !is_inner(inner,t)) return 0;
    for (unsigned k = 0; k < t->count; ++k) {
        for (unsigned l = 0; l < term_reads(t) && t->in[k].of == of; ++l) if (t->in[k].lane[l] <= LANE_W && lanes>>t->in[k].lane[l] & 1) return 1;
        if (reads_range(t->in[k].of,of,lanes,inner)) return 1;
    }
    return 0;
}
static int use_reads(const Use *u, unsigned width, const Term *of, unsigned lanes, const Inner *inner) {
    for (unsigned l = 0; l < width && u->of == of; ++l) if (u->lane[l] <= LANE_W && lanes>>u->lane[l] & 1) return 1;
    return reads_range(u->of,of,lanes,inner);
}
/* A row that the secondary program puts together. Blocks copy it like a uniform. */
static int joins_uniforms(const Term *t) {
    for (unsigned k = 0; k < t->count && t->kind == TERM_JOIN; ++k) if (!only_uniforms(t->in[k].of)) return 0;
    return t->kind == TERM_JOIN;
}
static int leap(Select *s, Term *t, const Use *op, const Use *first, Inner *inner, unsigned at, unsigned width, int positive, const Change *next) {
    Term *of = first->of, *join = t->in[positive ? 1 : 2].of, *base;
    unsigned n = t->width, low = first->lane[0];
    int leaf = is_variable_value(inner,of), chosen = term_is_choice(of) && !only_uniforms(of) && !is_inner(inner,of), there = !leaf && !term_is_leaf(of) && !only_uniforms(of) && !joins_uniforms(of) && !chosen;
    int plain = !first->negative && !first->absolute && low <= LANE_W;
    for (unsigned l = 1; l < n; ++l) plain = plain && first->lane[l] == low+l;
    int changed = !plain && of->kind != TERM_SAMPLE && leaf && n == 4 && width == n && !next; /* other lanes or signs of a variable have registers of their own */
    if ((!leaf && !there && !chosen) || (chosen && (low || of->width != n || of->target)) || (low && of->kind == TERM_SAMPLE) || (!plain && !changed) || op->negative || op->absolute || (!inner->count && !term_is_leaf(op->of))) return 0;
    if (there && (low || of->width != n || of->kind == TERM_COPY || of->kind == TERM_ONE || of->kind == TERM_SAMPLE || of->kind == TERM_GUARD || term_is_choice(of) || of->target || of->stored)) return 0;
    if (join != op->of && (join->users.count > 1 || is_result(s,join))) return 0;
    unsigned lanes = (((1u<<width)-1)<<at | (next ? ((1u<<next->width)-1)<<next->at : 0u))<<low;
    if (changed) lanes = 0;
    if (!is_changed(s,t,of,lanes,inner,join) || (there && !is_changed(s,t,of,15,inner,join))) return 0;
    if (next && leaf && (use_reads(&next->use,next->width,of,((1u<<width)-1)<<at<<low,inner) || (width < next->width && use_reads(op,width,of,((1u<<next->width)-1)<<next->at<<low,inner)))) return 0; /* one part would replace what the other one reads */
    (void)bring_first(inner,op->of);
    if (gives_first_lanes(op,inner,width) && !at && width == n && !changed && !is_changed(s,t,of,15,inner,join)) return 0;
    Term *x = block_value(s,t,op,inner,at,width), *y = NULL;
    if (next) {
        (void)bring_first(inner,next->use.of);
        y = block_value(s,t,&next->use,inner,next->at,next->width);
    }
    t->in[0] = plain_use(test_of(s,t->in[0].of,0));
    t->exit = jump_to(s,t,NULL,WHEN_ALWAYS);
    t->jump = jump_to(s,t,t->exit,positive ? WHEN_NOT_P0 : WHEN_P0);
    if (changed) {
        base = copy_of(s,first,n);
        base->in[0].unified = 1;
        base->target = t;
        base->split = 1;
    } else if (leaf) {
        base = copy_of(s,first,n);
        base->in[0].unified = 1;
        t->web = leaf_web(s,of);
        if (low) { /* it begins at another lane of the variable */
            t->web = new_web(s,BANK_PA,n,t);
            t->web->over = of->web;
            t->web->apart = (int8_t)low;
            t->web->covered = (uint8_t)((1u<<n)-1);
        }
        base->target = t;
        base->split = 1;
    } else if (chosen) { /* it is selected in an internal register first */
        base = copy_of(s,first,n);
        base->target = t;
        base->split = base->stored = 1;
        for (unsigned i = 0; i < inner->count+2u; ++i) { /* and the block reads what has been moved out */
            Term *z = i < inner->count ? inner->of[i] : i == inner->count ? x : y;
            for (unsigned k = 0; z && k < z->count; ++k) if (z->in[k].of == of) { z->in[k].of = base; z->in[k].unified = 1; }
        }
    } else {
        base = of;
        base->stored = base->users.count > 1;
        base->shift = 0;
        base->split = 1;
        if (of->kind == TERM_JOIN) {
            base->stored = 1;
            fill_variable(s,base,1);
        } /* it is put together in registers of its own, which the block takes over */
        else base->target = t;
    }
    t->stored = t->split = 1; /* what follows reads it like a variable */
    t->in[1] = plain_use(base);
    t->in[2] = plain_use(x);
    if (y) {
        t->in[3] = plain_use(y);
        t->count = 4;
    }
    t->kind = TERM_GUARD;
    count_users(s);
    keep_registers(s,t);
    return 1;
}
/* The same for halves, as long as all operations are of halves. A float that the block changes is converted first. */
static int has_lookup(const Inner *x) {
    for (unsigned i = 0; i < x->count; ++i) if (x->of[i]->kind == TERM_SAMPLE && x->of[i]->part) return 1;
    return 0;
}
/* Whether only the coordinates of lookups in the block read t. */
static int is_inner_coordinate(const Inner *x, const Term *t) {
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if (!is_inner(x,y) || (y->kind != TERM_SAMPLE && !(y->base == BASE_FLOAT && is_inner_coordinate(x,y)))) return 0;
    }
    return t->users.count > 0;
}
static int is_half_block(const Inner *x, const Use *u, const Use *first, unsigned n, int returned) {
    if (u->negative || u->absolute || !in_order(u,n) || !x->count || x->of[0] != u->of) return 0;
    if (returned && u->of->base == BASE_FLOAT && (term_is_pair(u->of) || u->of->kind == TERM_MAD) && u->of->width == n) { /* the last operation converts its result */
        const Term *t = u->of;
        for (unsigned i = 1; i < x->count; ++i) {
            const Term *y = x->of[i];
            if (y->base == BASE_FLOAT && ((y->kind == TERM_SAMPLE && y->part) || is_inner_coordinate(x,y))) continue;
            if (y->base != BASE_FLOAT || !(term_is_pair(y) || y->kind == TERM_MAD) || y->width != n) return 0;
            for (unsigned k = 0; k < y->count; ++k) if (!is_inner(x,y->in[k].of) && !term_is_leaf(y->in[k].of)) return 0;
        }
        for (unsigned k = 0; k < t->count; ++k) {
            const Term *z = t->in[k].of;
            if (!is_inner(x,z) && !(term_is_leaf(z) && (z->kind == TERM_LITERAL || z->base == BASE_FLOAT))) return 0;
        }
        return 1;
    }
    for (unsigned i = 0; i < x->count; ++i) {
        const Term *y = x->of[i];
        if (y->kind == TERM_SAMPLE && y->base == BASE_HALF && y->part) continue;
        if (y->base == BASE_FLOAT && is_inner_coordinate(x,y)) continue;
        if (y->base != BASE_HALF || !(term_is_pair(y) || y->kind == TERM_MAD) || y->width != n) return 0;
        for (unsigned k = 0; k < y->count; ++k) {
            const Term *z = y->in[k].of;
            if (is_inner(x,z) || (term_is_leaf(z) && (z->kind == TERM_LITERAL || z->kind == TERM_INPUT || z->base == BASE_HALF || (first && z == first->of && in_order(y->in+k,n))))) continue;
            return 0;
        }
    }
    return 1;
}
static Term *half_value(Select *s, Term *t, const Use *u, const Inner *inner) {
    Term *x;
    if (inner->count) {
        x = NEW(s->cg,Term);
        *x = *u->of;
        x->half = x->formed = x->kind != TERM_SAMPLE;
    } else {
        Use v = unpacked(u);
        if (v.of->kind == TERM_LITERAL) {
            uint32_t bits[4];
            for (unsigned l = 0; l < 4; ++l) bits[l] = v.of->bits[v.lane[l]];
            v = plain_use(term_constants(s->p,BASE_HALF,bits,4));
            Term *y = half_copy(s,&v,4);
            y->secondary = 1;
            v = plain_use(y);
        } else if (v.of->kind == TERM_UNIFORM && v.of->base != BASE_HALF) v = packed_uniform(s,&v,0,4);
        x = half_copy(s,&v,t->width);
    }
    leave_term(x,t,0);
    return x;
}
/* Lookups behind a condition that is not uniform get the derivatives of their coordinates. */
static void add_slopes(Select *s, const Inner *x) {
    for (unsigned i = 0; i < x->count; ++i) {
        Term *t = x->of[i], *both = NULL;
        if (t->kind != TERM_SAMPLE || !t->steep || t->lookup != TEXTURE_PLAIN) continue;
        for (unsigned j = 0; j < x->count && !both; ++j) if (x->of[j]->kind == TERM_SAMPLE && x->of[j]->lookup == TEXTURE_GRADIENT && equal_uses(x->of[j]->in,t->in,2)) both = x->of[j]->in[1].of;
        if (!both) {
            Term *of[2];
            both = NEW(s->cg,Term);
            both->kind = TERM_SLOPES;
            both->base = BASE_FLOAT;
            both->width = 4;
            both->count = 2;
            both->live = 15;
            both->place = t->place;
            both->stored = both->split = 1;
            for (unsigned k = 0; k < 2; ++k) {
                Term *y = of[k] = NEW(s->cg,Term);
                y->kind = k ? TERM_DDY : TERM_DDX;
                y->base = BASE_FLOAT;
                y->width = 2;
                y->live = 3;
                y->count = 1;
                y->place = t->place;
                y->in[0] = t->in[0];
                y->in[0].unified = 1;
                y->in[0].lane[2] = y->in[0].lane[0];
                y->in[0].lane[3] = y->in[0].lane[1];
                y->split = 1;
                y->target = both;
                y->shift = (uint8_t)(2*k);
                both->in[k] = plain_use(y);
                both->in[k].lane[2] = LANE_X;
                both->in[k].lane[3] = LANE_Y;
            }
            int early = is_hoisted(t->in[0].of);
            of[early ? 0 : 1]->after = of[early ? 1 : 0];
        }
        t->in[1] = plain_use(both);
        t->count = 2;
        t->lookup = TEXTURE_GRADIENT;
    }
}
static int finds_steep(const Term *t, unsigned depth, Search q) {
    if (t->kind == TERM_SAMPLE) return t->steep;
    if (!enters(visit_of(t),q,depth)) return 0;
    for (unsigned k = 0; k < t->count && depth && !term_is_leaf(t) && t->kind != TERM_GUARD; ++k) if (finds_steep(t->in[k].of,depth-1,q)) return 1;
    return 0;
}
static int is_steep(const Term *t, unsigned depth) { return finds_steep(t,depth,new_search(t)); }
static Term *set_to(Select *s, unsigned relation) {
    Term *x = NEW(s->cg,Term);
    x->kind = TERM_SET;
    x->relation = (uint8_t)relation;
    return x;
}
/* The branches around the blocks of t when they have derivatives. */
static void add_relays(Select *s, Term *t) {
    int first = t->leave && is_steep(t->in[1].of,16), second = 0;
    for (unsigned k = 2; k < t->count; ++k) second = second || is_steep(t->in[k].of,16);
    if (!first && !second) return;
    if (!first || !t->leave) (t->leave ? t->leave : t->jump)->sync = 1;
    if (t->leave && !first) return;
    Term **r = t->relays = cg_alloc(s->cg,RELAYS*sizeof *r);
    if (!t->leave) {
        r[RELAY_LABEL] = jump_to(s,t,NULL,WHEN_ALWAYS);
        r[RELAY_JUMP] = jump_to(s,t,r[RELAY_LABEL],t->jump->when);
    } else if (!second) {
        r[RELAY_LAST] = jump_to(s,t,t->exit,WHEN_ALWAYS);
        r[RELAY_LAST]->sync = 1;
    }
    else {
        r[RELAY_MIDDLE] = jump_to(s,t,NULL,WHEN_ALWAYS);
        r[RELAY_LEAVE] = jump_to(s,t,r[RELAY_MIDDLE],WHEN_ALWAYS);
        r[RELAY_FALSE] = set_to(s,REL_NE);
        r[RELAY_TRUE] = set_to(s,REL_EQ);
        r[RELAY_LABEL] = jump_to(s,t,NULL,WHEN_ALWAYS);
        r[RELAY_JUMP] = jump_to(s,t,r[RELAY_LABEL],WHEN_NOT_P0);
        r[RELAY_LAST] = jump_to(s,t,t->exit,WHEN_NOT_P0);
        t->leave->exit = r[RELAY_MIDDLE];
        r[RELAY_LEAVE]->sync = r[RELAY_LAST]->sync = 1;
    }
}
static int fork_halves(Select *s, Term *t) {
    Inner yes, no;
    unsigned n = t->width;
    if (t->base != BASE_HALF || n != 4 || s->cg->hints.unguarded || only_uniforms(t)) return 0;
    find_inner(s,t,t->in+1,&yes);
    find_inner(s,t,t->in+2,&no);
    if (!has_lookup(&yes) && !has_lookup(&no)) return 0;
    add_slopes(s,&yes);
    add_slopes(s,&no);
    if (unpacked(t->in+1).of->kind == TERM_UNIFORM) yes.count = 0;
    if (unpacked(t->in+2).of->kind == TERM_UNIFORM) no.count = 0;
    const Use *op = no.count ? NULL : t->in+2, *first = op;
    if (!op && !yes.count) first = t->in+1;
    int computed = 0; /* a value without lookups is computed in front of the branch */
    if (t->returned) for (unsigned k = 0; k < 2; ++k) note_judged(s,t->in[0].of->in[k].of);
    if (t->returned && !first && has_lookup(&yes) != has_lookup(&no)) {
        const Use *u = t->in+(has_lookup(&yes) ? 2 : 1);
        if (!only_uniforms(u->of) && arm_of(t,u) == ARM_COMPUTED) {
            first = u;
            computed = 1;
            (u == t->in+1 ? &yes : &no)->count = 0;
        }
    }
    if (yes.count && !is_half_block(&yes,t->in+1,first,n,t->returned)) return 0;
    if (no.count && !is_half_block(&no,t->in+2,first,n,t->returned)) return 0;
    int single = first && !first->negative && !first->absolute && in_order(first,n) && is_variable_value(&no,first->of) && is_variable_value(&yes,first->of);
    if (first && !single && !computed && !only_uniforms(first->of)) return 0;
    if (single || computed) {
        int positive = first == t->in+2;
        Term *leaf = first->of, *base, *x = half_value(s,t,t->in+(positive ? 1 : 2),positive ? &yes : &no);
        const Inner *inner = positive ? &yes : &no;
        if (computed) {
            base = NEW(s->cg,Term);
            *base = *leaf;
            base->users.items = NULL;
            base->users.count = 0;
            base->half = base->formed = 1;
        } else base = half_copy(s,first,n);
        base->target = t;
        base->split = 1;
        if (computed) ;
        else if (leaf->base == BASE_HALF) t->web = leaf_web(s,leaf);
        else for (unsigned i = 0; i < inner->count; ++i) {
            Term *y = inner->of[i] == t->in[positive ? 1 : 2].of ? x : inner->of[i];
            for (unsigned k = 0; k < y->count && y->kind != TERM_SAMPLE && y->base == BASE_HALF; ++k) if (y->in[k].of == leaf) y->in[k].of = base;
            if (term_is_pair(y) && y->in[0].of == base && y->in[1].of->kind == TERM_SAMPLE && !y->in[0].negative && !y->in[1].negative) { /* the texel is the first factor */
                Use u = y->in[0];
                y->in[0] = y->in[1];
                y->in[1] = u;
            }
        }
        t->in[0] = plain_use(test_of(s,t->in[0].of,0));
        t->exit = jump_to(s,t,NULL,WHEN_ALWAYS);
        t->jump = jump_to(s,t,t->exit,positive ? WHEN_NOT_P0 : WHEN_P0);
        t->in[1] = plain_use(base);
        t->in[2] = plain_use(x);
    } else {
        Term *a = half_value(s,t,t->in+2,&no), *b = half_value(s,t,t->in+1,&yes);
        t->in[0] = plain_use(test_of(s,t->in[0].of,0));
        t->exit = jump_to(s,t,NULL,WHEN_ALWAYS);
        t->other = jump_to(s,t,NULL,WHEN_ALWAYS);
        t->jump = jump_to(s,t,t->other,WHEN_P0);
        t->leave = jump_to(s,t,t->exit,WHEN_ALWAYS);
        t->in[1] = plain_use(a);
        t->in[2] = plain_use(b);
    }
    t->stored = t->split = 1;
    t->half = t->formed = 1;
    t->kind = TERM_GUARD;
    add_relays(s,t);
    ++s->jumps;
    count_users(s);
    return 1;
}
/* A lookup whose lanes keep their places is written to the registers of the result, and the other lanes over it: those of a variable
 * or a constant. The first lane has to come from the texel, or all others from a uniform. */
/* Two lanes from an operation and a constant ----------------------------------- */

static int is_lane_operation(const Term *x) { return !term_is_leaf(x) && x->width == 1 && x->base == BASE_FLOAT && x->users.count == 1 && (term_is_pair(x) || x->kind == TERM_MAD) && !x->target && !x->web; }
/* A lane beside a constant that the selectors name. */
static Use lane_beside(const Use *u, unsigned constant) {
    Use x = term_pick(u,(const uint8_t[4]){0,0,0,0},2);
    x.lane[1] = (uint8_t)constant;
    return x;
}
/* (c, a*b) is a vector of which the operation computes the second lane. */
static void lead_constant(Select *s, Term *t) {
    static const uint32_t constants[] = {0,0x3f800000u,0x40000000u,0x3f000000u};
    for (unsigned k = 0; k < (t->kind == TERM_SAMPLE ? 1u : t->count); ++k) {
        Use *u = t->in+k;
        if (u->lane[0] <= LANE_W || u->lane[0] > LANE_0+3 || (t->kind == TERM_MUL && u->lane[0] == LANE_1) || u->lane[1] != LANE_X || !is_lane_operation(u->of)) continue;
        Use number = plain_use(term_constants(s->p,BASE_FLOAT,constants+(u->lane[0]-LANE_0),1));
        Term *x = u->of, *join = NEW(s->cg,Term), *y = copy_of(s,&number,1);
        y->secondary = 1;
        y->constant = CONSTANT_BANK;
        join->kind = TERM_JOIN;
        join->base = BASE_FLOAT;
        join->width = join->count = 2;
        join->live = 3;
        join->place = x->place;
        join->in[0] = plain_use(y);
        join->in[1] = plain_use(x);
        uint8_t negative = u->negative, absolute = u->absolute;
        *u = plain_use(join);
        u->negative = negative;
        u->absolute = absolute;
        if (k == 1 && term_is_pair(t) && term_is_leaf(t->in[0].of) && !reaches(x,t->in[0].of)) { Use v = t->in[0]; t->in[0] = t->in[1]; t->in[1] = v; } /* the value comes first */
    }
}
/* A uniform beside a constant is a vector of the secondary program, which does not lie over the uniform. */
/* The constant factor of such a number lies in the literal pool. */
static void pool_factor(Select *s, Term *t) {
    t->numeric = (uint8_t)adds_number(s,t);
    for (unsigned k = 0; k < 2 && adds_number(s,t); ++k) {
        if (t->in[k].of->kind != TERM_LITERAL || t->in[k].of->pooled) continue;
        Term *x = NEW(s->cg,Term);
        *x = *t->in[k].of;
        x->pooled = 1;
        t->in[k].of = x;
    }
}
static Use filled_uniform(Select *s, Use u) {
    uint8_t negative = u.negative;
    u.negative = 0;
    if (u.of->kind == TERM_LITERAL && !u.of->pooled) { /* a number lies in the literal pool */
        Term *x = NEW(s->cg,Term);
        *x = *u.of;
        x->pooled = 1;
        u.of = x;
    }
    Term *y = copy_of(s,&u,2);
    y->secondary = 1;
    y->apart = 1;
    u = plain_use(y);
    u.negative = negative;
    return u;
}
/* A sum with (a*b, c) is one with the product of (a, c) and (b, c). */
static void spread_product(Select *s, Term *t) {
    if (t->kind != TERM_ADD) return;
    for (unsigned k = 0; k < 2; ++k) {
        const Use *u = t->in+k;
        const Term *x = u->of;
        if (u->lane[0] != LANE_X || (u->lane[1] != LANE_0 && u->lane[1] != LANE_1) || u->absolute || !is_lane_operation(x) || x->kind != TERM_MUL) continue;
        unsigned at = only_uniforms(x->in[0].of) && !only_uniforms(x->in[1].of);
        Use a = lane_beside(x->in+at,u->lane[1]), b = lane_beside(x->in+!at,u->lane[1]), other = t->in[!k];
        if (x->in[0].absolute || x->in[1].absolute || x->in[0].of->base != BASE_FLOAT || x->in[1].of->base != BASE_FLOAT) continue;
        b.negative ^= (uint8_t)(u->negative ^ a.negative);
        a.negative = 0;
        if (only_uniforms(x)) continue;
        if (only_uniforms(b.of)) b = filled_uniform(s,b);
        t->kind = TERM_MAD;
        t->count = 3;
        t->product = x->place;
        t->in[0] = a;
        t->in[1] = b;
        t->in[2] = other;
        return;
    }
}
/* The operand (a*b, c) of a sum with a product is the product of (a, c) and (b, 1), and one with a uniform a vector as well. */
static void spread_operands(Select *s, Term *t) {
    for (unsigned k = 0; k < 3; ++k) {
        Use *u = t->in+k;
        const Term *x = u->of;
        if (x->kind == TERM_LITERAL || x->base != BASE_FLOAT || !has_constant(u,2) || u->absolute) continue;
        if (only_uniforms(x)) { *u = filled_uniform(s,*u); continue; }
        if (u->lane[0] != LANE_X || (u->lane[1] != LANE_0 && u->lane[1] != LANE_1) || !is_lane_operation(x) || x->kind != TERM_MUL || x->in[0].absolute || x->in[1].absolute) continue;
        unsigned at = only_uniforms(x->in[0].of) && !only_uniforms(x->in[1].of);
        if (!only_uniforms(x->in[!at].of) || x->in[!at].of->kind == TERM_LITERAL || x->in[at].of->base != BASE_FLOAT) continue;
        Term *y = NEW(s->cg,Term);
        *y = *x;
        y->users.items = NULL;
        y->users.count = 0;
        y->width = 2;
        y->live = 3;
        y->in[0] = lane_beside(x->in+at,u->lane[1]);
        y->in[1] = filled_uniform(s,lane_beside(x->in+!at,LANE_1));
        Use v = plain_use(y);
        v.negative = u->negative;
        *u = v;
    }
}
static void arrange_pair(Select *s, Term *t) {
    if (t->kind == TERM_SAMPLE && t->lanes == 2 && t->in[0].of->base == BASE_FLOAT) { lead_constant(s,t); return; }
    if (is_register(s,t) || t->width != 2 || t->base != BASE_FLOAT || t->live != 3 || only_uniforms(t) || !(term_is_pair(t) || t->kind == TERM_MAD)) return;
    spread_product(s,t);
    lead_constant(s,t);
    if (t->kind == TERM_MAD) spread_operands(s,t);
}
/* Statements inside of blocks --------------------------------------------------
 * The result of the inner statement and that of the outer one share their registers: those of the variable that the inner
 * one changes, unless the block still reads it. The other side of the outer statement copies its value there. */

/* The statement whose result is the value k of a block, as long as nothing else reads it. */
static Term *inner_of(const Term *t, unsigned k) {
    Term *x = t->in[k].of, *inner = x->kind == TERM_COPY ? x->in[0].of : NULL;
    if (!inner || inner->kind != TERM_GUARD || inner->relays || x->shift || x->width != t->width || inner->width != t->width || !is_plain(x->in,x->width) || inner->target || inner->base != t->base) return NULL;
    return inner->users.count == 1 && (inner->count == 3 || inner->jump) ? inner : NULL;
}
static int reads_lanes(const Term *x, const Term *of, int others) { /* others: only lanes in other places */
    for (unsigned k = 0; k < x->count; ++k) for (unsigned l = 0; l < term_reads(x); ++l)
        if (x->in[k].of == of && x->in[k].lane[l] <= LANE_W && (!others || x->width == 1 || x->kind == TERM_DOT || x->in[k].lane[l] != x->shift+l)) return 1;
    return 0;
}
/* Whether the statement reads the variable of once it has changed the registers of its result. */
static int reads_past(const Term *x, const Term *base, const Term *of) { /* not through the value that is changed */
    for (unsigned k = 0; k < x->count; ++k) if (x->in[k].of != base && reaches(x->in[k].of,of)) return 1;
    return 0;
}
static int reads_changed(const Term *t, const Term *of) {
    const Term *base = t->in[1].of, *x = t->in[2].of;
    if (t->jump) { /* either side ends with one operation that writes the result */
        if (!t->leave && !(base->kind == TERM_COPY && base->in[0].of == of)) { /* the first value is written in front of the branch */
            if (x->kind == TERM_GUARD || reads_past(x,base,of) || reads_past(t->in[0].of,base,of)) return 1;
        }
        for (unsigned k = 1; k < 3; ++k) if (t->in[k].of->kind == TERM_GUARD ? reads_changed(t->in[k].of,of) : reads_lanes(t->in[k].of,of,1)) return 1;
        return 0;
    }
    if (base->kind == TERM_GUARD) return reads_changed(base,of) || reads_past(x,base,of) || reads_past(t->in[0].of,base,of);
    if (base->kind == TERM_COPY && base->in[0].of == of) return reads_lanes(x,of,1);
    return reads_past(x,base,of) || reads_lanes(base,of,1) || (base->kind != TERM_COPY && reads_past(t->in[0].of,base,of));
}
/* Whether nothing behind the block t reads the variable. */
static int is_left(const Select *s, const Term *t, const Term *of) {
    if (of->kind != TERM_INPUT && of->kind != TERM_QUERY) return 0;
    for (uint32_t i = 0; i < of->users.count; ++i) {
        const Term *y = of->users.items[i];
        int around = reaches(t,y);
        for (const Term *x = t; x->nest && !around; x = x->nest) around = reaches(x->nest->in[0].of,y) || (x->nest->in[1].of != x && reaches(x->nest->in[1].of,y)) || (x->nest->in[2].of != x && reaches(x->nest->in[2].of,y));
        if (!around) return 0;
    }
    return !is_result(s,of);
}
/* The parts of a statement of its own that has no block compute into registers, not into internal ones. */
static void settle_parts(Term *t) {
    Term *base = t->in[1].of, *x = t->in[2].of;
    if (base->kind == TERM_GUARD) settle_parts(base);
    else {
        base->split = 1;
        for (unsigned j = 0; j < base->count; ++j) if (term_is_leaf(base->in[j].of)) base->in[j].unified = 1;
        if (base->kind == TERM_COPY && term_is_leaf(base->in[0].of)) for (unsigned j = 0; j < x->count; ++j) if (x->in[j].of == base->in[0].of) x->in[j].of = base; /* it reads what it changes */
    }
    t->stored = t->split = 1;
    t->web = NULL;
    if (t->jump) return;
    x->split = 1;
    for (unsigned j = 0; j < x->count; ++j) if (term_is_leaf(x->in[j].of) || x->in[j].of == base) x->in[j].unified = 1;
    for (unsigned j = 0; j < 2 && t->in[0].of->kind == TERM_TEST; ++j) if (t->in[0].of->in[j].of == base) t->in[0].of->in[j].unified = 1;
    if (term_is_pair(x) && x->width > 1 && !x->in[0].negative && !x->in[1].negative && !x->in[0].absolute && !x->in[1].absolute) { /* a variable that is changed at once is the first factor, a value the second one */
        int first = base->kind == TERM_COPY;
        if (x->in[first].of == base && x->in[!first].of != base) { Use u = x->in[0]; x->in[0] = x->in[1]; x->in[1] = u; }
    }
}
/* Both values get a block, the one of the false condition first. */
static void part_arms(Select *s, Term *t) {
    Term *base = t->in[1].of, *x = t->in[2].of;
    int positive = t->jump->when == WHEN_NOT_P0;
    if (base->kind != TERM_COPY) { /* an operation of its own is done in front of the branch */
        Use u = plain_use(base);
        base->target = NULL;
        base->stored = base->split = 1;
        base = copy_of(s,&u,t->width);
        base->target = t;
        base->split = 1;
        base->in[0].unified = 1;
    }
    t->in[1] = plain_use(positive ? base : x);
    t->in[2] = plain_use(positive ? x : base);
    t->other = jump_to(s,t,NULL,WHEN_ALWAYS);
    t->jump = jump_to(s,t,t->other,WHEN_P0);
    t->leave = jump_to(s,t,t->exit,WHEN_ALWAYS);
}
/* A statement in a block sets the predicate for itself, also when another one has the same condition. */
static Term *copy_test(Select *s, const Term *t) {
    Term *y = NEW(s->cg,Term);
    *y = *t;
    memset(&y->users,0,sizeof y->users);
    if (t->count == 3 && t->in[2].of->kind == TERM_TEST) y->in[2].of = copy_test(s,t->in[2].of);
    return y;
}
static void own_tests(Select *s, Term *t) {
    unsigned others = 0;
    if (t->kind != TERM_GUARD || t->in[0].of->kind != TERM_TEST || t->relays || t->in[0].of->flags) return;
    Term *test = t->in[0].of, *block = statement_around(t,32), *y;
    if (!block) return;
    if (block->kind == TERM_GUARD && block->in[0].of == test) return; /* the predicate still holds it */
    for (uint32_t i = 0; i < test->users.count; ++i) {
        Term *x = test->users.items[i];
        others += x->kind == TERM_TEST || (x->kind == TERM_GUARD && statement_around(x,32) != block);
    }
    if (!others) return;
    y = copy_test(s,test);
    for (uint32_t i = 0; i < test->users.count; ++i) { /* the parts of one statement share it */
        Term *x = test->users.items[i];
        if (x->kind != TERM_GUARD || statement_around(x,32) != block) continue;
        x->in[0] = plain_use(y);
        if (x->jump && x->jump->guard == test) x->jump->guard = y;
        if (x->leave && x->leave->guard == test) x->leave->guard = y;
    }
    count_users(s);
}
/* The registers of a block, which the statements behind it change as well. */
static void give_web(Term *t, Web *w) {
    Web *old = t->web;
    t->web = w;
    for (Term *z = t; old && z->target && z->target->kind == TERM_GUARD && z->target->in[1].of == z; z = z->target) if (z->target->web == old) z->target->web = w;
}
/* Whether something outside of the statement reads the value that it changes. */
static int needs_ground(const Term *t) {
    const Term *base = t;
    while (base->kind == TERM_GUARD && !base->leave) base = base->in[1].of;
    if (base->kind == TERM_GUARD || term_is_leaf(base) || base->kind == TERM_COPY) return 0;
    for (uint32_t i = 0; i < base->users.count; ++i) if (!reaches(t,base->users.items[i])) return 1;
    return 0;
}
static void nest_blocks(Select *s, Term *t) {
    if (!is_block_result(t) || t->arranged || t->relays || t->count > 3 || t->base != BASE_FLOAT || !s->p->cg->fragment) return;
    t->arranged = 1;
    unsigned k = 2;
    Term *inner = inner_of(t,2);
    if (!inner && t->leave) inner = inner_of(t,k = 1);
    if (!inner || (t->leave && inner_of(t,3-k)) || needs_ground(inner)) return; /* two inner ones are left as they are */
    inner->nest = t;
    if (inner->jump) nest_blocks(s,inner);
    const Term *bottom = inner, *of = NULL, *other = t->in[3-k].of;
    while (bottom->kind == TERM_GUARD && !bottom->jump) bottom = bottom->in[1].of;
    if (inner->jump) of = inner->web && !inner->web->over ? inner->web->term : NULL;
    else if (bottom->kind == TERM_COPY && is_plain(bottom->in,t->width) && bottom->in[0].of->width == t->width && is_left(s,inner,bottom->in[0].of) && !reads_changed(inner,bottom->in[0].of)) of = bottom->in[0].of;
    const Term *there = t->leave ? NULL : other->kind != TERM_COPY ? other : t->web && !t->web->over ? t->web->term : NULL; /* the variable or value that the outer statement changes */
    if (bottom->kind == TERM_GUARD ? bottom != inner : !(bottom->kind == TERM_COPY ? term_is_leaf(bottom->in[0].of) || bottom->in[0].of == there : term_is_pair(bottom) || bottom->kind == TERM_MAD)) return;
    if (of && (of->kind == TERM_INPUT || of->kind == TERM_QUERY)) {
        if (there && there != of && t->jump->when == WHEN_NOT_P0 && reaches(inner,there)) return;
        if (!t->leave && there != of) part_arms(s,t);
        give_web(t,leaf_web(s,(Term *)of));
    } else if (there && reads_changed(inner,there)) {
        part_arms(s,t);
        give_web(t,NULL);
    } else if (!there && !t->leave && other->kind == TERM_COPY) return;
    if (!inner->jump) settle_parts(inner);
    else inner->web = NULL;
    k = t->in[2].of->kind == TERM_COPY && t->in[2].of->in[0].of == inner ? 2 : 1;
    inner->target = t;
    inner->shift = 0;
    t->in[k] = plain_use(inner);
}
static int fill_texel(Select *s, Term *t, unsigned k, const Inner *inner, const Inner *others) {
    const Use *u = t->in+k, *first = t->in+(3-k);
    Term *texel = NULL, *x = NULL, *rest;
    unsigned own = 0, at = 4, width = 0, n = t->width;
    Use part;
    memset(&part,0,sizeof part);
    if (n != 4 || u->negative || u->absolute || !inner->count) return 0;
    if (u->of->kind == TERM_JOIN) {
        if (!in_order(u,n)) return 0;
        for (unsigned l = 0; l < n; ++l) {
            const Use *v = u->of->in+l;
            if (v->negative || v->absolute || v->of->base != BASE_FLOAT || v->lane[0] > LANE_W) return 0;
            if (v->of->kind == TERM_SAMPLE) {
                if ((texel && texel != v->of) || v->lane[0] != l || !is_inner(inner,v->of)) return 0;
                texel = v->of;
                own |= 1u<<l;
                continue;
            }
            if (!term_is_leaf(v->of) || v->of->kind == TERM_LITERAL || (x && x != v->of) || (width && at+width != l)) return 0;
            x = v->of;
            if (!width) at = l;
            part.lane[width++] = v->lane[0];
        }
        if (!texel || !x || (!(own & 1) && !is_uniform(x))) return 0;
        part.of = x;
        rest = copy_of(s,&part,width);
        rest->in[0].unified = 1;
    } else {
        if (u->of->kind != TERM_SAMPLE || u->of->base != BASE_FLOAT || !has_constant(u,n) || !is_inner(inner,u->of)) return 0;
        for (unsigned l = 0; l < n; ++l) if (u->lane[l] != l && u->lane[l] <= LANE_W) return 0;
        texel = u->of;
        at = 0;
        rest = copy_of(s,u,n);
    }
    if (!texel->part) return 0;
    Term *of = first->of, *base = NULL, *value = NEW(s->cg,Term);
    int single = is_variable_value(others,of) && of != x && !first->negative && !first->absolute && in_order(first,n) && is_changed(s,t,of,15,inner,u->of);
    if (!single && k != 1) return 0;
    *value = *texel;
    if (rest->in[0].of == texel) rest->in[0].of = value;
    leave_term(value,t,0);
    leave_term(rest,t,at);
    rest->falling = !at && width == 3 ? 2 : 1;
    if (single) {
        base = copy_of(s,first,n);
        base->in[0].unified = 1;
        base->target = t;
        base->split = 1;
        t->web = leaf_web(s,of);
    } else base = block_value(s,t,first,others,0,n);
    t->in[0] = plain_use(test_of(s,t->in[0].of,0));
    t->exit = jump_to(s,t,NULL,WHEN_ALWAYS);
    if (single) t->jump = jump_to(s,t,t->exit,k == 1 ? WHEN_NOT_P0 : WHEN_P0);
    else {
        t->other = jump_to(s,t,NULL,WHEN_ALWAYS);
        t->jump = jump_to(s,t,t->other,WHEN_P0);
        t->leave = jump_to(s,t,t->exit,WHEN_ALWAYS);
    }
    t->stored = t->split = 1;
    t->in[1] = plain_use(base);
    t->in[2] = plain_use(value);
    t->in[3] = plain_use(rest);
    t->count = 4;
    t->kind = TERM_GUARD;
    return 1;
}
/* A value of two or more operations is computed in a block behind the condition. */
/* The number of lanes from the first one on that a statement gives the same lane of a variable. */
static int spread_lanes(const Use *u, const Use *first, unsigned width, Use *op) {
    const Term *join = u->of;
    unsigned n = 0;
    if (join->kind != TERM_JOIN || width != 4 || join->width != 4 || !is_plain(u,4)) return 0;
    const Use *x = join->in;
    if (!term_is_leaf(x->of) || x->of == first->of || x->of->base != BASE_FLOAT || is_texel(x->of) || x->negative || x->absolute) return 0;
    while (n < 4 && join->in[n].of == x->of && join->in[n].lane[0] == x->lane[0] && !join->in[n].negative && !join->in[n].absolute) ++n;
    if (n < 2 || n == 4) return 0;
    for (unsigned l = n; l < 4; ++l) if (join->in[l].of != first->of || join->in[l].lane[0] != first->lane[l] || join->in[l].negative != first->negative || join->in[l].absolute != first->absolute) return 0;
    memset(op,0,sizeof *op);
    op->of = x->of;
    for (unsigned l = 0; l < n; ++l) op->lane[l] = x->lane[0];
    return (int)n;
}
static int fork_values(Select *s, Term *t) {
    const Term *mask = t->in[0].of;
    unsigned n = t->width, at = 0, width = 0;
    Inner yes, no;
    Use part;
    if (t->base != BASE_FLOAT || mask->base == BASE_HALF || s->cg->hints.unguarded || only_uniforms(t)) return 0;
    find_inner(s,t,t->in+1,&yes);
    find_inner(s,t,t->in+2,&no);
    add_slopes(s,&yes);
    add_slopes(s,&no);
    if (!t->both) width = changed_lanes(t->in+1,t->in+2,n,&part,&at);
    if (width && yes.cost && !is_texel(t->in[2].of)) --yes.cost; /* the other lanes are there */
    int texel = width && width < n && is_texel(t->in[2].of) && is_value(&part) && is_inner(&yes,part.of);
    int placed = width == 1 && n > 1 && is_texel(t->in[2].of) && is_moved_lane(&part); /* a lane that comes from another variable */
    int splat = !t->both && !width ? spread_lanes(t->in+1,t->in+2,n,&part) : 0; /* one value in the first lanes */
    if (splat) width = (unsigned)splat;
    if (yes.cost < 2 && no.cost < 2 && !texel && !placed && !splat) return 0;
    (void)bring_first(&no,t->in[2].of);
    int done = fill_texel(s,t,1,&yes,&no) || fill_texel(s,t,2,&no,&yes);
    if (splat && is_uniform(part.of)) { /* the third lane comes from the uniform, the first two from a pair of the secondary program */
        Term *y = copy_of(s,&part,2);
        Change pair = {plain_use(y),0,2};
        y->secondary = y->spread = 1;
        done = width == 2 ? leap(s,t,&pair.use,t->in+2,&yes,0,2,1,NULL) : leap(s,t,&part,t->in+2,&yes,2,1,1,&pair);
    }
    if (!done && no.cost < 2 && width) done = leap(s,t,&part,t->in+2,&yes,at,width,1,NULL);
    if (!done && no.cost < 2 && !width && !t->both) {
        Change change[2];
        if (find_changes(t->in+1,t->in+2,n,change) == 2) done = leap(s,t,&change[0].use,t->in+2,&yes,change[0].at,change[0].width,1,change+1);
    }
    if (no.cost < 2 && !done && t->in[1].of->kind != TERM_JOIN) { Use u = t->in[1]; done = leap(s,t,&u,t->in+2,&yes,0,n,1,NULL); }
    if (yes.cost < 2 && no.cost > 1 && !done && t->in[2].of->kind != TERM_JOIN) { Use u = t->in[2]; done = leap(s,t,&u,t->in+1,&no,0,n,0,NULL); }
    if (!done) { /* both values have a block */
        (void)bring_first(&yes,t->in[1].of);
        (void)bring_first(&no,t->in[2].of);
        Term *a = block_value(s,t,t->in+2,&no,0,n), *b = block_value(s,t,t->in+1,&yes,0,n);
        t->in[0] = plain_use(test_of(s,t->in[0].of,0));
        t->exit = jump_to(s,t,NULL,WHEN_ALWAYS);
        t->other = jump_to(s,t,NULL,WHEN_ALWAYS);
        t->jump = jump_to(s,t,t->other,WHEN_P0);
        t->leave = jump_to(s,t,t->exit,WHEN_ALWAYS);
        t->stored = t->split = 1;
        t->in[1] = plain_use(a);
        t->in[2] = plain_use(b);
        t->kind = TERM_GUARD;
        count_users(s);
        keep_registers(s,t);
    }
    add_relays(s,t);
    ++s->jumps;
    count_users(s);
    return 1;
}
/* Whether the variable x is loaded for the statement because the color behind it reads x as well. */
static int is_new_later(const Term *x, const Term *t, const Term *op, const Term *mask) {
    if (x->kind != TERM_INPUT || is_texel(x)) return 0;
    const Term *test = NULL;
    for (uint32_t i = 0; i < x->users.count; ++i) {
        const Term *y = x->users.items[i];
        if (y == t || y == op || (x->judged && !decides_with(mask,y))) continue;
        if (!decides_with(mask,y) || (test && y != test)) return 1; /* two comparisons read it */
        test = y;
    }
    return 0;
}
/* Whether the statements behind the selection t can change a value in the registers w as well, and the same for all of them. */
static int can_follow(const Select *s, const Term *t, const Web *w) {
    for (const Term *z = t; z->target && z->target->kind == TERM_GUARD && z->target->in[1].of == z; z = z->target) {
        if (z->target->web && z->target->web != w) return 0;
        for (unsigned k = 2; k < z->target->count; ++k) if (is_read_later(s,z->target,z->target->in[k].of,w)) return 0;
    }
    return 1;
}
static void follow(Term *t, Web *w) {
    for (Term *z = t; z->target && z->target->kind == TERM_GUARD && z->target->in[1].of == z; z = z->target) z->target->web = w;
}
/* Predicated statements in front of a block work in the registers that the block changes: those of a variable that nothing reads
 * any more, or new ones. */
static void settle_base(Select *s, Term *t) {
    if (!s->p->cg->fragment || !is_block_result(t) || t->leave || t->base != BASE_FLOAT || t->web) return;
    Term *copy = t->in[1].of, *y = copy->kind == TERM_COPY ? copy->in[0].of : NULL, *base;
    if (y && is_block_result(y) && !y->target && !y->half && y->width == t->width && is_plain(copy->in,t->width) && !copy->in[0].negative && !copy->in[0].absolute && !is_result(s,y)) { /* a block behind another one */
        for (uint32_t i = 0; i < y->users.count; ++i) if (y->users.items[i] != copy && y->users.items[i] != t->in[0].of) return;
        for (unsigned k = 2; y->web && k < t->count; ++k) if (is_read_later(s,t,t->in[k].of,y->web)) return;
        if (y->web && !can_follow(s,t,y->web)) return;
        for (uint32_t i = 0; i < copy->users.count; ++i) {
            Term *z = copy->users.items[i];
            for (unsigned k = 0; k < z->count; ++k) if (z != t && z->in[k].of == copy) { z->in[k].of = y; z->in[k].unified = 1; }
        }
        t->in[1] = plain_use(y);
        y->target = t;
        t->web = y->web;
        if (t->web) follow(t,t->web);
        count_users(s);
        return;
    }
    if (!y || y->kind != TERM_GUARD || y->jump || y->target || y->web || y->stored || y->half || y->width != t->width || !is_plain(copy->in,t->width) || copy->in[0].negative || copy->in[0].absolute || is_result(s,y)) return;
    for (uint32_t i = 0; i < y->users.count; ++i) if (y->users.items[i] != copy && y->users.items[i] != t->in[0].of) return;
    for (base = y; base->kind == TERM_GUARD; base = base->in[1].of) if (base->jump || base->web || base->stored || base->half || base->width != t->width || (base != y && base->users.count > 3)) return;
    const Term *of = base->kind == TERM_COPY ? base->in[0].of : NULL;
    int there = of && ((of->kind == TERM_INPUT && of->base == BASE_FLOAT) || is_float_texel(base->in) || (of->kind == TERM_SAMPLE && of->base == BASE_FLOAT)) && of->width >= t->width && is_plain(base->in,t->width) && !base->in[0].negative && !base->in[0].absolute;
    if (base->kind == TERM_JOIN || term_is_choice(base) || (of && !there && of->kind != TERM_UNIFORM && !term_is_leaf(of))) return;
    Web *w = there && of->kind != TERM_SAMPLE ? leaf_web(s,(Term *)of) : NULL;
    if (there && of->kind == TERM_SAMPLE) { /* nothing else reads the texel */
        for (uint32_t i = 0; i < of->users.count; ++i) if (!reaches(y,of->users.items[i])) return;
        w = leaf_web(s,(Term *)of);
    }
    for (Term *z = y; there && z->kind == TERM_GUARD; z = z->in[1].of) if (z->in[1].of == base) { /* the first operation may read the variable itself */
        Term *x = z->in[2].of;
        for (unsigned k = 0; k < x->count; ++k) if (x->in[k].of == of && x->width > 1 && in_order(x->in+k,x->width) && !x->in[k].negative && !x->in[k].absolute) x->in[k].of = base;
    }
    count_users(s);
    for (const Term *z = y; w && z->kind == TERM_GUARD; z = z->in[1].of) if (is_read_later(s,z,z->in[2].of,w)) w = NULL;
    for (unsigned k = 2; w && k < t->count; ++k) if (is_read_later(s,t,t->in[k].of,w)) w = NULL;
    if (w && !can_follow(s,t,w)) w = NULL;
    for (uint32_t i = 0; i < copy->users.count; ++i) { /* the block reads the value where it is */
        Term *z = copy->users.items[i];
        for (unsigned k = 0; k < z->count; ++k) if (z != t && z->in[k].of == copy) { z->in[k].of = y; z->in[k].unified = 1; }
    }
    t->in[1] = plain_use(y);
    y->target = t;
    t->web = w;
    if (w) follow(t,w);
    for (Term *z = y; z->kind == TERM_GUARD; z = z->in[1].of) {
        Term *x = z->in[2].of;
        z->web = w;
        z->stored = z->split = x->split = 1;
        for (unsigned k = 0; k < x->count; ++k) {
            if (term_is_leaf(x->in[k].of) || x->in[k].of == z->in[1].of) x->in[k].unified = 1;
            if (w && x->in[k].of == base) x->in[k].of = (Term *)of;
        }
        for (unsigned k = 0; w && k < 2; ++k) if (z->in[0].of->in[k].of == base) { z->in[0].of->in[k].of = (Term *)of; z->in[0].of->in[k].unified = 1; }
    }
    base->split = 1;
    if (of) base->in[0].unified = 1;
    if (!w) base->stored = 1;
    if (of && y->in[1].of == base && !reaches(t->in[0].of,y)) { /* the value that the statement changes is its first factor */
        Term *x = y->in[2].of;
        const Term *value = w ? of : base;
        if ((term_is_pair(x) || x->kind == TERM_MAD) && x->width > 1 && x->in[1].of == value && x->in[0].of != value && !x->in[0].negative && !x->in[1].negative && in_order(x->in,x->width)) {
            Use u = x->in[0];
            x->in[0] = x->in[1];
            x->in[1] = u;
        }
    }
    count_users(s);
}
/* Statements that change a variable one after the other work in its registers when that takes no more words than a copy in an
 * internal register: one word for the copy and one for each statement. */
/* Behind a selection an operation on some lanes of its value only changes these, in the registers of the value. */
static int leaves_lane(const Term *t, unsigned k, unsigned l) {
    uint32_t bits;
    if (!term_constant(t->in+!k,l,&bits) || t->in[!k].negative || t->in[!k].absolute || bits != (t->kind == TERM_ADD ? 0 : 0x3f800000u)) return 0;
    return t->kind != TERM_MAD || (term_constant(t->in+2,l,&bits) && !(bits<<1));
}
static void alter_lanes(Select *s, Term *t) {
    if (!s->p->cg->fragment || t->width != 4 || t->base != BASE_FLOAT || (t->kind != TERM_MUL && t->kind != TERM_ADD && t->kind != TERM_MAD) || t->target) return;
    for (unsigned k = 0; k < 2; ++k) {
        Term *of = t->in[k].of;
        unsigned low = 0, n = 0, kept = 0;
        if (!(term_is_choice(of) || of->kind == TERM_GUARD) || of->width != 4 || of->base != BASE_FLOAT || of->users.count != 1 || of->target || only_uniforms(of) || !is_plain(t->in+k,4) || is_result(s,of)) continue;
        while (low < 4 && leaves_lane(t,k,low)) ++low;
        while (low+n < 4 && !leaves_lane(t,k,low+n)) ++n;
        for (unsigned l = 0; l < 4; ++l) kept += leaves_lane(t,k,l);
        if (!n || n == 4 || kept+n != 4) continue;
        static const uint8_t lanes[4] = {0,1,2,3};
        Term *x = NEW(s->cg,Term), *always = NEW(s->cg,Term);
        *x = *t;
        memset(&x->users,0,sizeof x->users);
        for (unsigned i = 0; i < x->count; ++i) x->in[i] = term_pick(t->in+i,lanes+low,n);
        x->width = (uint8_t)n;
        x->live = (uint8_t)((1u<<n)-1);
        x->shift = (uint8_t)low;
        x->when = WHEN_ALWAYS;
        if (n > 1 && x->in[0].of == of && x->in[1].of != of && x->in[1].of->kind != TERM_LITERAL && !x->in[0].negative && !x->in[0].absolute) { Use u = x->in[0]; x->in[0] = x->in[1]; x->in[1] = u; }
        x->target = of->target = t;
        always->kind = TERM_LITERAL; /* there is no condition */
        always->base = BASE_FLOAT;
        always->width = always->live = always->issued = 1;
        t->kind = TERM_GUARD;
        t->count = 3;
        t->in[0] = plain_use(always);
        t->in[1] = plain_use(of);
        t->in[2] = plain_use(x);
        if (is_block_result(of)) {
            count_users(s);
            keep_registers(s,of);
        }
        return;
    }
}
/* A copy of lanes to their own places in a variable. */
static int is_lane_copy(const Term *x) {
    const Use *u = x->in;
    if (x->kind != TERM_COPY || u->of->kind == TERM_LITERAL || u->of->base != BASE_FLOAT || u->negative || u->absolute) return 0;
    if (x->width == 1) return x->shift && term_is_leaf(u->of);
    if (x->shift+x->width != 4) return 0;
    for (unsigned l = 0; l < x->width; ++l) if (u->lane[l] != x->shift+l) return 0;
    return 1;
}
static int is_whole_copy(const Term *x) { return x->kind == TERM_COPY && x->width == 4; }
static void settle_chain(Select *s, Term *t) {
    Term *base = t;
    unsigned words = 0, statements = 0;
    if (!s->p->cg->fragment || t->kind != TERM_GUARD || t->jump || t->base != BASE_FLOAT || t->target) return;
    for (uint32_t i = 0; i < t->users.count; ++i) if (t->users.items[i]->kind == TERM_GUARD) return;
    for (; base->kind == TERM_GUARD; base = base->in[1].of) {
        const Term *x = base->in[2].of, *y = base->in[1].of;
        if (base->jump || base->web || base->stored || base->half || base->width != t->width || (base != t && is_result(s,base))) return;
        if (!(term_is_pair(x) || (x->kind == TERM_MAD && x->in[2].of == y) || is_lane_copy(x))) return;
        words += x->kind == TERM_COPY ? ((x->shift+x->width-1u)>>1)-(x->shift>>1)+1u : x->width > 1 ? 2 : 1;
        ++statements;
    }
    const Term *of = base->in[0].of;
    if (statements < 2 || words > 1+statements || base->kind != TERM_COPY || of->kind != TERM_INPUT || of->base != BASE_FLOAT || of->width < t->width || !is_plain(base->in,t->width) || base->in[0].negative || base->in[0].absolute || base->stored) return;
    Web *w = leaf_web(s,(Term *)of);
    if (!is_whole_copy(t->in[2].of) && computes_with(t,t->in[2].of)) return;
    for (const Term *y = t; y->kind == TERM_GUARD; y = y->in[1].of) if (is_read_later(s,y,y->in[2].of,w)) return;
    base->in[0].unified = 1;
    base->split = 1;
    for (Term *y = t; y->kind == TERM_GUARD; y = y->in[1].of) {
        Term *x = y->in[2].of;
        y->web = w;
        y->stored = y->split = x->split = 1;
        for (unsigned k = 0; k < x->count; ++k) if (term_is_leaf(x->in[k].of) || x->in[k].of == y->in[1].of) x->in[k].unified = 1;
        for (unsigned k = 0; k < x->count; ++k) if (x->in[k].of == base) x->in[k].of = (Term *)of;
        for (unsigned k = 0; k < 2; ++k) if (y->in[0].of->in[k].of == base) { y->in[0].of->in[k].of = (Term *)of; y->in[0].of->in[k].unified = 1; }
    }
}
static int is_same_operand(const Use *a, const Use *b) {
    uint32_t x, y;
    if (term_constant(a,0,&x) && term_constant(b,0,&y)) return x == y;
    return a->of == b->of && a->lane[0] == b->lane[0];
}
static void collect_one(Select *s, Term *x, const Term *t);
static void collect_flags(Select *s, Term *x, const Term *t) { /* every one of them stands on its own */
    if (x->count == 3) collect_flags(s,x->in[2].of,t);
    collect_one(s,x,t);
}
static void collect_test(Select *s, Term *t) {
    if (t->kind != TERM_GUARD) return;
    Term *x = t->in[0].of;
    int chain = term_is_chain(x);
    if (x->flags) { collect_flags(s,x,t); return; }
    while (x->count == 3) x = x->in[2].of; /* only the first part stands on its own */
    x->starts = (uint8_t)chain;
    collect_one(s,x,t);
}
static void collect_one(Select *s, Term *x, const Term *t) {
    if (x->kind != TERM_TEST || x->relation != REL_GT || x->compared != TEST_COMPARE) return;
    for (unsigned k = 0; k < 2; ++k) if (!term_is_leaf(x->in[k].of) || x->in[k].negative || x->in[k].absolute || x->in[k].of->base != BASE_FLOAT) return;
    x->branches |= t->jump != NULL;
    for (uint32_t i = 0; i < s->tests.count; ++i) if (s->tests.items[i] == x) return;
    *PUSH(s->cg,s->tests) = x;
    for (uint32_t i = s->tests.count-1; i > 0 && s->tests.items[i-1]->place > x->place; --i) { s->tests.items[i] = s->tests.items[i-1]; s->tests.items[i-1] = x; }
}
/* An operand keeps the place that it had in the last test before: a > b is also -b+a > 0. */
static void turn_tests(Select *s) {
    if (!s->p->cg->fragment) return;
    walk(s,collect_test);
    for (uint32_t i = 1; i < s->tests.count; ++i) {
        Term *x = s->tests.items[i];
        int turn = 0, found = 0;
        if (is_odd(s,x->in) || is_texel(x->in[0].of) || x->starts) continue;
        for (uint32_t k = i; k-- > 0 && !found;) {
            const Term *y = s->tests.items[k];
            if (y->branches) break; /* only in the same block */
            for (unsigned a = 0; a < 2; ++a) for (unsigned b = 0; b < 2; ++b) if (is_same_operand(x->in+a,y->in+b)) {
                found = 1;
                turn |= a != b;
                if (a == b) turn |= 2;
            }
        }
        if (turn != 1) continue;
        Use u = x->in[0];
        x->in[0] = x->in[1];
        x->in[1] = u;
        x->in[0].negative = 1;
        x->compared = TEST_ADD;
    }
}
/* A row of a uniform whose last lane is the alpha of a color that is computed from its other lanes is loaded once and changed there. */
static void note_whole_row(Select *s, Term *t) {
    (void)s;
    if (t->kind != TERM_JOIN || t->width != 4 || t->base != BASE_FLOAT || t->target || t->web) return;
    const Use *w = t->in+3;
    Term *x = t->in[0].of;
    if (w->of->base != BASE_FLOAT || w->of->width != 4 || w->lane[0] != LANE_W || w->negative || w->absolute) return;
    for (unsigned l = 0; l < 3; ++l) if (t->in[l].of != x || t->in[l].lane[0] != l || t->in[l].negative || t->in[l].absolute) return;
    if (adds_halves(x) && x->in[2].of == w->of && is_plain(x->in+2,3) && !x->in[2].negative && !x->in[2].absolute && !is_texel(w->of)) { /* so is a color to which a product of halves is added */
        t->inside = 1;
        t->loads = 3;
        return;
    }
    if (w->of->kind != TERM_UNIFORM) return;
    if (x->kind != TERM_MAD || x->width != 3) return;
    for (unsigned k = 0; k < 3; ++k) if (x->in[k].of == w->of && x->in[(k+1)%3].of != w->of && x->in[(k+2)%3].of != w->of && is_plain(x->in+k,3) && (k == 2 || !x->in[k].negative) && !x->in[k].absolute) {
        t->inside = 1;
        t->loads = (uint8_t)(k+1);
        return;
    }
}
static void note_attribute(Select *s, Term *t) {
    unsigned first = 0, lanes = t->kind == TERM_JOIN ? kept_lanes(t) : 0;
    (void)s;
    if (t->kind != TERM_JOIN || t->width < 3 || t->base != BASE_FLOAT || t->target || t->web || t->rooted || !lanes) return;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        for (unsigned l = 0; l < y->width && (y->kind == TERM_ONE || (y->kind == TERM_COPY && !is_vector_read(t))); ++l) if (y->in[0].of == t && (y->in[0].lane[l] > LANE_W || lanes>>y->in[0].lane[l] & 1)) return; /* an output takes it from the attribute */
    }
    const Term *x = changed_part(t,&first), *of = NULL;
    if (!x || (x->kind != TERM_MAD && x->kind != TERM_ADD && x->kind != TERM_MUL) || x->users.count != 1 || x->base != BASE_FLOAT || x->secondary || x->rooted || x->width != t->width-lane_total(lanes)) return;
    for (unsigned l = 0; l < t->width; ++l) {
        const Use *u = t->in+l;
        if (u->negative || u->absolute) return;
        if (!(lanes>>l & 1)) { if (u->of != x || u->lane[0] != l-first) return; continue; }
        if (u->of->kind != TERM_INPUT || u->lane[0] != l || (of && u->of != of)) return;
        of = u->of;
    }
    for (unsigned k = 0; k < x->count; ++k) if (x->in[k].of == of) {
        if (x->in[k].absolute || (x->kind == TERM_MUL && x->in[k].negative)) return;
        for (unsigned l = 0; l < x->width; ++l) if (x->in[k].lane[l] >= t->width || (x->width > 1 && x->in[k].lane[l] != first+l)) return;
        t->inside = t->loads = 1;
    }
}
/* Two uniform lanes that an output reads beside each other are put together in the secondary program. */
static int is_single_uniform(const Use *u) { return u->of->kind == TERM_UNIFORM && u->of->base == BASE_FLOAT && u->lane[0] <= LANE_W && !u->negative && !u->absolute; }
static void pair_uniforms(Select *s, Term *t) {
    if (t->kind != TERM_JOIN || t->base != BASE_FLOAT || t->width < 3 || t->target || t->web || t->rooted || t->secondary || !t->users.count) return;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if ((!term_is_pair(y) && y->kind != TERM_MAD) || !y->rooted || y->width != t->width || y->first & 1) return;
        for (unsigned k = 0; k < y->count; ++k) if (y->in[k].of == t && (!is_plain(y->in+k,y->width) || y->in[k].negative || y->in[k].absolute)) return;
    }
    for (unsigned l = 0; l+1 < t->width; l += 2) {
        Use *a = t->in+l, *b = a+1;
        if (!is_single_uniform(a) || !is_single_uniform(b) || (a->of == b->of && !(a->lane[0] & 1) && b->lane[0] == a->lane[0]+1)) continue;
        Term *pair = NEW(s->cg,Term);
        pair->kind = TERM_JOIN;
        pair->base = BASE_FLOAT;
        pair->width = pair->count = 2;
        pair->live = 3;
        pair->secondary = 1;
        pair->weighs = !t->shares_last;
        pair->place = t->users.items[0]->place;
        pair->in[0] = *a;
        pair->in[1] = *b;
        for (unsigned k = 0; k < 2; ++k) { a[k] = (Use){0}; a[k].of = pair; a[k].lane[0] = (uint8_t)k; }
    }
}
/* What a part of the program computes for a coordinate, unless the part around it has done so before. */
static Term *parted(Select *s, Term *t, unsigned arm) {
    const Graph *g = s->p->graph;
    if (term_is_leaf(t) || t->kind == TERM_SAMPLE || t->kind == TERM_GUARD || term_is_choice(t) || t->place >= g->nodes.count || cg_surrounds(g,g->nodes.items[t->place].arm,arm)) return t;
    for (uint32_t i = 0; i < s->twins.count; ++i) if (s->twins.items[i].of == t && s->twins.items[i].arm == arm) return s->twins.items[i].twin;
    Term *x = NEW(s->cg,Term);
    *x = *t;
    x->users.items = NULL;
    x->users.count = 0;
    *PUSH(s->cg,s->twins) = (Twin){t,x,arm};
    for (unsigned k = 0; k < x->count; ++k) x->in[k].of = parted(s,x->in[k].of,arm);
    return x;
}
static void part_coordinate(Select *s, Term *t) {
    if (t->kind != TERM_SAMPLE || (t->steep && is_hoisted(t->in[0].of))) return;
    unsigned arm = s->p->graph->nodes.items[t->place].arm;
    for (unsigned k = 0; k < t->count; ++k) t->in[k].of = parted(s,t->in[k].of,arm);
}
/* A vertex program does an operation over an attribute that nothing else reads in the registers of the attribute. */
static int guard_attribute(Select *s, Term *t) {
    Term *mask = t->in[0].of;
    int compares = term_is_mask(mask); /* else the value itself is compared with zero */
    if (s->p->cg->fragment || t->base != BASE_FLOAT || t->width < 2) return 0;
    if (compares ? term_is_chain(mask) || (mask->base != BASE_FLOAT && !is_switch(mask)) : !is_even(t->in,t->width) || !term_is_leaf(mask) || mask->base != BASE_FLOAT || t->in[0].negative || t->in[0].absolute) return 0;
    for (unsigned k = 1; k < 3; ++k) {
        const Use *op = t->in+k, *first = t->in+3-k;
        const Term *of = first->of;
        if (of->kind != TERM_INPUT || of->base != BASE_FLOAT || first->lane[0] != LANE_X || !is_plain(first,t->width) || !term_is_pair(op->of) || op->of->width != t->width || !is_plain(op,t->width) || op->negative || op->absolute || only_uniforms(op->of)) continue;
        int leaves = replaces(s,t,op,mask,first,t->width);
        for (unsigned i = 0; i < 2; ++i) leaves = leaves && term_is_leaf(op->of->in[i].of) && op->of->in[i].of->kind != TERM_LITERAL && in_order(op->of->in+i,t->width) && !op->of->in[i].negative && !op->of->in[i].absolute;
        if (!leaves) continue;
        Term *x = NEW(s->cg,Term), *base = copy_of(s,first,t->width);
        *x = *op->of;
        x->users.items = NULL;
        x->users.count = 0;
        x->when = k == 1 || !compares ? WHEN_P0 : WHEN_NOT_P0;
        x->in[0].unified = x->in[1].unified = 1;
        if (is_uniform(x->in[0].of) && !is_uniform(x->in[1].of)) { /* the attribute is the first operand */
            Use u = x->in[0];
            x->in[0] = x->in[1];
            x->in[1] = u;
        }
        base->in[0].unified = 1;
        base->target = x->target = t;
        if (compares) t->in[0] = plain_use(test_of(s,mask,0));
        else {
            static const uint8_t relations[2][4] = {{REL_EQ,REL_NE,REL_LT,REL_LE},{REL_NE,REL_EQ,REL_GE,REL_GT}};
            Ref zero = term_literal(s->p,BASE_FLOAT,0);
            Term *test = NEW(s->cg,Term);
            test->kind = TERM_TEST;
            test->base = BASE_BOOL;
            test->width = test->live = 1;
            test->count = 2;
            test->guards = 1;
            test->place = t->place;
            test->relation = relations[k == 2][t->kind-TERM_IF_EQ];
            test->in[0] = t->in[0];
            test->in[1] = term_use(s->p,&zero,1);
            t->in[0] = plain_use(test);
            ++s->blocks;
        }
        t->in[1] = plain_use(base);
        t->in[2] = plain_use(x);
        t->stored = t->split = x->split = base->split = 1;
        t->kind = TERM_GUARD;
        return 1;
    }
    return 0;
}
/* The SDK computes a value of several operations behind a branch, which vertex programs do not have here. */
static void check_arms(Select *s, const Term *t) {
    if (s->p->cg->fragment || !term_is_choice(t) || only_uniforms(t)) return;
    for (unsigned k = 1; k < 3; ++k) {
        Inner x;
        find_inner(s,t,t->in+k,&x);
        if (x.cost > 1) cg_fail(s->cg,NULL,"branches are not supported");
    }
}
static void guard(Select *s, Term *t) {
    if (term_is_choice(t) && t->base == BASE_HALF && t->width > 1) restore_condition(t);
    check_arms(s,t);
    if (term_is_choice(t) && guard_attribute(s,t)) return;
    if (!term_is_choice(t)) return;
    if (!term_is_mask(t->in[0].of)) {
        if (!s->cg->hints.unguarded) (void)swap_lanes(s,t);
        return;
    }
    if (t->base == BASE_HALF && s->p->cg->fragment && fork_halves(s,t)) return;
    if (t->base == BASE_HALF && guard_half(s,t)) return;
    Term *mask = t->in[0].of;
    int chain = term_is_chain(mask) || (mask->base != BASE_FLOAT && mask->base != BASE_HALF);
    if (s->p->cg->fragment && fork_values(s,t)) return;
    const Use *yes = t->in+1, *no = t->in+2, *op = no, *first = yes;
    unsigned n = t->width, at = 0, width = n;
    Use part;
    int zero = is_zero(mask->in+1), good = s->p->cg->fragment && !s->cg->hints.unguarded && t->base == BASE_FLOAT && (chain || mask->base == BASE_FLOAT) && (chain || !only_uniforms(t));
    int positive = 0;
    int computed[2] = {!term_is_leaf(yes->of) && yes->of->place >= t->body && !is_earlier(t,yes->of), !term_is_leaf(no->of) && no->of->place >= t->body && !is_earlier(t,no->of)}, statement = t->body && computed[0] != computed[1] && (!t->both || first->of->place < t->body);
    if (t->body && t->base == BASE_HALF) good = statement = 0;
    int lane = t->body && !t->both && t->base != BASE_HALF ? changed_lanes(yes,no,n,&part,&at) : 0; /* the statement changes a part */
    if (lane && ((at && lane > 1) || !(chain || is_moved_lane(&part)))) at = (unsigned)(lane = 0);
    int swapped = (!lane || !at) && !s->cg->hints.unguarded && swap_lanes(s,t);
    if (swapped && !chain) return; /* a mask selects */
    if (swapped) at = (unsigned)(lane = 0);
    else if (!lane && t->body && !t->both && t->base == BASE_FLOAT) lane = moved_lanes(yes,no,n,&part,&at,t->carries);
    if (lane) {
        op = &part;
        first = no;
        width = (unsigned)lane;
        positive = statement = 1;
    } else if (swapped) statement = 1;
    else if (t->body && t->base == BASE_HALF) ;
    else if (chain) {
        int there = (no->of->kind == TERM_INPUT || no->of->kind == TERM_UNIFORM) && !no->negative && !no->absolute;
        for (unsigned l = 0; l < n; ++l) there = there && no->lane[l] == l;
        if ((t->body && !t->both && (is_value(yes) || yes->of->kind == TERM_LITERAL || yes->of->kind == TERM_ONE || yes->of == no->of || adds_constants(yes,no))) || (there && yes->of->kind != TERM_INPUT && yes->of->kind != TERM_UNIFORM)) { op = yes; first = no; positive = 1; }
    } else if (t->body && !t->both) {
        if (computed[0]) { op = yes; first = no; positive = 1; }
        width = changed_lanes(op,first,n,&part,&at);
        if (at && width > 1) width = 0;
        if (width) op = &part;
        else at = 0;
        if (!width) width = n;
        if (statement && !is_value(op) && op->of->kind == TERM_JOIN) cg_fail(s->cg,NULL,"branches are not supported");
        good = good && statement && is_value(op);
        if (statement && is_value(op) && (!good || !is_guardable(op,width,first->of,t->body) || (width < n && is_texel(first->of)))) cg_fail(s->cg,NULL,"branches are not supported");
    } else if (!is_value(no)) {
        int there = (no->of->kind == TERM_INPUT || no->of->kind == TERM_UNIFORM) && !no->negative && !no->absolute;
        for (unsigned l = 0; l < n; ++l) there = there && no->lane[l] == l;
        op = yes;
        first = no;
        positive = 1;
        good = good && there && is_value(yes);
    }
    if (t->body && t->both && t->base != BASE_HALF && ((is_value(yes) && !is_guardable(yes,n,NULL,0)) || (is_value(no) && !is_guardable(no,n,NULL,0)))) cg_fail(s->cg,NULL,"branches are not supported");
    int constant = chain && t->body && !t->both && op == yes && adds_constants(yes,no);
    int moved = swapped || t->carries || constant || ((chain || lane) && !is_value(op) && op->of->kind != TERM_JOIN); /* it only moves the other value */
    if (good && (moved || is_guardable(op,width,statement ? first->of : NULL,t->body)) && (statement || !has_guard(first->of)) && (first->of->kind != TERM_JOIN || (statement && n == 4 && first->of->width == 4 && in_order(first,4) && !first->negative && !first->absolute && !moved && width == n))) {
        Term *test = test_of(s,mask,0), *base, *x = NEW(s->cg,Term), *leaf = first->of;
        *x = moved ? *moved_value(s,op,width) : *op->of;
        if (constant) { /* the row with the constants is computed in any case */
            Use row = plain_use(copy_of(s,yes,4));
            *x = *copy_of(s,&row,4);
            x->moves = 1;
        }
        const Term *product = !moved && product_at(x) >= 0 ? x->in[product_at(x)].of : NULL;
        if (!moved) join_product(x);
        Use lanes = plain_use(x);
        if (moved) op = &lanes;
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
        if (x->kind == TERM_DOT && x->again) { /* it writes all lanes */
            x->live = (uint8_t)((1u<<width)-1);
            x->again = 0;
        }
        x->placed = x->width == 1 && term_is_pair(x) && !x->alike && !x->narrow;
        for (unsigned k = 0; k < x->count && x->kind != TERM_DOT; ++k) x->in[k] = term_pick(x->in+k,op->lane,width);
        int row = joins_uniforms(leaf); /* of the secondary program, which is copied like a uniform */
        if (row) leaf->secondary = 1;
        if (leaf->kind == TERM_JOIN && !row) { /* it is put together first, in the registers of a variable when it only replaces a lane there */
            base = leaf;
            fill_variable(s,leaf,0);
            if (leaf->web) {
                leaf->stored = t->stored = t->split = x->split = 1;
                t->web = leaf->web;
            }
        } else if (is_value(first) && !row && leaf->kind != TERM_SAMPLE && !only_uniforms(leaf) && is_replaced(leaf,t,op->of,yes == first ? no->of : yes->of,mask) && !first->negative && !first->absolute && in_order(first,n) && leaf->width == n) {
            base = leaf;
        }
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
                y->spread = n > 1 && leaf->kind == TERM_LITERAL && is_equal_literal(&u,n);
                if (leaf->kind == TERM_LITERAL && !y->spread && n == 4) {
                    y = moved_value(s,&u,n);
                    y->secondary = y->slot != 0;
                    if (!y->secondary) y = y->in[0].of;
                }
                if (n == 1 && leaf->kind == TERM_LITERAL && is_hardware_constant(leaf->bits[u.lane[0]])) y->constant = CONSTANT_BANK;
                u = plain_use(y);
            }
            base = copy_of(s,&u,n);
            base->in[0].unified = (uint8_t)!is_leaf(s,u.of);
        }
        int own = (leaf->kind == TERM_INPUT || leaf->kind == TERM_UNIFORM || row) && base->kind == TERM_COPY && base->in[0].of == leaf; /* the copy takes the place of the variable */
        for (unsigned l = 1; l < n; ++l) own = own && first->lane[l] == first->lane[0]+l;
        for (uint32_t i = 0; i < leaf->users.count && own; ++i) own = leaf->users.items[i] == t || leaf->users.items[i] == op->of || decides_with(mask,leaf->users.items[i]) || (product && leaf->users.items[i] == product) || (op == &part && leaf->users.items[i] == (yes == first ? no : yes)->of);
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
            if (k < 2 && x->kind == TERM_MAD && width == 4 && !is_even(x->in+2,width)) t->inside = 1; /* the addend is loaded, and so is the variable */
        }
        if (n > 1 && (x->kind == TERM_MAD || term_is_pair(x)) && x->in[0].of == base && x->in[1].of != base && !is_new_later(x->in[1].of,t,op->of,mask) && x->in[1].of->kind != TERM_LITERAL && !x->in[0].negative && (!is_uniform(x->in[1].of) || in_order(x->in+1,width))) {
            Use u = x->in[0];
            x->in[0] = x->in[1];
            x->in[1] = u;
        }
        x->target = t;
        if (leaf->kind != TERM_JOIN || row) base->target = t;
        else if (leaf->web) for (unsigned k = 0; k < x->count; ++k) if (term_is_leaf(x->in[k].of) || x->in[k].of == base) x->in[k].unified = 1;
        x->shift = (uint8_t)at;
        t->kind = TERM_GUARD;
        t->in[0] = plain_use(test);
        t->in[1] = plain_use(base);
        t->in[2] = plain_use(x);
        if (s->p->graph->arms.count > 1) count_users(s); /* a block has to know the test */
        if (is_block_result(base)) keep_registers(s,base);
        return;
    }
    if (chain) cg_fail(s->cg,NULL,"this condition is not supported");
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
    Use u = {x,{LANE_Y},0,0,0,0,0,0,NULL,0,0};
    y = copy_of(s,&u,1);
    y->moves = 1;
    y->secondary = t->secondary;
    b->in[0] = plain_use(y);
}
/* Whether an operation around x reads a texel, which must still be there then. */
static int finds_reader(const Select *s, const Term *t, const Term *x, const Term *texel, Search q) {
    if (t == x || is_register(s,t) || !reaches(t,x)) return 0;
    if (!enters(plain_of(t),q,0)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (t->in[k].of == texel || finds_reader(s,t->in[k].of,x,texel,q)) return 1;
    return 0;
}
static int is_read_above(const Select *s, const Term *t, const Term *x, const Term *texel) { return finds_reader(s,t,x,texel,new_search(t)); }
/* Lanes of two texels for an operation on two lanes. The first one goes to its half of the lower word of a register if it is an even one,
 * the other one to the upper word. The register is that of a texel with a lane that is there already. */
/* The same for two lanes of one texel, whose words change places when that is necessary. */
static void swap_words(Select *s, Term *t, Use *u) {
    unsigned low = u->lane[0] & 1; /* the operand for the lower word */
    Use of = {0};
    if (u->lane[low]>>1 == 0) return;
    for (unsigned i = 0; i < s->tops.count; ++i) if (is_read_above(s,s->tops.items[i],t,u->of)) return;
    of.of = u->of;
    for (unsigned l = 0; l < 4; ++l) of.lane[l] = (uint8_t)(l ^ 2);
    t->origin = (uint8_t)(u->lane[0]+1);
    t->after = gather_part(s,u->of,&of,12u|1u<<(u->lane[low] & 1),0,NULL);
    t->after->gathered = GATHER_TEXELS;
    for (unsigned l = 0; l < 2; ++l) u->lane[l] ^= 2;
}
/* Whether an operation around x reads a lane of a texel. */
static int finds_lane_reader(const Select *s, const Term *t, const Term *x, const Term *texel, unsigned lane, Search q) {
    if (t == x || is_register(s,t) || !reaches(t,x)) return 0;
    if (!enters(plain_of(t),q,0)) return 0;
    for (unsigned k = 0; k < t->count; ++k) {
        for (unsigned l = 0; l < term_reads(t); ++l) if (t->in[k].of == texel && t->in[k].lane[l] == lane) return 1;
        if (finds_lane_reader(s,t->in[k].of,x,texel,lane,q)) return 1;
    }
    return 0;
}
static int is_lane_read_above(const Select *s, const Term *t, const Term *x, const Term *texel, unsigned lane) { return finds_lane_reader(s,t,x,texel,lane,new_search(t)); }
/* Counts the pairs of lanes that are copied. An attempt before this one may have found that the lanes in the way are still read. */
static int stands_apart(Select *s) {
    ++s->gathers;
    return s->gathers <= 32 && s->cg->hints.apart>>(s->gathers-1) & 1;
}
/* Float lanes for an operation on two lanes: the first one stays in an even register and the other one is copied behind it, or
 * the other one stays in an odd register and the first one is copied before it. Otherwise both are moved to another pair. */
static void gather_floats(Select *s, Term *t, Use *u) {
    Term *x = u->of;
    int two = x->kind == TERM_JOIN;
    if (two ? x->gathered != GATHER_TEXELS : x->kind != TERM_QUERY) return;
    Use lane[2];
    for (unsigned l = 0; l < 2; ++l) {
        lane[l] = two ? x->in[u->lane[l]] : *u;
        if (!two) lane[l].lane[0] = u->lane[l];
        lane[l].negative = lane[l].absolute = 0;
        if (lane[l].lane[0] > LANE_W) return;
    }
    unsigned a = lane[0].lane[0], b = lane[1].lane[0];
    if (!two && (a == b || (b == a+1 && !(a & 1)) || (b > a && t->kind != TERM_MAD && t->in[0].of->kind != TERM_LITERAL))) return;
    unsigned base = a & 1, at = base ? b-1 : a+1;
    int there = (!base || b & 1) && !stands_apart(s);
    for (unsigned i = 0; i < s->tops.count && there; ++i) there = !is_lane_read_above(s,s->tops.items[i],t,lane[base].of,at);
    if (there) {
        Term *copy = copy_of(s,lane+1-base,4);
        copy->live = (uint8_t)(1u<<at);
        copy->sparse = 2;
        copy->moves = 2;
        copy->in[0].unified = 1;
        copy->in[0].lane[at] = lane[1-base].lane[0];
        copy->formed = copy->direct = copy->whole = 1;
        copy->gathered = GATHER_TEXELS;
        copy->number = s->gathers;
        copy->web = leaf_web(s,lane[base].of);
        add_root(s,copy,0,0);
        t->after = copy;
        u->unified = 1;
        u->of = lane[base].of;
        u->lane[0] = (uint8_t)(base ? at : a);
        u->lane[1] = (uint8_t)(u->lane[0]+1);
        return;
    }
    if (two) return;
    Term *join = copy_of(s,u,2);
    join->in[0].negative = join->in[0].absolute = 0;
    join->kind = TERM_JOIN;
    join->count = 2;
    for (unsigned l = 0; l < 2; ++l) join->in[l] = lane[l];
    join->gathered = GATHER_TEXELS;
    u->of = join;
    u->lane[0] = LANE_X;
    u->lane[1] = LANE_Y;
}
static void gather_pair(Select *s, Term *t) {
    for (unsigned k = 0; k < t->count && !is_register(s,t); ++k) {
        Use *u = t->in+k;
        Term *x = u->of;
        if (t->paired && t->width == 2 && !t->after && x->kind == TERM_QUERY && x->base == BASE_HALF && (u->lane[0] ^ u->lane[1]) & 2) swap_words(s,t,u);
        if (t->paired && t->width == 2 && !t->after && x->base == BASE_FLOAT) gather_floats(s,t,u);
        if (x->base == BASE_FLOAT || x->kind != TERM_JOIN || x->gathered < GATHER_TEXELS) continue;
        if (!x->pack) x->origin = (uint8_t)(x->in[0].lane[0]+1);
        t->origin = x->origin;
        if (!x->pack) {
            unsigned low = x->in[0].lane[0] & 1, there[2];
            Term *last = NULL;
            for (unsigned i = 0; i < 2; ++i) there[i] = x->in[i].lane[0]>>1 == (i ^ low);
            unsigned base = there[low] || !there[1-low] ? low : 1-low;
            int apart = stands_apart(s);
            x->pack = x->in[base].of;
            for (unsigned word = 0; word < 2; ++word) {
                unsigned i = word ^ low;
                Use of = x->in[i];
                unsigned from = of.lane[0] & 2;
                x->in[i].lane[0] = (uint8_t)(2*word+(of.lane[0] & 1));
                if (i == base && there[i] && !apart) continue;
                for (unsigned l = 0; l < 4; ++l) of.lane[l] = (uint8_t)(from+(l & 1));
                last = gather_part(s,x->pack,&of,word ? 12 : 3,1,last);
                last->gathered = GATHER_TEXELS;
                last->number = s->gathers;
                if (apart) {
                    if (!word) {
                        last->web = new_web(s,BANK_NONE,2,last);
                        last->web->half = 1;
                    } else last->web = last->after->web;
                    last->color = 0;
                }
            }
            if (apart) x->pack = last;
            x->after = last;
        }
        u->of = x->pack;
        for (unsigned l = 0; l < t->width; ++l) u->lane[l] = x->in[u->lane[l]].lane[0];
        t->after = x->after;
    }
    /* The sum of a product of halves has no swizzles, so the lanes stay where they are. */
    if (is_register(s,t) || !t->paired || t->width != 2 || t->kind != TERM_MAD) return;
    Use *from = t->in;
    if (from->of->base != BASE_HALF || (from->of->kind != TERM_QUERY && !from->of->gathered)) return;
    if (takes_halves(t) && (!same_lanes(t->in+1,2) || !same_lanes(t->in+2,2))) return;
    unsigned a = from->lane[0], b = from->lane[1];
    if (a == b+1u && a & 1) {
        for (unsigned k = 0; k < 3; ++k) {
            Use *u = t->in+k;
            uint8_t x = u->lane[0];
            u->lane[0] = u->lane[1];
            u->lane[1] = x;
        }
        t->spot[0] = 1;
    } else if (a>>1 != b>>1) {
        t->spot[0] = (uint8_t)a;
        t->spot[1] = (uint8_t)b;
        t->width = 4;
        t->live = (uint8_t)(1u<<a|1u<<b);
        for (unsigned k = 1; k < 3; ++k) {
            t->in[k].unified = 1;
            uint8_t lane[2] = {t->in[k].lane[0],t->in[k].lane[1]};
            for (unsigned l = 0; l < 4; ++l) t->in[k].lane[l] = lane[l == b];
        }
        for (unsigned l = 0; l < 4; ++l) from->lane[l] = (uint8_t)l;
    }
}
/* The readers of lanes that stay in their place. */
static void read_spots(Select *s, Term *t) {
    for (unsigned k = 0; k < t->count && !is_register(s,t); ++k) {
        Use *u = t->in+k;
        if (u->of->live == 0 || u->of->spot[0] == u->of->spot[1]) continue;
        for (unsigned l = 0; l < 4; ++l) if (u->lane[l] <= LANE_W) u->lane[l] = u->of->spot[u->lane[l]];
    }
}
/* A lane that a color repeats two or three times and that adds a product of uniforms to another product is computed in all
 * of these lanes. */
static void widen_difference(Program *p, Result *r) {
    Term *t = r->lane[0].of, *m;
    unsigned n = 1, texels = 0;
    while (n < r->width && r->lane[n].of == t && r->lane[n].lane == r->lane[0].lane && !r->lane[n].negative && !r->lane[n].absolute) ++n;
    for (unsigned l = n; l < r->width; ++l) texels |= is_texel(r->lane[l].of);
    if (r->width != 4 || n < 2 || n > 3 || texels || r->lane[0].negative || r->lane[0].absolute || t->kind != TERM_MAD || t->width != 1 || t->base != BASE_FLOAT || t->users.count) return;
    m = t->in[2].of;
    if (m->kind != TERM_MUL || m->width != 1 || !only_uniforms(m) || t->in[0].negative || t->in[1].negative) return;
    for (uint32_t i = 0; i < p->terms.count; ++i) for (unsigned k = 0; k < p->terms.items[i]->count; ++k) if (p->terms.items[i]->in[k].of == t) return;
    Term *wide[2] = {NEW(p->cg,Term),NEW(p->cg,Term)};
    *wide[0] = *t;
    *wide[1] = *m;
    for (unsigned i = 0; i < 2; ++i) {
        wide[i]->width = (uint8_t)n;
        wide[i]->live = (uint8_t)((1u<<n)-1);
        for (unsigned k = 0; k < wide[i]->count; ++k) memset(wide[i]->in[k].lane,wide[i]->in[k].lane[0],n);
        *PUSH(p->cg,p->terms) = wide[i];
    }
    wide[1]->widened = (uint8_t)n;
    wide[0]->in[2] = plain_use(wide[1]);
    wide[0]->in[2].negative = t->in[2].negative;
    for (unsigned l = 0; l < n; ++l) { r->lane[l].of = wide[0]; r->lane[l].lane = (uint8_t)l; }
}
/* How many operands and outputs read x with the given sign. */
static unsigned count_signs(const Program *p, const Term *x, int negative) {
    unsigned n = 0;
    for (uint32_t i = 0; i < p->terms.count; ++i) {
        const Term *t = p->terms.items[i];
        for (unsigned k = 0; k < t->count && !term_is_leaf(t); ++k) n += t->in[k].of == x && (t->in[k].absolute || t->in[k].negative == negative);
    }
    for (uint32_t i = 0; i < p->results.count; ++i) for (unsigned l = 0; l < p->results.items[i].width; ++l) n += p->results.items[i].lane[l].of == x && (p->results.items[i].lane[l].absolute || p->results.items[i].lane[l].negative == negative);
    return n;
}
/* A vector of computed numbers that all have a sign gives it to those that read the vector. */
static void lift_signs(Program *p) {
    for (uint32_t i = 0; i < p->terms.count && !p->cg->hints.single; ++i) { /* a normalized vector that is only read with a sign is multiplied with it */
        Term *x = p->terms.items[i];
        if (x->kind != TERM_MUL || x->width != 3 || x->base != BASE_FLOAT || (x->in[0].of->kind != TERM_RSQ && x->in[1].of->kind != TERM_RSQ) || x->in[0].negative || x->in[1].negative || count_signs(p,x,0) || !count_signs(p,x,1)) continue;
        x->in[x->in[0].of->kind == TERM_RSQ].negative = 1;
        for (uint32_t k = 0; k < p->terms.count; ++k) for (unsigned j = 0; j < p->terms.items[k]->count && !term_is_leaf(p->terms.items[k]); ++j) if (p->terms.items[k]->in[j].of == x) p->terms.items[k]->in[j].negative = 0;
        for (uint32_t k = 0; k < p->results.count; ++k) for (unsigned l = 0; l < p->results.items[k].width; ++l) if (p->results.items[k].lane[l].of == x) p->results.items[k].lane[l].negative = 0;
    }
    for (uint32_t i = 0; i < p->terms.count; ++i) {
        Term *join = p->terms.items[i];
        int all = join->kind == TERM_JOIN && join->base == BASE_FLOAT && join->width > 1;
        for (unsigned l = 0; l < join->width && all; ++l) all = join->in[l].of->kind == TERM_DOT && join->in[l].negative && !join->in[l].absolute;
        if (!all) continue;
        for (unsigned l = 0; l < join->width; ++l) join->in[l].negative = 0;
        for (uint32_t k = 0; k < p->terms.count; ++k) {
            Term *t = p->terms.items[k];
            for (unsigned j = 0; j < t->count && !term_is_leaf(t); ++j) if (t->in[j].of == join && !t->in[j].absolute) t->in[j].negative ^= 1;
        }
        for (uint32_t k = 0; k < p->results.count; ++k) for (unsigned l = 0; l < p->results.items[k].width; ++l) {
            Ref *r = p->results.items[k].lane+l;
            if (r->of == join && !r->absolute) r->negative ^= 1;
        }
    }
}
/* Whether nothing but one result reads a term. */
static int belongs_to(const Program *p, const Term *x, const Result *by) {
    if (x->users.count) return 0;
    for (uint32_t i = 0; i < p->results.count; ++i) for (unsigned l = 0; l < p->results.items[i].width; ++l) if (p->results.items+i != by && p->results.items[i].lane[l].of == x) return 0;
    return 1;
}
static unsigned find_readers(Term *t, const Term *x, Search q) {
    unsigned n = 0;
    if (term_is_leaf(t) || !enters(visit_of(t),q,0)) return 0;
    for (unsigned k = 0; k < t->count; ++k) n += (t->in[k].of == x)+find_readers(t->in[k].of,x,q);
    return n;
}
/* How many operands the value x is before the users are counted. */
static unsigned count_readers(const Program *p, const Term *x) {
    Search q = new_search(x);
    unsigned n = 0;
    for (uint32_t i = 0; i < p->results.count; ++i) for (unsigned l = 0; l < p->results.items[i].width; ++l) n += find_readers(p->results.items[i].lane[l].of,x,q);
    return n;
}
static int find_earlier(const Term *t, const Term *x, uint32_t place, Search q) {
    if (term_is_leaf(t) || !enters(visit_of(t),q,0)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if ((t->in[k].of == x && t->place < place) || find_earlier(t->in[k].of,x,place,q)) return 1;
    return 0;
}
/* Whether an operation in front of this place reads the given lane of x and no other one. */
static int find_lane(const Term *t, const Term *x, unsigned lane, uint32_t place, Search q) {
    if (term_is_leaf(t) || !enters(visit_of(t),q,0)) return 0;
    for (unsigned k = 0; k < t->count; ++k) {
        if (t->in[k].of == x && t->place < place && t->in[k].lane[0] == lane && same_lanes(t->in+k,t->width)) return 1;
        if (find_lane(t->in[k].of,x,lane,place,q)) return 1;
    }
    return 0;
}
static int is_lane_read_in_front(const Program *p, const Use *u, uint32_t place) {
    Search q = new_search(u->of);
    for (uint32_t i = 0; i < p->results.count; ++i) for (unsigned l = 0; l < p->results.items[i].width; ++l) if (find_lane(p->results.items[i].lane[l].of,u->of,u->lane[0],place,q)) return 1;
    return 0;
}
/* Whether an operation that stands in front of this place in the source reads x. */
static int is_read_in_front(const Program *p, const Term *x, uint32_t place) {
    Search q = new_search(x);
    for (uint32_t i = 0; i < p->results.count; ++i) for (unsigned l = 0; l < p->results.items[i].width; ++l) if (find_earlier(p->results.items[i].lane[l].of,x,place,q)) return 1;
    return 0;
}
static Term *spread_number(Program *p, Term *x) {
    if (term_is_leaf(x) || x->width != 1 || x->base != BASE_FLOAT || count_readers(p,x) != 1 || term_is_uniform(x) || (!term_is_pair(x) && x->kind != TERM_MAD && x->kind != TERM_DOT)) return x;
    Term *t = NEW(p->cg,Term);
    *t = *x;
    t->width = 3;
    t->triple = 1;
    t->live = 7;
    t->users.items = NULL;
    t->users.count = 0;
    for (unsigned k = 0; k < t->count && t->kind != TERM_DOT; ++k) t->in[k].lane[1] = t->in[k].lane[2] = t->in[k].lane[0];
    *PUSH(p->cg,p->terms) = t;
    return t;
}
/* Whether the source multiplies a product of vectors by a number. */
static int scales_product(const Program *p, const Term *t) {
    const Graph *g = p->graph;
    if (t->place >= g->nodes.count) return 0;
    const Node *n = g->nodes.items+t->place;
    if (n->op != OP_MULTIPLY || n->count != 2 || n->width < 3) return 0;
    for (unsigned k = 0; k < 2; ++k) {
        const Lane *number = n->in[k].lane, *product = n->in[1-k].lane;
        int equal = 1, whole = 1;
        for (unsigned l = 1; l < 3; ++l) { equal = equal && number[l].node == number[0].node && number[l].lane == number[0].lane; whole = whole && product[l].node == product[0].node && product[l].lane == l; }
        if (equal && whole && g->nodes.items[product[0].node].op == OP_MULTIPLY && g->nodes.items[product[0].node].width > 2) return 1;
    }
    return 0;
}
/* (c * u * d).rgb beside c.a * s, with a number d: the product of the variables takes the last lane of c, and the number that of s. */
static int join_factors(Program *p, Result *r, Term *a, Term *b) {
    for (unsigned k = 0; k < 2 && term_is_uniform(b); ++k) for (unsigned i = 0; i < 2; ++i) { /* beside a product of uniforms: one of them goes with the color, the other one with the number */
        const Use *c = a->in+k, *o = a->in+1-k, *first = b->in, *second = b->in+1;
        const Term *x = o->of;
        if (c->of->kind != TERM_INPUT || !is_plain(c,3) || x->kind != TERM_MUL || x->width != 3 || count_readers(p,x) != 1 || term_is_uniform(x) || !scales_product(p,a)) continue;
        const Use *u = x->in+i, *d = x->in+1-i;
        if (!term_is_leaf(u->of) || !term_is_uniform(u->of) || u->negative || u->absolute || !is_plain(u,3) || d->negative || d->absolute || term_is_leaf(d->of) || d->of->width != 1) continue;
        Use in[2] = {*c,*u};
        Ref lane[4];
        int gap = second->lane[0] == LANE_W && second->of->width == 4 && d->of->kind != TERM_DOT;
        Term *color = term_make(p,TERM_MUL,BASE_FLOAT,3,in,2,a->place), *number = gap ? d->of : spread_number(p,d->of);
        if (!gap && number == d->of) return 0;
        for (unsigned l = 0; l < 3; ++l) lane[l] = (Ref){color,(uint8_t)l,0,0,0,0};
        lane[3] = (Ref){first->of,first->lane[0],0,0,0,0};
        in[0] = term_use(p,lane,4);
        if (first->of == u->of && first->lane[0] == LANE_W) { /* the color has its last lane from the same uniform */
            Use all[2] = {*c,*u};
            all[0].lane[3] = LANE_1;
            all[1].lane[3] = LANE_W;
            in[0] = (Use){0};
            in[0].of = term_make(p,TERM_MUL,BASE_FLOAT,4,all,2,a->place);
            for (unsigned l = 0; l < 4; ++l) in[0].lane[l] = (uint8_t)l;
        }
        for (unsigned l = 0; l < 3; ++l) lane[l] = (Ref){number,(uint8_t)(gap ? 0 : l),0,0,0,0};
        lane[3] = (Ref){second->of,second->lane[0],0,0,0,0};
        in[1] = term_use(p,lane,4);
        if (in[1].of->kind != TERM_JOIN) return 0;
        if (in[0].of->kind == TERM_JOIN) in[0].of->inside = 1;
        if (gap) {
            in[1].of->in[1].lane[0] = in[1].of->in[2].lane[0] = LANE_NONE;
            in[1].of->live = 9;
            in[1].lane[1] = in[1].lane[2] = LANE_X;
        } else in[1].of->inside = 1;
        Term *t = term_make(p,TERM_MUL,BASE_FLOAT,4,in,2,a->place);
        t->reversed = (uint8_t)gap;
        for (unsigned l = 0; l < 4; ++l) r->lane[l] = (Ref){t,(uint8_t)l,0,0,0,0};
        return 1;
    }
    for (unsigned k = 0; k < 2; ++k) for (unsigned j = 0; j < 2; ++j) for (unsigned i = 0; i < 2; ++i) {
        const Use *c = a->in+k, *o = a->in+1-k, *w = b->in+j, *s = b->in+1-j;
        const Term *x = o->of;
        if (c->of->kind != TERM_INPUT || c->of->width != 4 || w->of != c->of || w->lane[0] != LANE_W || c->lane[0] != LANE_X || c->lane[1] != LANE_Y || c->lane[2] != LANE_Z) continue;
        if (x->kind != TERM_MUL || x->width != 3 || count_readers(p,x) != 1 || term_is_uniform(x) || !scales_product(p,a)) continue;
        const Use *u = x->in+i, *d = x->in+1-i;
        if (!term_is_leaf(u->of) || !term_is_uniform(u->of) || u->negative || u->absolute || d->negative || d->absolute || term_is_leaf(d->of) || d->of->width != 1 || u->lane[0] != LANE_X || u->lane[1] != LANE_Y || u->lane[2] != LANE_Z) continue;
        Use in[2] = {*c,*u};
        in[0].lane[3] = LANE_W;
        in[1].lane[3] = LANE_1;
        int gap = s->lane[0] == LANE_W && s->of->width == 4 && term_is_leaf(s->of) && d->of->kind != TERM_DOT;
        Term *color = term_make(p,TERM_MUL,BASE_FLOAT,4,in,2,a->place), *number = gap ? d->of : spread_number(p,d->of);
        if (!gap && number == d->of) return 0;
        Ref lane[4];
        for (unsigned l = 0; l < 3; ++l) lane[l] = (Ref){number,(uint8_t)(gap ? 0 : l),0,0,0,0};
        lane[3] = (Ref){s->of,s->lane[0],0,0,0,0};
        in[0] = (Use){0};
        in[0].of = color;
        for (unsigned l = 0; l < 4; ++l) in[0].lane[l] = (uint8_t)l;
        in[1] = term_use(p,lane,4);
        if (in[1].of->kind == TERM_JOIN && gap) { /* only its first and its last lane are computed */
            in[1].of->in[1].lane[0] = in[1].of->in[2].lane[0] = LANE_NONE;
            in[1].of->live = 9;
            in[1].lane[1] = in[1].lane[2] = LANE_X;
        } else if (in[1].of->kind == TERM_JOIN) in[1].of->inside = 1;
        Term *t = term_make(p,TERM_MUL,BASE_FLOAT,4,in,2,a->place);
        t->reversed = (uint8_t)gap; /* such a number becomes the first factor, which is evaluated second */
        for (unsigned l = 0; l < 4; ++l) r->lane[l] = (Ref){t,(uint8_t)l,0,0,0,0};
        return 1;
    }
    return 0;
}
/* (c * d).rgb beside c.a * s, with a number d: it shares a vector with the last lane of the variable, and the other lanes share one with s. When
 * others read the uniform s as well it is the other way round. */
static int join_last(Program *p, Result *r, Term *a, Term *b) {
    if (a->kind != TERM_MUL || a->place >= p->graph->nodes.count) return 0;
    int uniforms = term_is_uniform(b), lanes = p->graph->nodes.items[a->place].width;
    for (unsigned k = 0; k < 2; ++k) for (unsigned j = 0; j < 2u-uniforms; ++j) {
        const Use *d = a->in+k, *v = a->in+1-k, *last = b->in+j, *beside = b->in+1-j;
        if (term_is_leaf(d->of) || d->of->width != 1 || is_function(d->of) || !term_is_leaf(v->of) || v->of->width != lanes || (lanes == 3 && v->of->kind != TERM_UNIFORM) || !is_plain(v,3)) continue;
        if (!uniforms && (last->lane[0] != LANE_W || last->of->width != 4 || (last->of->kind != TERM_INPUT && (last->of->kind != TERM_UNIFORM || j || beside->of->kind == TERM_INPUT)))) continue;
        int turned = 0;
        if (!uniforms && beside->of->kind == TERM_UNIFORM && is_read_in_front(p,beside->of,beside->of == v->of ? d->of->place : b->place) && (beside->of->width == 1 || beside->of == v->of)) { const Use *u = last; last = beside; beside = u; turned = 1; }
        int gap = last->lane[0] == LANE_W && last->of->width == 4 && d->of->kind != TERM_DOT;
        Term *x = gap ? d->of : spread_number(p,d->of);
        int spread = x != d->of;
        Use in[2];
        Ref lane[4];
        for (unsigned l = 0; l < 3; ++l) lane[l] = (Ref){x,(uint8_t)(spread ? l : 0),0,0,0,0};
        lane[3] = (Ref){last->of,last->lane[0],0,0,0,0};
        in[0] = term_use(p,lane,4);
        if (in[0].of->kind != TERM_JOIN) return 0;
        if (spread && (turned || v->of->kind != TERM_UNIFORM || last->of->kind != TERM_INPUT)) in[0].of->inside = 1;
        if (gap) { /* only its first and its last lane are computed */
            in[0].of->in[1].lane[0] = in[0].of->in[2].lane[0] = LANE_NONE;
            in[0].of->live = 9;
            in[0].lane[1] = in[0].lane[2] = LANE_X;
        }
        for (unsigned l = 0; l < 3; ++l) lane[l] = (Ref){v->of,(uint8_t)l,0,0,0,0};
        lane[3] = (Ref){beside->of,beside->lane[0],0,0,0,0};
        in[1] = term_use(p,lane,4);
        if (in[1].of->kind == TERM_JOIN) { if (turned && gap) in[1].of->inside = 1; else in[1].of->beside_last = 1; }
        Term *t = term_make(p,TERM_MUL,BASE_FLOAT,4,in,2,a->place);
        for (unsigned l = 0; l < 4; ++l) r->lane[l] = (Ref){t,(uint8_t)l,0,0,0,0};
        return 1;
    }
    return 0;
}
/* A product of two uniform colors that only this color reads. Its factors change places when the last lane is put beside it. */
static int turned_color(Program *p, const Term *x) {
    unsigned lanes = 0;
    for (uint32_t i = 0; i < p->results.count; ++i) for (unsigned l = 0; l < p->results.items[i].width; ++l) lanes += p->results.items[i].lane[l].of == x;
    return !lanes;
}
/* The same operation for the first three lanes of an output and for the last one is one operation on four lanes. */
static void join_alpha(Program *p, Result *r) {
    Term *a = r->lane[0].of, *b = r->lane[3].of;
    if (r->width != 4 || r->test || (a->kind != TERM_MUL && a->kind != TERM_ADD) || b->kind != a->kind || a->width != 3 || b->width != 1 || a->base != BASE_FLOAT || b->base != BASE_FLOAT || (term_is_uniform(a) && !term_is_uniform(b))) return;
    for (unsigned l = 0; l < 4; ++l) if (r->lane[l].of != (l < 3 ? a : b) || r->lane[l].lane != (l < 3 ? l : 0) || r->lane[l].negative || r->lane[l].absolute) return;
    for (unsigned k = 0; k < 2; ++k) if (a->in[k].negative || a->in[k].absolute || b->in[k].negative || b->in[k].absolute || a->in[k].of->kind == TERM_LITERAL || b->in[k].of->kind == TERM_LITERAL) return;
    if (term_is_uniform(b)) { /* a lane of a vector comes before a number */
        Term *x = b->in[0].of, *y = b->in[1].of;
        if (x->kind != TERM_UNIFORM || y->kind != TERM_UNIFORM) return;
        int number = x->width == 1 && y->width > 1 ? 0 : y->width == 1 && x->width > 1 ? 1 : -1;
        if (number >= 0 && is_read_in_front(p,b->in[number].of,b->place) == number) { Use u = b->in[0]; b->in[0] = b->in[1]; b->in[1] = u; } /* but one that others read as well comes first */
    }
    if (!belongs_to(p,a,r) || !belongs_to(p,b,r)) return;
    if (join_last(p,r,a,b)) return;
    for (unsigned k = 0; k < 2 && a->kind == TERM_MUL && term_is_uniform(b); ++k) for (unsigned i = 0; i < 2; ++i) { /* a product of uniform colors takes the last lane from one of them */
        Term *x = a->in[k].of;
        const Use *last = b->in, *u = x->kind == TERM_MUL && x->width == 3 && term_is_uniform(x) && is_plain(a->in+k,3) ? x->in+i : NULL, *v = u ? x->in+1-i : NULL;
        if (!u || u->of != last->of || u->of->width != 4 || last->lane[0] != LANE_W || !term_is_leaf(u->of) || !term_is_leaf(v->of) || !is_plain(u,3) || !is_plain(v,3) || u->negative || u->absolute || v->negative || v->absolute || count_readers(p,x) != 1) continue;
        Use in[2] = {x->in[1],x->in[0]};
        in[0].lane[3] = i ? LANE_W : LANE_1;
        in[1].lane[3] = i ? LANE_1 : LANE_W;
        Term *color = term_make(p,TERM_MUL,BASE_FLOAT,4,in,2,x->place), *number = a->in[1-k].of;
        Ref lane[4];
        int spread = 0, gap = 0;
        if (!term_is_leaf(number) && number->width == 1) {
            gap = b->in[1].lane[0] == LANE_W && b->in[1].of->width == 4 && number->kind != TERM_DOT;
            Term *y = gap ? number : spread_number(p,number);
            spread = y != number;
            number = y;
        }
        for (unsigned l = 0; l < 3; ++l) lane[l] = (Ref){number,(uint8_t)(number->width == 1 ? 0 : number->kind == TERM_JOIN || spread ? l : a->in[1-k].lane[l]),0,0,0,0};
        lane[3] = (Ref){b->in[1].of,b->in[1].lane[0],0,0,0,0};
        in[0] = (Use){0};
        in[0].of = color;
        for (unsigned l = 0; l < 4; ++l) in[0].lane[l] = (uint8_t)l;
        in[1] = term_use(p,lane,4);
        if (in[1].of->kind != TERM_JOIN) break;
        if (spread) in[1].of->inside = 1;
        else if (gap) {
            in[1].of->in[1].lane[0] = in[1].of->in[2].lane[0] = LANE_NONE;
            in[1].of->live = 9;
            in[1].lane[1] = in[1].lane[2] = LANE_X;
        }
        else if (term_is_leaf(number)) in[1].of->beside_last = 1;
        Term *t = term_make(p,TERM_MUL,BASE_FLOAT,4,in,2,a->place);
        for (unsigned l = 0; l < 4; ++l) r->lane[l] = (Ref){t,(uint8_t)l,0,0,0,0};
        return;
    }
    for (unsigned k = 0; k < 2; ++k) { /* a product of four lanes with a number puts these together in another way */
        const Term *x = a->in[k].of;
        if (!term_is_leaf(x) && x->width == 1 && (is_function(x) || a->place >= p->graph->nodes.count || p->graph->nodes.items[a->place].width != 3)) return;
    }
    if (join_factors(p,r,a,b)) return;
    unsigned turned = 0;
    for (unsigned k = 0; k < 2; ++k) for (unsigned j = 0; j < 2; ++j) { /* a variable that gives all lanes stays whole */
        const Use *u = a->in+k, *v = b->in+j;
        if (term_is_leaf(u->of) && u->of == v->of && u->lane[0] == LANE_X && u->lane[1] == LANE_Y && u->lane[2] == LANE_Z && v->lane[0] == LANE_W) turned = k != j;
    }
    for (unsigned k = 0; k < 2; ++k) { /* a uniform that others read as well goes with the variable, and its last lane with the other factor */
        const Use *u = a->in+k, *v = b->in+(k^turned), *y = b->in+(k^turned^1);
        if (term_is_leaf(u->of) && u->of == v->of && v->lane[0] == LANE_W && y->of->kind == TERM_UNIFORM && is_read_in_front(p,y->of,b->place) && y->of != a->in[!k].of) { turned ^= 1; break; }
    }
    Use in[2];
    for (unsigned k = 0; k < 2; ++k) {
        Ref lane[4];
        const Use *last = b->in+(k^turned);
        Term *x = a->in[k].of;
        int gap = !term_is_leaf(x) && x->width == 1 && x->kind != TERM_DOT && last->lane[0] == LANE_W && last->of->width == 4 && term_is_leaf(last->of);
        if (!gap) x = spread_number(p,x);
        int spread = x != a->in[k].of;
        for (unsigned l = 0; l < 4; ++l) {
            const Use *u = l < 3 ? a->in+k : b->in+(k^turned);
            unsigned n = l < 3 && u->of->width > 1 ? l : 0;
            lane[l] = l < 3 && spread ? (Ref){x,(uint8_t)l,0,0,0,0} : (Ref){u->of,u->lane[n],0,0,0,0};
        }
        in[k] = term_use(p,lane,4);
        if (gap && in[k].of->kind == TERM_JOIN) { /* only its first and its last lane are computed */
            in[k].of->in[1].lane[0] = in[k].of->in[2].lane[0] = LANE_NONE;
            in[k].of->live = 9;
            in[k].lane[1] = in[k].lane[2] = LANE_X;
            continue;
        }
        if (term_is_uniform(b) && in[k].of->kind == TERM_JOIN && !spread && term_is_leaf(x)) in[k].of->beside_last = 1;
        if (!term_is_uniform(a) && !spread && in[k].of->kind == TERM_JOIN && x->width == 3 && (x->kind == TERM_MUL || x->kind == TERM_ADD) && term_is_uniform(x)) {
            if (term_is_uniform(last->of)) { /* the secondary program puts the last lane beside the third one */
                Use two = term_use(p,lane+2,2);
                if (two.of->kind != TERM_JOIN) continue;
                two.of->beside_last = two.of->secondary = 1;
                for (unsigned l = 0; l < 2; ++l) lane[l+2] = (Ref){two.of,(uint8_t)l,0,0,0,0};
                in[k] = term_use(p,lane,4);
                if (in[k].of->kind == TERM_JOIN) in[k].of->beside_last = 1;
            }
            if (x->kind == TERM_MUL && x->in[0].of->kind == TERM_UNIFORM && x->in[1].of->kind == TERM_UNIFORM && turned_color(p,x)) { Use u = x->in[0]; x->in[0] = x->in[1]; x->in[1] = u; }
        }
        int inside = spread; /* so does a vector that is computed from numbers, all others are written by halves */
        for (unsigned j = 0; j < x->count && !term_is_leaf(x); ++j) inside |= !term_is_leaf(x->in[j].of);
        if (inside && in[k].of->kind == TERM_JOIN) in[k].of->inside = 1;
    }
    Term *t = term_make(p,a->kind,BASE_FLOAT,4,in,2,a->place);
    t->reversed = in[1].of->kind == TERM_JOIN && in[1].of->live == 9 && !term_is_uniform(in[0].of);
    for (unsigned k = 0; k < 2; ++k) if (term_is_uniform(a)) { /* the secondary program computes it */
        t->secondary = 1;
        if (in[k].of->kind == TERM_JOIN) in[k].of->secondary = 1;
    }
    for (unsigned l = 0; l < 4; ++l) r->lane[l] = (Ref){t,(uint8_t)l,0,0,0,0};
}
/* The secondary program puts the lane of another uniform, or a number, behind the third lane of a uniform color. */
static void join_uniform_color(Program *p, Result *r) {
    Ref *lane = r->lane;
    if (r->width != 4 || r->test || r->first) return;
    for (unsigned l = 0; l < 4; ++l) if (lane[l].negative || lane[l].absolute || lane[l].of->base != BASE_FLOAT || (l < 3 && (lane[l].of != lane->of || lane[l].lane != l || lane[l].of->kind != TERM_UNIFORM))) return;
    if (lane[3].of == lane->of || !term_is_uniform(lane[3].of) || lane[3].of->kind == TERM_LITERAL) return;
    Use u = term_use(p,lane+2,2);
    if (u.of->kind != TERM_JOIN) return;
    u.of->beside_last = u.of->secondary = 1;
    for (unsigned l = 0; l < 2; ++l) lane[l+2] = (Ref){u.of,(uint8_t)l,0,0,0,0};
}
/* The copy of a constant, or of a uniform that the program reads for nothing else. */
static int is_lone_copy(const Select *s, const Term *t) { return t->kind == TERM_LITERAL || (t->kind == TERM_COPY && (t->in[0].of->kind == TERM_LITERAL || (t->in[0].of->kind == TERM_UNIFORM && !is_computed_from(s,t->in[0].of)))); }
/* The secondary program computes the values in the order in which the outputs that read them are evaluated. That is known when the main program
 * is complete, so the next attempt uses it. */
static void learn_outputs(Select *main, const Select *early, const uint8_t *owner, Term *const *outs, uint32_t count) {
    Hints *h = &main->cg->hints;
    uint32_t first[COUNT(h->order)];
    uint8_t list[COUNT(h->order)], copied[COUNT(h->order)] = {0};
    unsigned n = 0;
    int sorted = 1;
    if (main->p->cg->fragment || h->ordered || h->settled || count < 2 || count > COUNT(h->order) || early->tops.count < 2) return;
    for (uint32_t i = 0; i < count; ++i) first[i] = UINT32_MAX;
    for (uint32_t i = 0; i < main->order.count; ++i) for (unsigned k = 0; k < main->order.items[i]->count; ++k) for (uint32_t j = 0; j < early->tops.count && j < 64; ++j)
        if (main->order.items[i]->in[k].of == early->tops.items[j] && first[owner[j]] == UINT32_MAX) { first[owner[j]] = i; copied[owner[j]] = main->order.items[i]->kind != TERM_COPY || !main->order.items[i]->rooted ? 0 : is_lone_copy(main,early->tops.items[j]) ? 2 : 1; }
    for (uint32_t i = count; i-- > 1;) if (copied[i-1]) { /* a number that is only copied keeps its place among the outputs */
        uint32_t k = i;
        while (k < count && (first[k] == UINT32_MAX || label(main,outs[k]->pack ? outs[k]->pack : outs[k]) > 1)) ++k; /* one that needs more registers comes before all others */
        if (k == count || copied[i-1] == 2) { first[i-1] = UINT32_MAX-1; continue; } /* one that nothing else reads comes last */
        if (k < count) first[i-1] = first[k];
    }
    for (uint32_t i = 1; i < count; ++i) if (first[i] == UINT32_MAX) first[i] = first[i-1]; /* a later root of the same output, or one without such values */
    for (uint32_t i = 0; i < count; ++i) {
        unsigned k = n++;
        for (; k > 0 && first[list[k-1]] > first[i]; --k) { list[k] = list[k-1]; sorted = 0; }
        list[k] = (uint8_t)i;
    }
    if (sorted) return;
    memcpy(h->order,list,n);
    h->ordered = (uint8_t)n;
    cg_retry(main->cg);
}
/* Notes which uniforms of a joined product others read as well, see pair_uniforms. */
static void note_shared(Program *p, const Result *r) {
    Term *t = r->lane[0].of;
    for (unsigned k = 0; k < t->count && t->kind != TERM_JOIN && !term_is_leaf(t) && t->width == 4; ++k) {
        Term *x = t->in[k].of;
        if (x->kind != TERM_JOIN || x->width != 4 || x->in[0].of->kind != TERM_UNIFORM || x->in[3].of->kind != TERM_UNIFORM) continue;
        x->shares_last = count_readers(p,x->in[3].of) > 1 && count_readers(p,x->in[0].of) <= 3; /* this vector has three lanes of it */
    }
}
/* Marks the uniform values by which the program changes an attribute for its position. In front of the rows of mul(m, p) only those that nothing
 * else reads count. */
static void note_changes(const Program *p, Term *t, int rows, Search q) {
    int attribute = 0;
    if (term_is_leaf(t) || t->secondary || !enters(visit_of(t),q,0)) return;
    for (unsigned k = 0; k < t->count; ++k) attribute |= t->in[k].of->kind == TERM_INPUT;
    for (unsigned k = 0; k < t->count; ++k) {
        Term *x = t->in[k].of;
        if (attribute && (t->kind == TERM_ADD || t->kind == TERM_MAD || t->kind == TERM_MUL) && x->secondary && !term_is_leaf(x) && !(rows && count_readers(p,x) > 1)) x->changes_position = 1;
        note_changes(p,x,rows,q);
    }
}
void cg_select(Program *p) {
    if (!p->cg->fragment) lift_signs(p);
    for (uint32_t i = 0; i < p->results.count && !p->cg->fragment && !p->cg->hints.single; ++i) join_alpha(p,p->results.items+i);
    for (uint32_t i = 0; i < p->results.count && !p->cg->fragment && !p->cg->hints.single; ++i) note_shared(p,p->results.items+i);
    for (uint32_t i = 0; i < p->results.count && !p->cg->fragment && !p->cg->hints.single; ++i) join_uniform_color(p,p->results.items+i);
    for (uint32_t i = 0; i < p->results.count && p->cg->fragment; ++i) widen_difference(p,p->results.items+i);
    Select main = {0}, early = {0};
    main.p = early.p = p;
    main.cg = early.cg = p->cg;
    main.out = &p->main;
    early.out = &p->early;
    early.early = 1;
    for (uint32_t i = 0; i < p->results.count; ++i) for (unsigned l = 0; l < p->results.items[i].width; ++l) *PUSH(p->cg,main.tops) = p->results.items[i].lane[l].of;
    count_users(&main);
    if (p->graph->arms.count) walk(&main,part_coordinate);
    count_users(&main);
    walk(&main,guard);
    count_users(&main);
    walk(&main,nest_blocks);
    count_users(&main);
    if (p->cg->fragment) walk(&main,own_tests);
    if (p->cg->fragment) {
        count_users(&main);
        walk(&main,arrange_pair);
    }
    count_users(&main);
    walk(&main,alter_lanes);
    count_users(&main);
    walk(&main,settle_base);
    count_users(&main);
    walk(&main,settle_chain);
    turn_tests(&main);
    if (p->cg->fragment) {
        count_users(&main);
        walk(&main,merge_constants);
        count_users(&main);
        walk(&main,split_constants);
        walk(&main,fill_factors);
        count_users(&main);
        walk(&main,settle_repeated);
        walk(&main,leave_alpha);
        for (uint32_t i = 0; i < p->results.count; ++i) split_tested(&main,p->results.items+i);
        count_users(&main);
    }
    walk(&main,hoist_pair);
    count_users(&main);
    walk(&main,find_single);
    for (uint32_t i = 0; i < p->results.count; ++i) if (p->results.items[i].width > 1) for (unsigned l = 0; l < p->results.items[i].width; ++l) p->results.items[i].lane[l].of->single = 1;
    walk(&main,widen);
    walk(&main,pool_factor);
    if (p->cg->fragment) walk(&main,note_bounded);
    if (main.edge) walk(&main,note_late);
    if (p->cg->fragment) {
        count_users(&main);
        for (uint32_t i = 0; i < p->results.count; ++i) if (!p->results.items[i].test) turn_part(&main,p->results.items+i);
    }
    if (!p->cg->fragment) {
        count_users(&main);
        for (uint32_t i = 0; i < p->results.count; ++i) split_color(&main,p->results.items+i);
        count_users(&main);
        for (uint32_t i = 0; i < p->results.count; ++i) push_swizzle(&main,p->results.items+i);
    }
    walk(&main,forget_users);
    main.tops.count = 0;
    for (uint32_t i = 0; i < p->results.count && p->cg->fragment; ++i) if (!p->results.items[i].test) push_swizzle(&main,p->results.items+i);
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
        if (t->kind != TERM_COPY || t->color || t->width > 1 || t->edge || (p->cg->fragment && t->first & 1) || (t->in[0].of->kind != TERM_UNIFORM && !(t->constant == CONSTANT_BANK && t->lone)) || !is_whole_output(p,t->first)) continue;
        t->secondary = 1;
        for (uint32_t k = 0; k < i; ++k) {
            Term *y = main.tops.items[k];
            if (y->kind == TERM_COPY && y->width == 1 && y->in[0].of->kind == TERM_COPY && y->in[0].of->in[0].of == t->in[0].of && y->in[0].of->in[0].lane[0] == t->in[0].lane[0]) { t = y->in[0].of; break; }
        }
        Use u = {t,{0},0,0,0,0,0,0,NULL,0,0};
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
    walk(&main,place_condition);
    if (p->cg->fragment) walk(&main,settle_pair);
    if (p->cg->fragment) {
        count_users(&main);
        walk(&main,join_conditions);
    }
    walk(&main,settle_dot);
    if (p->cg->fragment) {
        cg_guess_uniforms(p);
        walk(&main,gather_constants);
        walk(&main,note_rows);
        walk(&main,arrange_uniforms);
        walk(&main,gather_row);
        walk(&main,hoist);
    }
    walk(&main,forget_users);
    if (p->cg->fragment) {
        count_users(&main);
        walk(&main,note_common);
        walk(&main,note_float_half);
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
    count_users(&main);
    walk(&main,share_variable);
    walk(&main,forget_users);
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
        count_users(&main);
        walk(&main,change_by_operation);
        walk(&main,forget_users);
        number_queries(&main);
        count_users(&main);
        walk(&main,change_by_copy);
        walk(&main,change_constant_row);
        walk(&main,change_row);
        walk(&main,copy_constants);
        walk(&main,copy_beside);
        walk(&main,sign_factor);
        walk(&main,forget_users);
        walk(&main,gather_pair);
        walk(&main,read_spots);
        walk(&main,note_lanes);
        cg_plan(p);
        for (uint32_t i = 0; i < main.tops.count; ++i) arrange_color(&main,main.tops.items[i],p->primary_words);
    }
    if (p->cg->fragment) walk(&main,note_whole_row);
    else {
        count_users(&main);
        walk(&main,note_attribute);
        walk(&main,pair_uniforms);
        walk(&main,forget_users);
    }
    walk(&main,find_samples);
    if (main.samples || p->cg->fragment) count_users(&main);
    note_weights(&main);
    Term *ahead = NULL, *behind = NULL;
    for (uint32_t i = 0; i < main.tops.count; ++i) {
        if (i+1 < main.tops.count && begins_with_dots(p,main.tops.items[i],main.tops.items[i+1])) {
            Term *a = early_row(main.tops.items[i]), *b = early_row(main.tops.items[i+1]);
            if (a->place < b->place) { uint32_t place = a->place; a->place = b->place; b->place = place; ahead = b; behind = a; }
        }
        if (main.samples) find_early(&main,&early,main.tops.items[i]);
    }
    uint8_t owner[64] = {0};
    uint32_t outputs = main.tops.count;
    Term **outs = cg_alloc(p->cg,(outputs+1)*sizeof *outs);
    for (uint32_t i = 0; i < outputs; ++i) outs[i] = main.tops.items[i];
    for (uint32_t i = 0; i < main.tops.count && !main.samples && !p->cg->fragment; ++i) {
        unsigned from = early.tops.count, at = p->cg->hints.ordered == main.tops.count ? p->cg->hints.order[i] : i;
        find_early(&main,&early,main.tops.items[at]);
        uint32_t whole = at;
        for (uint32_t k = 0; k < main.roots.count && at < outputs; ++k) if (main.roots.items[k].term == main.tops.items[at]) { /* the values of one output stay together */
            for (uint32_t j = 0; j < whole; ++j) for (uint32_t i2 = 0; i2 < main.roots.count; ++i2) if (main.roots.items[i2].term == main.tops.items[j] && main.roots.items[i2].output == main.roots.items[k].output && j < whole) whole = j;
        }
        for (uint32_t k = from; k < early.tops.count && k < COUNT(owner); ++k) owner[k] = (uint8_t)whole;
    }
    for (uint32_t n = 0; !main.samples && p->cg->fragment && n < main.tops.count; ++n) { /* the parts of a color of halves like the operands of an operation, the last one first */
        Term *next = NULL;
        for (uint32_t i = 0; i < main.tops.count; ++i) {
            Term *t = main.tops.items[i];
            if (t->issued) continue;
            if (!next || (next->color && t->color && next->base == BASE_HALF && t->base == BASE_HALF && packed_need(&main,t) >= packed_need(&main,next))) next = t;
        }
        if (!next) break;
        find_early(&main,&early,next);
        if (!next->issued) { next->issued = 1; *PUSH(p->cg,main.found) = next; }
    }
    if (!main.samples && p->cg->fragment) walk(&main,forget_users);
    for (uint32_t i = 0; i < main.aside.count; ++i) add_root(&early,main.aside.items[i],early.tops.count,0);
    /* The constants of the innermost sum come first, but those that operations on halves have read before come last. */
    for (unsigned late = 0; late < 2; ++late) for (uint32_t i = main.widened.count; i-- > 0;)
        if (main.widened.items[i]->late == late) add_root(&early,main.widened.items[i],early.tops.count,0);
    if (main.samples || p->cg->fragment || p->cg->hints.ordered) for (uint32_t i = 0; i < early.tops.count; ++i) early.tops.items[i]->rank = i+1;
    if (ahead && behind && ahead->rank > behind->rank && behind->rank && !p->cg->fragment) { uint32_t rank = ahead->rank; ahead->rank = behind->rank; behind->rank = rank; } /* they have changed their places */
    for (uint32_t i = 0; i < main.found.count; ++i) main.found.items[i]->issued = 0;
    main.found.count = 0;
    if (p->cg->fragment) {
        count_users(&main);
        walk(&main,note_added);
        if (!main.samples) walk(&main,forget_users);
    }
    for (uint32_t i = 0; i < p->results.count && !p->cg->fragment; ++i) for (unsigned l = 0; l < p->results.items[i].width && !p->results.items[i].output; ++l) {
        Term *t = p->results.items[i].lane[l].of;
        note_changes(p,t,t->kind == TERM_DOT,new_search(t));
    }
    if (early.tops.count) {
        count_users(&early);
        walk(&early,settle_sample);
        walk(&early,settle_choice);
        walk(&early,place_condition);
        if (p->cg->fragment) {
            count_users(&early);
            walk(&early,join_conditions);
        }
        walk(&early,forget_users);
        if (p->cg->fragment) walk(&early,copy_constants);
        select_stream(&early);
        walk(&early,forget);
    }
    select_stream(&main);
    learn_outputs(&main,&early,owner,outs,outputs);
    share_halves(p);
}
