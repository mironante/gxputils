#include "terms.h"
#include <string.h>

/* The machine form of an operation whose operands have their registers. A
 * product or a sum is also a mad with a constant, which reads its operands
 * from other places. */

const char cg_second_swizzles[] = "xxxx yyyy zzzz wwww xyzw yzww xyzz xxyz xyxy xywz zxyw zwzw yzxz xxyy xzww xyz1";
static const char NATURAL[] = "xx yy zz ww xy zw";
static const char THREE[] = "xxx yyy zzz www xyz yzw xxy xyx yyx yyz zxy xzy yzx zyx zzy xyy yxy xxz yxx xy0 x10 xy1";
static const char THREE_ONE[] = "xxx yyy zzz www xyz yzw xxy xyx yyx yyz zxy xzy yzx zyx zzy xyy yxy xxz yxx xy1 xy0 x10 x00 x1";

int cg_swizzle(const char *table, const uint8_t *lane, unsigned count) {
    static const char names[] = "xyzw01";
    for (const char *row = table; *row;) {
        unsigned n = 0, k = 0;
        while (row[n] && row[n] != ' ') ++n;
        while (k < count && k < n && lane[k] <= LANE_1 && row[k] == names[lane[k]]) ++k;
        if (k == count) return 1;
        row += row[n] ? n+1 : n;
    }
    return 0;
}

static int is_inside(const Read *r) { return r->web && r->web->bank == BANK_INTERNAL; }
static int is_function(unsigned op) { return op >= MOP_RCP && op <= MOP_EXP; }

/* Whether one move reads all lanes of a register with halves in this order. The lanes in `open` are not read. */
int cg_find_order(uint8_t *lane, unsigned open) {
    static const uint8_t known[] = {0,0,0,0, 1,1,1,1, 2,2,2,2, 3,3,3,3, 0,1,2,3, 1,2,3,3, 0,1,2,2, 0,0,1,2, 0,1,0,1, 0,1,3,2, 2,0,1,3, 2,3,2,3, 1,2,0,2, 0,0,1,1, 0,2,3,3};
    for (unsigned k = 0; k < sizeof known; k += 4) {
        int all = 1;
        for (unsigned l = 0; l < 4; ++l) all = all && (open>>l & 1 || known[k+l] == lane[l]);
        if (all) { memcpy(lane,known+k,4); return 1; }
    }
    return 0;
}
/* Completes the n lanes of a second operand with the first row that has them. */
static void complete_row(uint8_t *lane, unsigned n) {
    static const char names[] = "xyzw01";
    for (const char *row = cg_second_swizzles; *row; row += row[4] ? 5 : 4) {
        unsigned k = 0;
        while (k < n && lane[k] <= LANE_1 && row[k] == names[lane[k]]) ++k;
        if (k < n) continue;
        for (; k < 4; ++k) lane[k] = (uint8_t)(strchr(names,row[k])-names);
        return;
    }
}

/* The lanes an operand reads for the written lanes. */
static unsigned pattern(const Step *s, unsigned k, uint8_t *lane) {
    unsigned n = 0;
    memset(lane,LANE_X,4);
    for (unsigned l = 0; l < 4; ++l) if (s->mask>>l & 1) lane[n++] = s->in[k].lane[l];
    /* Unified registers are named in pairs. */
    const Read *r = s->in+k;
    if (r->web && r->web->bank != BANK_INTERNAL) {
        int low = 99;
        for (unsigned l = 0; l < n; ++l) if (lane[l] <= LANE_W && web_origin(r->web,lane[l])+lane[l] < low) low = web_origin(r->web,lane[l])+lane[l];
        for (unsigned l = 0; l < n; ++l) if (lane[l] <= LANE_W) lane[l] = (uint8_t)(web_origin(r->web,lane[l])+lane[l]-(low & ~1));
    }
    return n;
}
/* The first operand has a swizzle of three lanes in a mad, which counts even where they are not written. */
static int fits_mad(const Step *s, unsigned k) {
    const Read *r = s->in+k;
    uint8_t lane[4];
    unsigned n = pattern(s,k,lane), low = LANE_W, last = 3;
    if (!r->web) {
        for (unsigned l = 1; l < n; ++l) if (lane[l] != lane[0]) return cg_swizzle(THREE,lane,n);
        return 1; /* one number is a register of constants */
    }
    if (r->second) {
        complete_row(lane,n);
        return cg_swizzle(THREE,lane,3);
    }
    if (n == 2 && !r->negative && !is_inside(r) && cg_swizzle(NATURAL,lane,n)) return 1;
    while (!(s->mask>>last & 1)) --last;
    for (unsigned l = 0; l < 4; ++l) if (s->mask>>l & 1 && r->lane[l] < low) low = r->lane[l];
    int moved = (int)lane[n-1]-(int)r->lane[last];
    for (unsigned i = 0; n < 3; ++i, ++n) {
        unsigned from = r->behind[i];
        int to = (int)from+moved;
        lane[n] = (uint8_t)(from > LANE_W || is_inside(r) ? from : from < low || to > LANE_W ? LANE_0 : (unsigned)to);
    }
    return cg_swizzle(THREE,lane,3);
}

/* The second source of a product or sum can read operand k. */
static int is_second(const Step *s, unsigned k) {
    uint8_t lane[4], moved[4] = {0};
    unsigned n = pattern(s,k,lane), i = 0;
    if (!s->in[k].web) return 1;
    if (is_inside(s->in+k)) return cg_swizzle(cg_second_swizzles,lane,n);
    if (n == 2) return cg_swizzle(NATURAL,lane,n);
    for (; i < n; ++i) {
        if (lane[i] > LANE_W || lane[i]/2 != lane[0]/2) return 0;
        moved[i] = lane[i]%2;
    }
    return cg_swizzle(cg_second_swizzles,moved,n);
}

static void exchange(Step *s) { Read r = s->in[0]; s->in[0] = s->in[1]; s->in[1] = r; }
static void set_constant(Read *r, uint32_t bits) {
    memset(r,0,sizeof *r);
    memset(r->lane,LANE_NONE,4);
    r->used = 1;
    for (unsigned l = 0; l < 4; ++l) r->value[l] = bits;
}

/* Whether a row of the table has the lanes of operand k where they are written. */
static int is_listed_there(const Step *s, unsigned k) {
    for (const char *row = cg_second_swizzles; *row; row += row[4] ? 5 : 4) {
        unsigned l = 0;
        while (l < 4 && (!(s->mask>>l & 1) || s->in[k].lane[l] > LANE_W || row[l] == "xyzw"[s->in[k].lane[l]])) ++l;
        if (l == 4) return 1;
    }
    return 0;
}
/* An operation on halves has a free first operand, the second one takes the swizzles of a table and no sign. */
static void choose_half(Step *s) {
    uint8_t lane[4];
    if (s->op == MOP_MAD && s->in[0].negative) { s->in[0].negative = 0; s->in[1].negative ^= 1; }
    if (s->op < MOP_MUL || s->op > MOP_DOT || s->op == MOP_FRACTION || !s->in[1].used || (s->single && s->arranged)) return;
    unsigned n = s->op == MOP_DOT ? 4 : pattern(s,1,lane);
    if (s->op == MOP_DOT) {
        if (s->in[0].lane[3] == LANE_0) s->in[1].lane[3] = LANE_1;
        return;
    }
    if (s->single && s->term && s->in[0].web && (s->in[0].web->half || (s->to == FORMAT_F16 && s->in[0].web->bank == BANK_INTERNAL)) && !s->in[0].absolute && !term_is_leaf(s->term->in[0].of) && s->term->in[0].of->kind != TERM_SAMPLE) return;
    if (!s->in[1].web && s->op != MOP_MIN && s->op != MOP_MAX) { /* a constant comes first when the other operand allows it */
        if (!s->in[0].negative && cg_swizzle(cg_second_swizzles,lane,pattern(s,0,lane))) exchange(s);
        return;
    }
    if (s->mask == 6 && s->web && s->web->bank == BANK_INTERNAL && s->in[1].web && !s->in[0].negative && !s->in[1].negative && is_listed_there(s,1)) return;
    if (!s->in[0].negative && (s->in[1].negative || !cg_swizzle(cg_second_swizzles,lane,n) || (s->mask == 6 && s->in[1].web && s->web && s->web->bank == BANK_INTERNAL && !is_listed_there(s,1)))) exchange(s);
}

static void choose(Step *s) {
    uint8_t lane[4], second[4];
    if (s->to == FORMAT_F16 && !is_function(s->op)) { choose_half(s); return; }
    unsigned n = pattern(s,0,lane);
    int a = is_inside(s->in), b = is_inside(s->in+1), c = is_inside(s->in+2);
    if (s->op == MOP_DOT) {
        unsigned last = s->detail-1u;
        int crossed = s->padded && (s->in[1].lane[0] != LANE_X || s->in[1].lane[1] != LANE_Y);
        if (a && (!b || s->in[1].negative || crossed)) exchange(s);
        if (s->padded) s->in[1].lane[last] = LANE_1; /* a product of zero fills the operation */
    } else if (s->single) {
        int beside = s->web && n == 2 && lane[0] <= LANE_W && lane[1] > LANE_W; /* one lane in front of a constant */
        if (a && !beside && n <= 3 && cg_swizzle(THREE_ONE,lane,n) && !(n == 1 && lane[0] != LANE_X)) {
            s->op = MOP_MAD;
            set_constant(s->in+2,0);
            exchange(s);
            s->in[0].negative = s->in[1].negative;
            s->in[1].negative = 0;
        } else if (s->turned && (!a || n == 4) && (n != 2 || is_second(s,0)) && !(n == 4 && s->in[0].web && !cg_swizzle(cg_second_swizzles,lane,4))) exchange(s);
    } else if (s->op == MOP_MAD) {
        int negative = s->in[0].negative ^ s->in[1].negative;
        if (c && (a || b)) {
            if (a && !b) exchange(s);
            s->in[0].negative = (uint8_t)negative; /* source 0 carries the sign of the product */
            s->in[1].negative = 0;
            return;
        }
        if (!s->in[0].web && s->in[1].web && !c && n > 1) exchange(s); /* a constant is never the first source */
        else if (s->arranged) ;
        else if (s->in[0].uniform && !s->in[1].uniform && !(a && s->term && s->term->width == 1)) exchange(s);
        pattern(s,1,second);
        if (s->arranged) ;
        else if (n == 2 && is_inside(s->in+1) && second[0] == LANE_Z && second[1] == LANE_W) exchange(s);
        else if (s->turned && !s->in[1].uniform && !is_inside(s->in)) exchange(s);
        if (!c && s->in[0].web && s->in[1].web && s->in[0].web->bank == BANK_OUTPUT && s->in[1].web->bank != BANK_OUTPUT && s->in[1].web->bank != BANK_SA) exchange(s); /* the first source names no output */
        s->in[0].negative = 0;
        s->in[1].negative = (uint8_t)negative; /* source 1 carries the sign of the product */
    } else if (s->op == MOP_DDX || s->op == MOP_DDY) s->in[1] = s->in[0];
    else if (s->op == MOP_MUL || s->op == MOP_ADD || s->op == MOP_MIN || s->op == MOP_MAX) {
        if ((s->op == MOP_ADD || s->op == MOP_MUL) && (a || b) && n <= 3 && !(s->mask == 8 && s->web && s->web->bank == BANK_INTERNAL) && s->in->at != 4) {
            /* A mad with a constant reads one operand from anywhere, here the first. */
            int third = a && (s->in[0].web->third || s->remains);
            int turned = a && !b && (n == 2 || s->mask & 1 || third);
            if (turned) exchange(s);
            if (third && s->remains) memset(s->in[1].behind,s->in[1].lane[2],3);
            else if (third && s->web && s->web->bank == BANK_OUTPUT && s->web->index & 1) memset(s->in[1].behind,LANE_X,3);
            else if (third) memcpy(s->in[1].behind,(uint8_t[3]){LANE_Y,LANE_0,LANE_NONE},3);
            pattern(s,1,second);
            if (is_inside(s->in+1) && fits_mad(s,0) && (s->in[1].second || third ? cg_swizzle(THREE,second,n) : fits_mad(s,1))) {
                if (s->op == MOP_ADD) { s->in[2] = s->in[1]; set_constant(s->in+1,0x3f800000u); }
                else {
                    set_constant(s->in+2,0);
                    s->in[0].negative ^= s->in[1].negative; /* source 0 has the sign of the product */
                    s->in[1].negative = 0;
                }
                s->op = MOP_MAD;
                return;
            }
            if (turned) exchange(s);
        }
        if (!s->in[0].negative && n > 1 && !is_second(s,1) && is_second(s,0)) exchange(s);
    }
}

static unsigned lowest(unsigned mask) { unsigned l = 0; while (!(mask>>l & 1)) ++l; return l; }
/* Whether an operation on halves takes one lane of a value for a whole vector. */
static int is_spread_out(const Term *t) {
    for (uint32_t i = 0; i < t->users.count; ++i) for (unsigned k = 0; k < t->users.items[i]->count; ++k) {
        const Term *y = t->users.items[i];
        if (y->in[k].of != t || y->base != BASE_HALF || term_reads(y) < 2 || y->in[k].lane[0] != y->in[k].lane[1]) continue;
        if (y->kind != TERM_MAD || y->in[0].of != y->in[1].of) return 1; /* a product of both lanes is one lane itself */
    }
    return 0;
}
/* Whether only operations on one lane read t. */
static int feeds_numbers(const Term *t) {
    for (uint32_t i = 0; i < t->users.count; ++i) if (t->users.items[i]->width > 1) return 0;
    return t->users.count != 0;
}
/* The lanes of the first operand of an operation on halves that are not written. */
static void complete_half(const Step *s, uint8_t *lane, unsigned n) {
    int table = (s->op == MOP_MUL || s->op == MOP_ADD) && !s->in[0].negative;
    if (lane[0] > LANE_W) return;
    if (n == 2 && s->term && s->term->paired && s->in[1].uniform && lane[1] <= LANE_W && lane[1] != lane[0] && !(table && !(lane[0] & 1) && lane[1] == lane[0]+1)) {
        unsigned first = s->term->origin ? s->term->origin-1u : lane[0];
        int spread = is_spread_out(s->term);
        if (spread || first != LANE_X || lane[1] != LANE_Y) {
            if (!spread && !s->term->origin && lane[0] != LANE_Z && !s->web->half) { /* the fourth lane with the third one repeats that */
                memset(lane+2,lane[1] == LANE_Z ? LANE_Z : feeds_numbers(s->term) ? LANE_X : LANE_0,2);
                return;
            }
            memset(lane+2,spread || first == LANE_Z ? lane[0] : first == LANE_X ? (lane[1] == LANE_W && feeds_numbers(s->term) ? LANE_X : LANE_0) : lane[1],2);
            return;
        }
    }
    if (n == 2 && table && lane[0] == LANE_W && lane[1] == LANE_Z && !s->web->half && s->term && !s->term->paired) { lane[2] = lane[3] = LANE_Z; return; }
    if (n == 3 && lane[2] == LANE_1) { lane[3] = LANE_0; return; } /* see extend_dot */
    int plain = 1;
    if (n == 1 && !table && lane[0] == LANE_Z && s->in[0].lane[lowest(s->mask)] == LANE_X && s->rest[1] > LANE_W) { /* the first lane of the upper word */
        lane[1] = LANE_W;
        lane[2] = lane[3] = LANE_0;
        return;
    }
    for (unsigned l = 0; l < n; ++l) plain = plain && lane[l] == l;
    if (n == 1 && table) memset(lane,lane[0],4);
    else if (n == 2 && table && lane[1] == lane[0]+1 && !(lane[0] & 1)) for (unsigned l = 2; l < 4; ++l) lane[l] = (uint8_t)(lane[0] ? LANE_0 : l);
    else if (table) complete_row(lane,n);
    else for (unsigned l = n; l < 4; ++l) lane[l] = (uint8_t)(s->rest[l] < n ? lane[s->rest[l]] : plain ? l : n == 1 ? lane[0] & ~1u : LANE_X);
}
static unsigned lane_count(unsigned mask) { return (mask & 1)+(mask>>1 & 1)+(mask>>2 & 1)+(mask>>3 & 1); }

/* The unwritten lanes of an operation for one lane of a coordinate: the vector itself when its first lane is read. */
static void complete_sampled(const Step *s, uint8_t *lane, unsigned top) {
    unsigned value = lane[top], raw = s->in[0].lane[lowest(s->mask)];
    if (value > LANE_W || raw > LANE_W) return;
    if (s->term->kind == TERM_ONE) { if (top) lane[0] = LANE_0; }
    else if ((s->op == MOP_MUL || s->op == MOP_ADD) && !s->in[0].negative) memset(lane,(int)value,4);
    else for (unsigned l = 0; l < 4; ++l) if (l != top) lane[l] = (uint8_t)(l < top ? value : raw == LANE_X ? l : LANE_0);
}
/* The unwritten lanes of an operation that puts the upper lane of a pair beside a copied one. */
static void complete_joined(const Step *s, uint8_t *lane) {
    unsigned value = lane[1], raw = s->in[0].lane[lowest(s->mask)];
    int positive = (s->op == MOP_MUL || s->op == MOP_ADD) && !s->in[0].negative, one = s->term && s->term->kind == TERM_ONE;
    if (value > LANE_W || raw > LANE_W) return;
    if (s->op == MOP_FRACTION) {
        lane[0] = (uint8_t)value;
        lane[2] = lane[3] = raw == LANE_X ? LANE_X : s->joined == 3 ? LANE_0 : (uint8_t)value;
    } else if (one && raw == LANE_X) memset(lane,LANE_X,4);
    else if (one || s->joined == 3) {
        lane[0] = raw == LANE_X ? LANE_Z : LANE_0;
        lane[2] = lane[3] = raw == LANE_X ? LANE_X : LANE_0;
    } else {
        lane[0] = (uint8_t)value;
        if (!positive && lane[2] != LANE_0) { lane[2] = LANE_Z; lane[3] = LANE_W; }
    }
}

/* The unwritten lanes of an operation that gives one lane of a vector. Those behind the first lane of a variable depend on the
 * place in the vector, a texel repeats its other lanes and a variable has zeros beside them. A fraction repeats all lanes but
 * the last two of a variable. */
static void complete_lane(const Step *s, unsigned op, uint8_t *lane, unsigned top, unsigned place) {
    static const char FIRST[2][4][5] = {{"xyzw","xxzw","xwxx","zxxx"},{"xxxx","xxxx","xwxx","zxxx"}};
    const Read *r = s->in;
    unsigned value = lane[top], raw = r->lane[lowest(s->mask)];
    int positive = (op == MOP_MUL || op == MOP_ADD) && !r->negative, texel = r->web->term && (r->web->term->kind == TERM_QUERY || r->web->term->kind == TERM_SAMPLE);
    if (r->web->term && r->web->term->raised && r->web->term->added && place > 1) { /* it lies in the same lane as the result */
        for (unsigned l = 0; l < 4; ++l) if (l != top) lane[l] = (uint8_t)(l > top && place == 2 && l == 1 ? value+1u : (unsigned)LANE_0);
        return;
    }
    if (s->term->taken && r->negative) { /* the lanes behind it are zeros */
        for (unsigned l = 0; l < 4; ++l) lane[l] = (uint8_t)(l > top ? (unsigned)LANE_0 : value);
        return;
    }
    if (op == MOP_FRACTION && place) {
        for (unsigned l = 0; l < 4; ++l) lane[l] = (uint8_t)(l > 1 && raw != LANE_X && !texel && place > 1 ? (unsigned)LANE_0 : value);
        return;
    }
    for (unsigned l = 0; l < 4; ++l) {
        unsigned from = raw != LANE_X ? 0 : (unsigned)(strchr("xyzw",FIRST[positive][place][l])-"xyzw");
        if (l == top) continue;
        if (raw == LANE_X) lane[l] = (uint8_t)(from+value > LANE_W ? (unsigned)LANE_0 : from+value);
        else lane[l] = (uint8_t)(texel || (place < 2 && (positive || l < top)) ? value : (unsigned)LANE_0);
    }
}

/* The unwritten lanes of an operation that computes the last lane of an internal vector from another one. */
static int is_last_lane(const Step *s, const Instruction *out, int paired, unsigned k) {
    return !k && !paired && s->op >= MOP_MUL && s->op <= MOP_MAX && s->to == FORMAT_F32 && out->dst.bank == BANK_INTERNAL && out->dst.mask == 8;
}
static void complete_last(const Step *s, uint8_t *lane) {
    unsigned value = lane[3];
    if (value > LANE_W || ((s->op == MOP_MUL || s->op == MOP_ADD) && !s->in[0].negative)) return;
    for (unsigned l = 0; l < 3; ++l) lane[l] = (uint8_t)(value == LANE_X ? l : l && s->op != MOP_FRACTION ? LANE_X : value);
}

Instruction cg_form(const Step *step, int paired) {
    Step form = *step;
    const Step *s = &form;
    Instruction out = {0};
    int down = 0, moves;
    if (s->op == MOP_ADDRESS) { /* of an element of a buffer */
        out.op = MOP_ADDRESS;
        out.to = out.from = FORMAT_U32;
        out.dst.bank = s->web->bank;
        out.dst.index = s->web->index;
        out.dst.mask = 1;
        for (unsigned k = 0; k < 3; ++k) memset(out.src[k].lane,LANE_NONE,4);
        out.src[0].bank = s->in[0].web->bank;
        out.src[0].index = (uint16_t)(s->in[0].web->index+s->in[0].lane[0]/2);
        out.src[0].lane[0] = s->in[0].lane[0] & 1;
        out.src[1].bank = BANK_IMMEDIATE;
        out.src[1].value[0] = s->in[1].value[0];
        out.src[2].bank = s->in[2].used ? s->in[2].web->bank : BANK_SA;
        out.src[2].index = s->in[2].used ? s->in[2].web->index : (uint16_t)s->in[1].value[1];
        out.src[2].lane[0] = LANE_X;
        return out;
    }
    if (s->op == MOP_LOAD && s->in[0].used) { /* a whole element, whose address has been computed */
        out.op = MOP_LOAD;
        out.to = out.from = FORMAT_F32;
        out.count = s->detail;
        out.dst.bank = BANK_TEMP;
        out.dst.index = (uint16_t)s->in[1].value[1];
        out.dst.mask = 1;
        for (unsigned k = 0; k < 3; ++k) memset(out.src[k].lane,LANE_NONE,4);
        out.src[0].bank = s->in[0].web->bank;
        out.src[0].index = s->in[0].web->index;
        out.src[0].lane[0] = LANE_X;
        out.src[1].bank = BANK_IMMEDIATE;
        out.src[1].value[0] = s->in[1].value[0];
        return out;
    }
    if (s->op == MOP_LOAD) { /* words from a buffer */
        out.op = MOP_LOAD;
        out.to = out.from = FORMAT_F32;
        out.count = s->detail > 1 ? s->detail : 0;
        out.dst.bank = s->web->bank;
        out.dst.index = s->web->index;
        out.dst.mask = 1;
        memset(out.src[0].lane,LANE_NONE,4);
        out.src[1] = out.src[0];
        out.src[0].bank = BANK_SA;
        out.src[0].index = (uint16_t)s->in[1].value[1];
        out.src[0].lane[0] = LANE_X;
        out.src[1].bank = BANK_IMMEDIATE;
        out.src[1].value[0] = s->in[1].value[0]+(s->detail < 2); /* the addresses lie one word in front of the buffers */
        return out;
    }
    if (!paired) choose(&form);
    else if (form.op == MOP_ADD && (form.mask & 7) == 7 && form.in[0].negative && !form.in[1].negative && form.in[1].web && is_inside(form.in) && !is_inside(form.in+1)) exchange(&form); /* a difference names what lies in unified registers first */
    else if ((form.op == MOP_MUL || form.op == MOP_ADD) && (form.mask & 7) == 7 && !form.in[0].negative && !is_second(&form,1) && is_second(&form,0)) exchange(&form);
    else if (form.op == MOP_MUL && form.mask == 15 && !form.in[0].negative && !form.in[1].negative && form.in[0].web && form.in[1].web && form.in[0].lane[3] > LANE_W && form.in[1].lane[3] == LANE_W && is_second(&form,1) && !(form.in[0].web->bank == BANK_PA && is_inside(form.in+1))) exchange(&form); /* only the last source of a pair has constants beside lanes */
    else if (s->op == MOP_MAD && s->in[0].negative != s->in[1].negative) { /* the sign is that of the second source */
        exchange(&form);
        form.in[0].negative = 0;
        form.in[1].negative = 1;
    }
    out.op = s->op;
    out.to = s->to;
    out.from = s->from;
    out.relation = s->relation;
    out.detail = s->detail;
    out.when = s->when;
    out.sync = s->sync;
    if (out.op == MOP_MOVE && s->from == FORMAT_F16 && s->to == FORMAT_F16 && s->in[0].used && s->in[0].web && s->in[0].web->bank == BANK_INTERNAL && s->web && s->web->bank != BANK_INTERNAL) { /* an internal register has no halves */
        out.op = MOP_PACK;
        out.from = FORMAT_F32;
    }
    out.dual = s->dual;
    out.matrix = s->matrix;
    out.halved = s->op == MOP_SAMPLE && s->in[0].used && s->in[0].web && s->in[0].web->half;
    out.edge = s->term && s->term->edge && s->term->edge != 3;
    out.vector = s->vector;
    out.scaled = s->scaled;
    out.trails = s->term && s->term->edge == 4;
    out.row = s->row;
    if (s->op == MOP_NOP || s->op == MOP_KILL || s->op == MOP_BRANCH) return out;
    if (s->op == MOP_TEST && !s->web) {
        out.dst.bank = BANK_PREDICATE;
        out.dst.index = s->predicate;
        out.dst.mask = 1;
    }
    if (s->op == MOP_PACK && s->in[0].used && s->in[0].web && s->in[0].web->raw && s->from != FORMAT_F16) { /* integers in a register of an attribute */
        const Read *r = s->in;
        unsigned lane = 0, narrow = s->in[0].web->raw > 1;
        out.dst.bank = (uint8_t)web_bank(s->web,lowest(s->mask));
        out.dst.index = (uint16_t)(web_origin(s->web,lowest(s->mask))+(int)lowest(s->mask));
        while (lane < 3 && !(s->mask>>lane & 1)) ++lane;
        unsigned first = r->lane[lane];
        memset(out.src[0].lane,LANE_NONE,4);
        out.src[0].bank = r->web->bank;
        out.src[0].index = (uint16_t)(r->web->index+(narrow ? 0 : first/2));
        out.dst.mask = (uint8_t)(s->mask>>lane);
        for (unsigned l = lane; l < 4; ++l) if (s->mask>>l & 1) out.src[0].lane[l-lane] = (uint8_t)(narrow ? r->lane[l] : r->lane[l] & 1);
        return out;
    }
    if (s->op == MOP_SAMPLE) { /* whole registers */
        out.dimension = s->dimension;
        out.width = 4;
        if (s->shadow) { out.shadow = 1; out.width = 6; }
        out.dst.bank = s->web->bank;
        out.dst.index = s->web->index;
        out.dst.mask = 15;
        for (unsigned k = 0; k < 3; ++k) {
            const Read *r = s->in+k;
            memset(out.src[k].lane,LANE_NONE,4);
            if (!r->used) continue;
            out.src[k].bank = r->web->bank;
            out.src[k].index = (uint16_t)(web_origin(r->web,r->lane[0])+r->lane[0]);
            if (r->web->bank != web_bank(r->web,r->lane[0])) out.src[k].bank = (uint8_t)web_bank(r->web,r->lane[0]);
            for (unsigned l = 0; l < 4; ++l) if (r->lane[l] != LANE_NONE) out.src[k].lane[l] = (uint8_t)l;
        }
        return out;
    }
    int scalar = lane_count(s->mask) == 1 && (is_function(s->op) || s->op == MOP_MUL || s->op == MOP_ADD || s->op == MOP_MAD || s->op == MOP_FRACTION);
    if (s->web) {
        out.dst.bank = (uint8_t)web_bank(s->web,lowest(s->mask));
        out.dst.index = s->web->index;
        out.dst.mask = s->mask;
        if (s->web->half && s->web->bank != BANK_INTERNAL) {
            out.dst.index &= 0xfffeu;
            if (s->web->index & 1) { down = -2; out.dst.mask = (uint8_t)(s->mask<<2); }
        } else if (s->web->bank != BANK_INTERNAL) {
            /* Registers are named in pairs, scalars of a pair of instructions one by one. */
            int origin = web_origin(s->web,lowest(s->mask));
            unsigned word = (unsigned)(origin+(int)lowest(s->mask)), base = word & ~1u;
            if ((paired && s->op != MOP_MOVE) || s->op == MOP_OR || s->op == MOP_AND || s->op == MOP_EITHER) base = word;
            if (s->base) base = s->base-1u;
            down = (int)base-origin;
            out.dst.index = (uint16_t)base;
            out.dst.mask = (uint8_t)(down >= 0 ? s->mask>>down : s->mask<<-down);
        }
    }
    moves = s->op != MOP_DOT ? down : 0;
    if (s->op == MOP_AND || s->op == MOP_EITHER) { /* two words that hold conditions */
        out.op = s->op == MOP_AND ? MOP_AND : MOP_OR;
        out.to = out.from = FORMAT_U32;
        for (unsigned k = 0; k < 2; ++k) {
            const Read *r = s->in+k;
            out.src[k].bank = (uint8_t)web_bank(r->web,r->lane[0]);
            out.src[k].index = (uint16_t)(web_origin(r->web,r->lane[0])+r->lane[0]);
            memset(out.src[k].lane,LANE_NONE,4);
            out.src[k].lane[0] = LANE_X;
        }
        return out;
    }
    if (s->op == MOP_OR) { /* a copy of one register */
        unsigned l = lowest(s->mask);
        out.to = out.from = FORMAT_U32;
        if (s->web->half) { out.dst.index = (uint16_t)(s->web->index+l/2); out.dst.mask = 1; }
        if (!s->in[0].web) { /* a constant of the hardware */
            out.src[0].bank = BANK_CONSTANT;
            out.src[0].value[0] = s->in[0].value[0];
            memset(out.src[0].lane,LANE_NONE,4);
            out.src[0].lane[0] = LANE_X;
            out.src[1].bank = BANK_IMMEDIATE;
            return out;
        }
        out.src[0].bank = (uint8_t)web_bank(s->in[0].web,s->in[0].lane[l]);
        out.src[0].index = (uint16_t)(s->in[0].web->half ? s->in[0].web->index+s->in[0].lane[l]/2 : web_origin(s->in[0].web,s->in[0].lane[l])+s->in[0].lane[l]);
        memset(out.src[0].lane,LANE_NONE,4);
        out.src[0].lane[0] = LANE_X;
        out.src[1].bank = BANK_IMMEDIATE;
        return out;
    }
    if (scalar && paired && !(out.dst.bank == BANK_INTERNAL && lowest(s->mask))) moves = (int)lowest(s->mask); /* a vector form writes the other lanes of internal registers */
    for (unsigned k = 0; k < 3; ++k) {
        const Read *r = s->in+k;
        Source *x = out.src+k;
        memset(x->lane,LANE_NONE,4);
        if (!r->used) continue;
        x->negative = r->negative;
        x->absolute = r->absolute;
        for (int l = 0; l < 4; ++l) {
            int from = l+moves;
            if (from < 0 || from > 3) continue;
            x->lane[l] = r->lane[from];
            x->value[l] = r->value[from];
        }
        if (is_function(s->op) && x->lane[0] == LANE_NONE) for (unsigned l = 1; l < 4; ++l) if (x->lane[l] != LANE_NONE) {
            x->lane[0] = x->lane[l];
            x->value[0] = x->value[l];
            x->lane[l] = LANE_NONE;
            break;
        }
        int top = 3, dot = s->op == MOP_DOT && k == 0 && s->detail == 3;
        while (top > 0 && !(out.dst.mask>>top & 1)) --top;
        if (dot) top = 2;
        if (!r->web) {
            x->bank = r->immediate ? BANK_IMMEDIATE : BANK_CONSTANT;
            x->index = r->slot;
            for (int l = top+1; l < 4; ++l) x->lane[l] = r->filled ? r->behind[l-top-1] : LANE_NONE;
            continue;
        }
        x->bank = r->web->bank;
        x->index = r->web->index;
        int half = r->web->half && x->bank != BANK_INTERNAL;
        if (half) {
            for (unsigned l = 0; l < 4; ++l) if (x->lane[l] <= LANE_W) x->lane[l] = (uint8_t)(x->lane[l]+(x->index & 1 ? 2 : 0));
            x->index &= 0xfffeu;
        }
        if (s->to == FORMAT_F16 && s->op >= MOP_MUL && s->op <= MOP_MAX && !k && (s->web->half || half) && (!s->web->result || half) && out.dst.mask == (2u<<top)-1) {
            complete_half(s,x->lane,(unsigned)top+1);
            continue;
        }
        if (s->to == FORMAT_F16 && s->op >= MOP_MUL && s->op <= MOP_MAX && !k && half && s->web->result && top && out.dst.mask == 1u<<top && x->lane[top] <= LANE_W) {
            int plain = s->op != MOP_MUL && s->op != MOP_ADD;
            for (int l = 0; l < 4; ++l) x->lane[l] = l == top || (!plain && !r->negative) ? x->lane[top] : (uint8_t)(x->lane[top] & ~1u);
            continue;
        }
        if (s->to == FORMAT_F16 && (s->op == MOP_ADD || s->op == MOP_MUL) && !k && half && out.dst.mask == 6 && s->web->bank == BANK_INTERNAL && !r->negative && x->lane[1] <= LANE_W && x->lane[2] <= LANE_W) {
            unsigned first = s->term && s->term->paired && s->term->origin ? s->term->origin-1u : LANE_NONE; /* of the texel that gives the first lane */
            uint8_t a = x->lane[1], b = x->lane[2];
            x->lane[0] = first == LANE_W ? b : a; /* the lane in front repeats the next one */
            x->lane[3] = first == LANE_X ? LANE_0 : first == LANE_Z ? a : first != LANE_NONE || r->web->bank == BANK_SA ? b : LANE_X;
            continue;
        }
        if (half) continue;
        int open = (s->op >= MOP_MUL && s->op <= MOP_MAX && k == 0 && !(paired && scalar)) || (s->op == MOP_MAD && !paired) || dot;
        int aligned = !k && !paired && s->term && (s->term->aligned == 1 || s->term->aligned == 4 || (s->term->aligned == 3 && s->term->width == 3)); /* its other lanes are known */
        int rows = open && r->second && !dot && !aligned && x->lane[0] <= LANE_W && !(r->negative && s->term && s->term->widened == 3 && s->web && s->web->term && s->web->term->kind == TERM_JOIN);
        if (rows && (s->op == MOP_MIN || s->op == MOP_MAX)) rows = r->swapped;
        for (int l = 0; l <= top; ++l) rows = rows && x->lane[l] <= LANE_W;
        int single = s->term && s->term->kind == TERM_ONE && s->term->width == 1 && s->term->secondary && s->term->in[0].of->width == 1; /* a scalar with a sign */
        unsigned at = k || paired || aligned || single || r->natural || ((step->op < MOP_MUL || step->op > MOP_MAX) && step->op != MOP_FRACTION) || out.dst.bank == BANK_INTERNAL || !s->term ? 0 : s->term->added ? s->term->added : r->at;
        if (x->bank == BANK_INTERNAL && at && (at-1)%2 == (unsigned)top && x->lane[top] == LANE_X) {
            complete_lane(s,step->op,x->lane,(unsigned)top,at-1);
            continue;
        }
        if (x->bank == BANK_INTERNAL) {
            if ((s->op == MOP_MUL || s->op == MOP_ADD) && !paired && !k && (s->to == FORMAT_F16 || (!r->negative && out.dst.bank == BANK_INTERNAL)) && out.dst.mask == 8) memset(x->lane,x->lane[3],3);
            if ((s->op == MOP_MUL || s->op == MOP_ADD) && !paired && !k && s->to == FORMAT_F16 && out.dst.mask == 12 && (r->negative || !cg_find_order(x->lane,3))) x->lane[0] = x->lane[1] = x->lane[2];
            if (s->term && s->term->sparse == 4) for (int l = 1; l < top; ++l) x->lane[l] = (uint8_t)(s->term->replicated && !(x->lane[0] == LANE_X && x->lane[3] == LANE_1) ? x->lane[0] : l);
            if (rows) complete_row(x->lane,(unsigned)top+1);
            else if (open && r->natural > 2) for (int l = 0; l < 4; ++l) x->lane[l] = l == top ? x->lane[l] : (uint8_t)l;
            else if (open) for (int l = top+1; l < 4; ++l) x->lane[l] = dot && s->padded ? s->padded > 1 ? LANE_W : LANE_0 : r->behind[l-top-1];
            if (r->before == 2 && !paired && x->lane[0] == LANE_NONE && x->lane[top] == LANE_W) x->lane[0] = LANE_Z; /* the lane in front of it */
            if (is_last_lane(s,&out,paired,k)) complete_last(s,x->lane);
            continue;
        }
        unsigned low = 4, high = 0;
        for (unsigned l = 0; l < 4; ++l) if (x->lane[l] <= LANE_W) {
            if (x->lane[l] < low) low = x->lane[l];
            if (x->lane[l] > high) high = x->lane[l];
        }
        if ((r->web->twin[0] || (r->web->settled == 3 && r->web->parted)) && s->op == MOP_MOVE && !k && low < 2 && high > 1 && high <= LANE_W) { /* from two register pairs at once */
            out.op = MOP_PACK;
            out.src[1].bank = r->web->upper_bank;
            out.src[1].index = r->web->upper;
            memset(out.src[1].lane,LANE_NONE,4);
            return out;
        }
        if (low == 4) low = 0;
        int origin = web_origin(r->web,low);
        x->bank = (uint8_t)web_bank(r->web,low);
        unsigned word = (unsigned)(origin+(int)low), base = (paired && scalar && low == high) || (s->op == MOP_TEST && (s->from == FORMAT_S32 || s->from == FORMAT_U8)) ? word : word & ~1u;
        if (s->op == MOP_TEST && s->web && !k && s->mask != 1 && !(s->term && s->term->mask_lane == 1)) base = (unsigned)origin & ~1u; /* it reads a whole register */
        if (s->op == MOP_MAD && s->to == FORMAT_F32 && top == 1 && base >= 2 && x->lane[0] == LANE_W && x->lane[1] == LANE_Z && s->in[k ? 0 : 1].web && s->in[k ? 0 : 1].web->bank == BANK_INTERNAL) base -= 2; /* there is a swizzle wzwz, but none for yx */
        for (unsigned l = 0; l < 4; ++l) if (x->lane[l] <= LANE_W) x->lane[l] = (uint8_t)(x->lane[l]+origin-(int)base);
        for (int l = 0; l < top && open; ++l) if (!(out.dst.mask>>l & 1) && r->gap[l]) x->lane[l] = (uint8_t)(r->gap[l] <= LANE_W ? r->gap[l]+origin-(int)base : s->term && s->term->sparse ? r->gap[l] : LANE_0);
        if (!k && s->term && s->term->replicated && !(r->lane[0] == LANE_X && x->lane[3] == LANE_1)) x->lane[1] = x->lane[2] = x->lane[0];
        if (aligned && top == 1 && !(out.dst.mask & 1)) x->lane[0] = x->lane[1];
        if (rows) complete_row(x->lane,(unsigned)top+1);
        else if (open && r->natural) for (int l = r->natural > 2 ? 0 : top+1; l < 4; ++l) { if (l != top) x->lane[l] = (uint8_t)(r->natural == 2 ? LANE_X : l); }
        else if (open) for (int l = top+1; l < 4; ++l) {
            unsigned lane = dot && s->padded ? s->padded > 1 ? LANE_W : LANE_0 : r->behind[l-top-1];
            int moved = (int)lane+origin-(int)base;
            x->lane[l] = (uint8_t)(lane > LANE_W ? lane : lane < low || moved > LANE_W ? (unsigned)LANE_0 : (unsigned)moved);
        }
        if (s->op == MOP_PACK && s->term && s->term->loose && out.dst.mask == 12) x->lane[2] = LANE_X;
        x->index = (uint16_t)base;
        if (!k && !paired && open && s->op != MOP_MAD && s->web && s->web->term && s->web->term->beside_last && s->web->term->width == 2 && s->web->bank == BANK_SA && out.dst.mask == 2 && x->lane[1] <= LANE_Y) { /* beside the third lane of a color */
            x->lane[0] = (uint8_t)(x->lane[1]+2);
            x->lane[2] = x->lane[3] = x->lane[1];
            if (x->lane[1] == LANE_Y && !r->negative) x->lane[0] = x->lane[2] = x->lane[3] = LANE_0;
        }
        if (!k && !paired && open && s->op != MOP_MAD && s->web && out.dst.mask == 2 && x->lane[1] <= LANE_W && ((s->web->bank == BANK_SA && s->web->words == 1 && s->web->index & 1) || (r->web->placed && r->web->bank == BANK_SA && r->web->words == 1 && r->web->index & 1))) { /* a number in the second lane of a pair */
            if ((s->op == MOP_MUL || s->op == MOP_ADD) && !r->negative) memset(x->lane,x->lane[1],4);
            else for (unsigned l = 0; l < 4; ++l) x->lane[l] = (uint8_t)(l || x->lane[1] > LANE_Y ? x->lane[1] : x->lane[1]+2u);
        }
        if (s->joined && !(s->term && s->term->firm && s->term->width == 1) && !paired && !k && open && !single && s->op != MOP_MAD && out.dst.mask == 2) complete_joined(s,x->lane);
        if (s->term && (s->term->sampled || (s->term->kind == TERM_ONE && s->web && !s->web->half && s->web->coordinate)) && !paired && !k && s->op >= MOP_MUL && s->op <= MOP_MAX && (out.dst.mask == 1 || out.dst.mask == 2)) complete_sampled(s,x->lane,(unsigned)top);
        if (r->lowest && out.dst.mask == 2 && !paired && open) memset(x->lane,x->lane[top],4); /* the lane that it reads is repeated */
        if (r->before == 3 && !paired && x->lane[0] == LANE_NONE) x->lane[0] = x->lane[top];
        if (r->before && !paired && x->lane[0] == LANE_NONE && r->natural < 3) x->lane[0] = x->lane[top] != LANE_Y ? LANE_Z : low == LANE_X && origin == (int)base+1 ? LANE_W : LANE_0; /* lane z of the variable */
        if (at && (at-1)%2 == (unsigned)top) complete_lane(s,step->op,x->lane,(unsigned)top,s->term->added && (step->op == MOP_MUL || step->op == MOP_ADD) && !r->negative ? 0 : at-1);
        if (s->op >= MOP_MUL && s->op <= MOP_MAX && s->op != MOP_FRACTION && !paired && !k && out.dst.bank == BANK_INTERNAL && out.dst.mask == 8) { /* the last lane of a color */
            memset(x->lane,x->lane[3],3);
            if ((r->negative || s->op == MOP_MIN || s->op == MOP_MAX)) for (unsigned l = 1; l < 3; ++l) { /* the lanes behind the first one of a variable */
                unsigned to = x->lane[3]+l;
                x->lane[l] = (uint8_t)(low == LANE_X && to <= LANE_W ? to : (unsigned)LANE_0);
            }
        }
    }
    if (s->op == MOP_ADD && !paired && s->term && s->term->width == 1 && s->to == FORMAT_F32 && s->in[0].web && s->in[0].negative && s->in[0].web->bank == BANK_PA && s->in[0].web->term && s->in[0].web->term->kind == TERM_QUERY) {
        unsigned top = lowest(out.dst.mask), lane = s->in[0].lane[lowest(s->mask)]; /* a lane of a texel behind the first one is repeated */
        if (out.dst.mask == 1u<<top && lane != LANE_X && lane <= LANE_W) memset(out.src[0].lane,out.src[0].lane[top],4);
    }
    if (s->op == MOP_PACK && !s->kept && !s->twin && s->in[1].used && s->term && s->term->exchanged) { /* the first lane comes from the second source */
        Source x = out.src[0];
        out.src[0] = out.src[1];
        out.src[1] = x;
    }
    if (s->op == MOP_PACK && !s->kept && !s->twin && s->in[1].used) for (unsigned l = 0; l < 4; ++l) if (out.src[1].lane[l] != LANE_NONE) out.src[0].lane[l] = (uint8_t)(out.src[1].lane[l]+2);
    if (s->twin == 2) { /* the first lane comes from the second source */
        unsigned first = out.dst.mask>>3 ? 2 : 0;
        Source x = out.src[0];
        out.src[0] = out.src[1];
        out.src[1] = x;
        out.src[0].lane[first] = (uint8_t)(out.src[1].lane[first]+2);
    } else if (s->twin) {
        unsigned second = out.dst.mask>>3 ? 3 : 1;
        out.src[0].lane[second] = (uint8_t)(out.src[1].lane[second]+2);
    }
    if (s->op == MOP_PACK && s->kept) { /* two lanes of their own, the second one from the second source */
        out.src[1] = out.src[0];
        out.src[0].lane[1] = (uint8_t)(out.src[0].lane[1]+2);
    }
    return out;
}
