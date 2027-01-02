#include "terms.h"
#include <string.h>

/* The graph of lanes becomes vector operations. */

static const uint32_t selector_bits[] = {0,0x3f800000u,0x40000000u,0x3f000000u};

static Term *add_term(Program *p, TermKind kind, unsigned base, unsigned width) {
    Term *t = NEW(p->cg,Term);
    t->kind = (uint8_t)kind;
    t->base = (uint8_t)base;
    t->width = (uint8_t)width;
    t->live = (uint8_t)((1u<<width)-1);
    *PUSH(p->cg,p->terms) = t;
    return t;
}

static int same_use(const Use *a, const Use *b, unsigned lanes) {
    return a->of == b->of && a->negative == b->negative && a->absolute == b->absolute && !memcmp(a->lane,b->lane,lanes);
}

int term_same_block(const Program *p, uint32_t a, uint32_t b) {
    const Graph *g = p->graph;
    return g->blocks.count < 2 || a >= g->nodes.count || b >= g->nodes.count || g->nodes.items[a].block == g->nodes.items[b].block;
}
/* Where the blocks of the selection at place begin. */
uint32_t term_opens(const Program *p, uint32_t place) {
    for (uint32_t i = 0; i < p->cuts.count; ++i) if (p->cuts.items[i].place == place) return p->cuts.items[i].opens;
    return place;
}
int term_stays(const Program *p, uint32_t place) {
    for (uint32_t i = 0; i < p->cuts.count; ++i) if (p->cuts.items[i].wide && place && place < p->cuts.items[i].opens) return 1;
    return 0;
}
int term_is_early(const Program *p, const Term *leaf, unsigned lane) {
    for (uint32_t i = 0; i < p->early_reads.count; ++i) if (p->early_reads.items[i].leaf == leaf && (lane > LANE_W || p->early_reads.items[i].lane == lane)) return 1;
    return 0;
}
int term_is_cut(const Program *p, uint32_t a, uint32_t b) {
    for (uint32_t i = 0; i < p->cuts.count; ++i) if (a < p->cuts.items[i].place && p->cuts.items[i].place < b) return 1;
    return 0;
}
Term *term_test(Program *p, TermKind kind, unsigned base, unsigned width, const Use *in, unsigned count, uint32_t place, Part part) {
    Term model = {0};
    model.kind = (uint8_t)kind;
    model.width = (uint8_t)width;
    model.lanes = kind == TERM_DOT ? (uint8_t)width : 0;
    unsigned lanes = kind == TERM_DOT ? width : term_reads(&model);
    if (kind == TERM_DOT) width = 1;
    for (uint32_t i = p->terms.count; i-- > 0;) {
        Term *t = p->terms.items[i];
        if (t->kind != kind || t->base != base || t->width != width || t->count != count || t->lanes != model.lanes || t->when != part.when || t->flags != part.flags || t->flag != part.flag) continue;
        unsigned k = 0;
        while (k < count && same_use(t->in+k,in+k,lanes)) ++k;
        if (k == count) return t;
    }
    Term *t = add_term(p,kind,base,width);
    t->count = (uint8_t)count;
    t->lanes = model.lanes;
    t->place = place;
    t->when = part.when;
    t->flag = part.flag;
    t->flags = part.flags;
    memcpy(t->in,in,count*sizeof *in);
    return t;
}
Term *term_make(Program *p, TermKind kind, unsigned base, unsigned width, const Use *in, unsigned count, uint32_t place) { return term_test(p,kind,base,width,in,count,place,(Part){WHEN_ALWAYS,0,NULL}); }

Term *term_signs(Program *p, unsigned width, unsigned mask, uint32_t place) {
    for (uint32_t i = p->terms.count; i-- > 0;) {
        Term *t = p->terms.items[i];
        if (t->kind == TERM_COPY && t->flips == mask && t->width == width) return t;
    }
    Ref one = term_literal(p,BASE_FLOAT,0x3f800000u), lane[4] = {one,one,one,one};
    Term *t = add_term(p,TERM_COPY,BASE_FLOAT,width);
    t->count = 1;
    t->place = place;
    t->in[0] = term_use(p,lane,width);
    t->flips = (uint8_t)mask;
    if (width < 3) t->stored = t->split = 1;
    t->moves = 1;
    return t;
}

Term *term_sample(Program *p, const Term *like, const Use *in, unsigned count) {
    for (uint32_t i = p->terms.count; i-- > 0;) {
        Term *t = p->terms.items[i];
        if (t->kind != TERM_SAMPLE || t->part != like->part || t->leaf != like->leaf || t->lookup != like->lookup || t->shadowed != like->shadowed || t->lanes != like->lanes || t->base != like->base || t->count != count) continue;
        unsigned k = 0;
        while (k < count && same_use(t->in+k,in+k,like->lanes)) ++k;
        if (k == count) return t;
    }
    Term *t = add_term(p,TERM_SAMPLE,like->base,4);
    t->leaf = like->leaf;
    t->lookup = like->lookup;
    t->shadowed = like->shadowed;
    t->lanes = like->lanes;
    t->place = like->place;
    t->part = like->part;
    t->steep = like->steep;
    t->picked = like->picked;
    t->count = (uint8_t)count;
    t->stored = 1;
    memcpy(t->in,in,count*sizeof *in);
    return t;
}

Term *term_constants(Program *p, unsigned base, const uint32_t *bits, unsigned width) {
    for (uint32_t i = 0; i < p->terms.count; ++i) {
        Term *t = p->terms.items[i];
        if (t->kind == TERM_LITERAL && t->base == base && t->width == width && !memcmp(t->bits,bits,width*sizeof *bits)) return t;
    }
    Term *t = add_term(p,TERM_LITERAL,base,width);
    memcpy(t->bits,bits,width*sizeof *bits);
    return t;
}

Ref term_literal(Program *p, unsigned base, uint32_t bits) { return (Ref){term_constants(p,base,&bits,1),0,0,0,0,0}; }

static uint32_t modified(uint32_t bits, int negative, int absolute) {
    if (absolute) bits &= 0x7fffffffu;
    return negative ? bits ^ 0x80000000u : bits;
}

int term_constant(const Use *u, unsigned k, uint32_t *bits) {
    if (u->lane[k] >= LANE_0) *bits = selector_bits[u->lane[k]-LANE_0];
    else if (u->of->kind == TERM_LITERAL) *bits = u->of->bits[u->lane[k]];
    else return 0;
    *bits = modified(*bits,u->negative,u->absolute);
    return 1;
}

int term_is_uniform(const Term *t) {
    if (t->kind == TERM_UNIFORM || t->kind == TERM_LITERAL) return 1;
    if (term_is_leaf(t)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (!term_is_uniform(t->in[k].of)) return 0;
    return 1;
}
int term_is_spread(const Term *t, unsigned k) {
    const Use *u = t->in+k;
    if (term_is_choice(t) && !k) return 0;
    return u->of->width == 1 && term_is_pair(u->of) && !u->of->narrow && !u->of->single && !u->absolute && (!u->negative || t->kind == TERM_ADD) && term_is_uniform(u->of);
}

Ref term_ref(Program *p, const Use *u, unsigned k) {
    uint32_t bits;
    if (term_constant(u,k,&bits)) {
        int with = u->negative && u->of->kind != TERM_LITERAL && !p->cg->fragment; /* it keeps the sign it has with the other lanes */
        Ref r = term_literal(p,u->of->base,with ? bits^0x80000000u : bits);
        r.negative = (uint8_t)with;
        return r;
    }
    if (u->of->kind == TERM_JOIN) {
        Ref r = term_ref(p,u->of->in+u->lane[k],0);
        if (u->absolute) { r.absolute = 1; r.negative = 0; }
        r.negative ^= u->negative;
        if (r.of->kind == TERM_LITERAL) return term_literal(p,r.of->base,modified(r.of->bits[r.lane],r.negative,r.absolute));
        return r;
    }
    return (Ref){u->of,u->lane[k],u->negative,u->absolute,0,0};
}

int cg_constant_lane(uint32_t bits) {
    for (unsigned i = 0; i < 4; ++i) if (bits == selector_bits[i]) return (int)(LANE_0+i);
    return -1;
}

/* Whether a product leaves some lanes of a vector as they are, which has a factor of one for them. */
int term_keeps_lanes(const Term *t) {
    int one = 0;
    for (unsigned k = 0; k < 2; ++k) for (unsigned l = 0; l < t->width; ++l) {
        const Use *u = t->in+k;
        uint32_t bits = 0;
        one |= u->lane[l] == LANE_1 || (u->of->kind == TERM_JOIN && u->lane[l] <= LANE_W && term_constant(u->of->in+u->lane[l],0,&bits) && bits == 0x3f800000u);
    }
    return one;
}
Use term_use(Program *p, const Ref *lanes, unsigned count) {
    Use u = {0};
    const Ref *first = NULL;
    unsigned constants = 0, signs = 0;
    int same = 1, selectors = 1, selected = 1, torn = 3, negative = 0;
    for (unsigned i = 0; i < count && !negative; ++i) negative = lanes[i].of->kind != TERM_LITERAL && lanes[i].negative;
#define VALUE(r) modified((r)->of->bits[(r)->lane],(r)->negative,(r)->absolute)
#define UNSIGNED(r) ((r)->of->bits[(r)->lane]<<1 ? (r)->of->bits[(r)->lane] : 0) /* the constant without the sign of the operand */
    for (unsigned i = 0; i < count; ++i) {
        const Ref *r = lanes+i;
        selected = selected && r->selected;
        if (r->torn < torn) torn = r->torn;
        if (r->of->kind == TERM_LITERAL && !r->of->pooled) {
            /* The sign of the operand also applies to constants, so they are negated with it or zeros. */
            int with = negative && (r->negative || !(VALUE(r)<<1));
            ++constants;
            signs += (unsigned)with;
            selectors = selectors && cg_constant_lane(with ? UNSIGNED(r) : VALUE(r)) >= 0;
        } else if (!first) first = r;
        else same = same && r->of == first->of && r->negative == first->negative && r->absolute == first->absolute;
    }
    if (first && same && selectors && (!constants || !first->negative || signs == constants)) {
        u.of = first->of;
        u.negative = first->negative;
        u.absolute = first->absolute;
        u.selected = (uint8_t)selected;
        u.torn = torn == 3 && !constants ? 0 : (uint8_t)torn;
        for (unsigned i = 0; i < count; ++i)
            u.lane[i] = lanes[i].of->kind != TERM_LITERAL || lanes[i].of->pooled ? lanes[i].lane : (uint8_t)cg_constant_lane(negative ? UNSIGNED(lanes+i) : VALUE(lanes+i));
    } else if (!first) {
        uint32_t bits[4];
        unsigned n = 0;
        for (unsigned i = 0; i < count; ++i) {
            unsigned k = 0;
            while (k < n && bits[k] != VALUE(lanes+i)) ++k;
            if (k == n) bits[n++] = VALUE(lanes+i);
            u.lane[i] = (uint8_t)k;
        }
        u.of = term_constants(p,lanes[0].of->base,bits,n);
    } else {
        Use in[4] = {{0}};
        uint32_t place = 0;
        for (unsigned i = 0; i < count; ++i) {
            in[i] = (Use){lanes[i].of,{lanes[i].lane,0,0,0},lanes[i].negative,lanes[i].absolute,0,0,0,0,0,0,0};
            if (lanes[i].of->kind == TERM_LITERAL && (lanes[i].negative || lanes[i].absolute)) in[i] = (Use){term_literal(p,lanes[i].of->base,VALUE(lanes+i)).of,{0,0,0,0},0,0,0,0,0,0,0,0,0};
            if (lanes[i].of->place > place) place = lanes[i].of->place;
        }
        int turned = p->cg->fragment; /* the reader has a sign that all lanes share */
        for (unsigned i = 0; i < count && turned; ++i) turned = in[i].of->kind == TERM_LITERAL ? in[i].of->bits[in[i].lane[0]]>>31 != 0 : in[i].negative && !in[i].absolute;
        for (unsigned i = 0; i < count && turned; ++i) {
            if (in[i].of->kind == TERM_LITERAL) in[i] = (Use){term_literal(p,in[i].of->base,in[i].of->bits[in[i].lane[0]]^0x80000000u).of,{0,0,0,0},0,0,0,0,0,0,0,0,0};
            else in[i].negative = 0;
        }
        u.negative = (uint8_t)turned;
        u.of = term_make(p,TERM_JOIN,first->of->base,count,in,count,place);
        for (unsigned i = 0; i < count; ++i) u.lane[i] = (uint8_t)i;
        u.torn = torn >= 2 ? (uint8_t)torn : 0;
    }
    for (unsigned i = count; i < 4; ++i) u.lane[i] = 0;
#undef VALUE
#undef UNSIGNED
    return u;
}

Use term_pick(const Use *u, const uint8_t *lanes, unsigned count) {
    Use out = *u;
    for (unsigned i = 0; i < 4; ++i) out.lane[i] = i < count ? u->lane[lanes[i]] : 0;
    return out;
}

/* The one value in all lanes. */
static int splat(const Ref *lanes, unsigned width, uint32_t *bits) {
    for (unsigned i = 0; i < width; ++i) {
        if (lanes[i].of->kind != TERM_LITERAL || lanes[i].of->bits[lanes[i].lane] != lanes[0].of->bits[lanes[0].lane]) return 0;
    }
    *bits = lanes[0].of->bits[lanes[0].lane];
    return 1;
}

static void fill(Program *p, unsigned base, uint32_t bits, unsigned width, Ref *out) {
    for (unsigned i = 0; i < width; ++i) out[i] = term_literal(p,base,bits);
}

static void term_lanes(Term *t, Ref *out) { for (unsigned i = 0; i < t->width; ++i) out[i] = (Ref){t,(uint8_t)i,0,0,0,0}; }

static int is_zero(const Ref *r) { return r->of->kind == TERM_LITERAL && !(r->of->bits[r->lane]<<1); }
static void operation(Program *p, TermKind kind, unsigned base, unsigned width, const Ref *a, const Ref *b, uint32_t place, Ref *out) {
    const Ref *x[2] = {a,b};
    uint32_t bits[2] = {0,0};
    int known[2] = {splat(a,width,bits),splat(b,width,bits+1)};
    for (unsigned k = 0; k < 2; ++k) {
        if (!known[1-k]) continue;
        uint32_t c = bits[1-k];
        if ((kind == TERM_MUL && c == 0x3f800000u) || (kind == TERM_ADD && !(c & 0x7fffffffu))) {
            memcpy(out,x[k],width*sizeof *out);
            return;
        }
        if (kind == TERM_MUL && !(c & 0x7fffffffu)) {
            fill(p,base,0,width,out);
            return;
        }
    }
    Use in[2] = {term_use(p,x[0],width),term_use(p,x[1],width)};
    term_lanes(term_make(p,kind,base,width,in,2,place),out);
}

static const Ref *node_lanes(Program *p, uint32_t index);

static void operand_lanes(Program *p, const Operand *in, unsigned count, Ref *out) {
    int signs = !p->cg->fragment, others = 0; /* constants keep a sign that all lanes have */
    for (unsigned i = 0; i < count; ++i) {
        int known = cg_node(p->graph,in->lane[i])->op == OP_CONSTANT;
        signs = signs && (known || in->lane[i].negative);
        others += !known;
    }
    signs = signs && others;
    for (unsigned i = 0; i < count; ++i) {
        Lane l = in->lane[i];
        const Node *n = cg_node(p->graph,l);
        if (n->op == OP_UNIFORM) {
            const Uniform *u = p->graph->uniforms.items+n->value;
            const Type *t = u->type;
            while (t->base == BASE_ARRAY) t = t->element;
            if (t->base == BASE_STRUCT) cg_fail(p->cg,n->at,"uniform structs are not supported");
            unsigned columns = t->columns ? t->columns : 1;
            uint32_t row = l.lane/columns;
            Term *term = NULL;
            for (uint32_t k = 0; k < p->terms.count && !term; ++k) {
                Term *x = p->terms.items[k];
                if (x->kind == TERM_UNIFORM && x->leaf == n->value && x->row == row) term = x;
            }
            if (!term) {
                term = add_term(p,TERM_UNIFORM,t->base,columns);
                term->leaf = (uint16_t)n->value;
                term->row = row;
            }
            out[i] = (Ref){term,(uint8_t)(l.lane%columns),0,0,0,0};
        } else out[i] = node_lanes(p,l.node)[l.lane];
        if (l.absolute) { out[i].absolute = 1; out[i].negative = 0; }
        out[i].negative ^= (uint8_t)l.negative;
        out[i].selected = (uint8_t)l.selected;
        if (out[i].torn < 2) out[i].torn = (uint8_t)l.torn;
        if (out[i].of->kind == TERM_LITERAL && !(signs && l.negative && !l.absolute))
            out[i] = term_literal(p,out[i].of->base,modified(out[i].of->bits[out[i].lane],out[i].negative,out[i].absolute));
    }
}

/* Whether the exit can be reached from block b without passing block to, or block to itself when there is no such block. */
static int leads(const Graph *g, uint16_t from, uint16_t avoided, uint16_t to, uint8_t *seen) {
    if (from == avoided || seen[from]) return 0;
    if (from == to) return 1;
    seen[from] = 1;
    const Block *b = g->blocks.items+from;
    if (b->to[0] == NO_BLOCK && b->to[1] == NO_BLOCK) return to == NO_BLOCK;
    for (unsigned k = 0; k < 2; ++k) if (b->to[k] != NO_BLOCK && leads(g,b->to[k],avoided,to,seen)) return 1;
    return 0;
}
/* Whether a condition decides about the node: 1 when all of them are uniform, 2 for others, 0 without one. */
static unsigned chosen(const Program *p, const Node *n) {
    const Graph *g = p->graph;
    unsigned most = n->chosen;
    for (uint32_t i = 0; i < g->blocks.count && most < 2; ++i) {
        const Block *b = g->blocks.items+i;
        if (b->to[1] == NO_BLOCK || i == n->block) continue;
        uint8_t *seen = cg_alloc(p->cg,2*(size_t)g->blocks.count);
        if (!leads(g,(uint16_t)i,NO_BLOCK,n->block,seen) || !leads(g,(uint16_t)i,n->block,NO_BLOCK,seen+g->blocks.count)) continue;
        most = cg_is_steady(g,b->condition,16) && most < 2 ? 1 : 2;
    }
    return most;
}
/* The first lookup of the same texel that has been made when n is reached. */
static const Node *first_lookup(const Program *p, const Node *n) {
    const Graph *g = p->graph;
    for (const Node *m = g->nodes.items; m < n; ++m) {
        int same = m->op == OP_TEXTURE && m->value == n->value && m->detail == n->detail && m->base == n->base && m->width == n->width && m->count == n->count && m->stride == n->stride && cg_surrounds(g,m->arm,n->arm);
        for (unsigned k = 0; k < n->count && same; ++k) for (unsigned l = 0; l < (k ? 1u : n->stride < 4 ? n->stride : 4u); ++l) same = same && cg_same(m->in[k].lane[l],n->in[k].lane[l]);
        if (same) return m;
    }
    return n;
}
/* The iterator reads the texture when the coordinate is a plain input. */
static int is_iterated(const Program *p, const Node *n) {
    const Lane *l = n->in->lane;
    const Node *input = cg_node(p->graph,*l);
    unsigned need = p->graph->uniforms.items[n->value].type->base == BASE_SAMPLERCUBE ? 3 : 2;
    static const uint8_t projected[] = {0,1,3};
    if (!p->cg->fragment) return 0; /* there is none */
    if (n->detail != TEXTURE_PLAIN && n->detail != TEXTURE_PROJECTED) return 0;
    if (n->detail == TEXTURE_PLAIN && p->cg->fragment && chosen(p,first_lookup(p,n))) return 0; /* the program reads it only when it needs it */
    for (const Node *x = p->graph->nodes.items; x < n; ++x) if (x->op == OP_KILL) return 0; /* only surviving fragments read it */
    if (n->detail == TEXTURE_PROJECTED && (n->stride != 3 || need != 2)) return 0;
    if (input->op != OP_INPUT || !cg_is_coordinate(p->graph->inputs.items[input->value].semantic)) return 0;
    for (unsigned i = 0; i < need; ++i) if (l[i].node != l->node || l[i].negative || l[i].absolute || l[i].lane != i) return 0;
    if (n->detail == TEXTURE_PROJECTED) return n->in[1].lane[0].node == l->node && !n->in[1].lane[0].negative && !n->in[1].lane[0].absolute && n->in[1].lane[0].lane == projected[2];
    return n->stride == need;
}
Term *term_iterated(Program *p, const Term *like, const Use *in) {
    const Term *x = in->of;
    if (like->part || like->shadowed || like->lookup != TEXTURE_PLAIN || x->kind != TERM_INPUT || in->negative || in->absolute || !cg_is_coordinate(p->graph->inputs.items[x->leaf].semantic)) return NULL;
    for (unsigned l = 0; l < like->lanes; ++l) if (in->lane[l] != l) return NULL;
    for (uint32_t i = 0; i < like->place && i < p->graph->nodes.count; ++i) if (p->graph->nodes.items[i].op == OP_KILL) return NULL;
    for (uint32_t i = 0; i < p->queries.count; ++i) {
        const Query *q = p->queries.items+i;
        if (q->sampler == like->leaf && q->input == x->leaf && q->lookup == TEXTURE_PLAIN) return q->term->base == like->base ? q->term : NULL;
    }
    Term *t = add_term(p,TERM_QUERY,like->base,4);
    t->leaf = (uint16_t)p->queries.count;
    t->place = like->place;
    *PUSH(p->cg,p->queries) = (Query){like->leaf,x->leaf,TEXTURE_PLAIN,4,t,0,0,0,0};
    return t;
}
static Term *query(Program *p, const Node *n, uint32_t index) {
    uint16_t input = (uint16_t)cg_node(p->graph,n->in->lane[0])->value;
    for (uint32_t i = 0; i < p->queries.count; ++i) {
        const Query *q = p->queries.items+i;
        if (q->sampler != n->value || q->input != input || q->lookup != n->detail) continue;
        if (p->reads[index] & READ_FLOAT) q->term->base = BASE_FLOAT;
        return q->term;
    }
    Term *t = add_term(p,TERM_QUERY,p->reads[index] & READ_FLOAT ? BASE_FLOAT : n->base,n->width);
    t->retyped = n->base == BASE_HALF && p->reads[index] == (READ_FLOAT|READ_HERE);
    t->leaf = (uint16_t)p->queries.count;
    t->place = index;
    *PUSH(p->cg,p->queries) = (Query){(uint16_t)n->value,input,n->detail,n->width,t,0,0,0,0};
    return t;
}

/* Compares the texels around a place with a number. The lookup writes their weights behind them. */
static void shadow(Program *p, const Node *n, uint32_t index, Ref *out) {
    Term like = {0}, *texels, *weights;
    Ref a[4], z[4];
    Use in[3], coordinate;
    if (!p->cg->fragment || n->stride != 3) cg_fail(p->cg,n->at,"this lookup is not supported");
    const Node *first = first_lookup(p,n);
    unsigned way = chosen(p,first);
    if (way) like.part = (uint32_t)first->block<<16 | (first->arm+1u);
    like.steep = way > 1;
    like.leaf = (uint16_t)n->value;
    like.lookup = TEXTURE_PLAIN;
    like.shadowed = 1;
    like.lanes = 2;
    like.base = BASE_FLOAT;
    like.place = index;
    operand_lanes(p,n->in,3,a);
    coordinate = term_use(p,a,2);
    for (unsigned l = 0; l < 4; ++l) z[l] = a[2];
    in[2] = term_use(p,z,4);
    if (coordinate.of->base != BASE_FLOAT || in[2].of->base != BASE_FLOAT || in[2].negative || in[2].absolute) cg_fail(p->cg,n->at,"this lookup is not supported");
    texels = term_sample(p,&like,&coordinate,1);
    weights = add_term(p,TERM_QUERY,BASE_HALF,4);
    weights->around = texels;
    weights->place = index;
    memset(in,0,2*sizeof *in);
    in[0].of = texels;
    in[1].of = weights;
    for (unsigned l = 0; l < 4; ++l) in[0].lane[l] = in[1].lane[l] = (uint8_t)l;
    term_lanes(term_make(p,TERM_SHADOW,BASE_HALF,1,in,3,index),out);
}

/* The program reads the texture. A projected coordinate is divided first. */
static void sample(Program *p, const Node *n, uint32_t index, Ref *out) {
    Term like = {0};
    Use in[2];
    Ref a[4], b[4];
    if (n->detail == TEXTURE_SHADOW) { shadow(p,n,index,out); return; }
    unsigned cube = p->graph->uniforms.items[n->value].type->base == BASE_SAMPLERCUBE, need = cube ? 3 : 2;
    int packed = n->detail == TEXTURE_BIAS || n->detail == TEXTURE_LEVEL;
    int divided = n->detail == TEXTURE_PROJECTED && !cube && (n->stride == 3 || n->stride == 4);
    int level = !p->cg->fragment && n->detail == TEXTURE_PLAIN && n->stride == need; /* there are no derivatives */
    if ((!p->cg->fragment && !level && n->detail != TEXTURE_LEVEL) || (p->graph->uniforms.items[n->value].type->base != BASE_SAMPLER2D && !cube) ||
        !(divided || (packed ? n->stride == 4 : n->detail == TEXTURE_PLAIN && n->stride == need))) cg_fail(p->cg,n->at,"this lookup is not supported");
    like.leaf = (uint16_t)n->value;
    like.lookup = divided ? TEXTURE_PLAIN : level ? TEXTURE_LEVEL : n->detail;
    like.lanes = (uint8_t)need;
    like.base = p->reads[index] & READ_FLOAT ? BASE_FLOAT : n->base;
    like.place = index;
    const Node *first = first_lookup(p,n);
    unsigned way = chosen(p,first);
    if (way) like.part = (uint32_t)first->block<<16 | (first->arm+1u);
    like.steep = way > 1;
    for (uint32_t i = 0; i < p->graph->picks.count; ++i) if (p->graph->picks.items[i].node == index) like.picked |= (uint8_t)(1u<<p->graph->picks.items[i].lane);
    if (way > 1 && (n->detail != TEXTURE_PLAIN || cube)) cg_fail(p->cg,n->at,"this lookup is not supported behind such a condition");
    operand_lanes(p,n->in,need,a);
    in[0] = term_use(p,a,need);
    if (divided) {
        operand_lanes(p,n->in+1,1,b);
        Use q = term_use(p,b,1);
        if (q.of->base != BASE_FLOAT || in[0].of->base != BASE_FLOAT) cg_fail(p->cg,n->at,"only float coordinates are supported");
        Ref one = {term_make(p,TERM_RCP,BASE_FLOAT,1,&q,1,index),0,0,0,0,0}, both[2] = {one,one};
        Use factors[2] = {in[0],term_use(p,both,2)};
        term_lanes(term_make(p,TERM_MUL,BASE_FLOAT,2,factors,2,index),a);
        in[0] = term_use(p,a,2);
    }
    if (packed) {
        operand_lanes(p,n->in+1,1,b);
        for (unsigned l = 1; l < need; ++l) b[l] = b[0];
        in[1] = term_use(p,b,need);
    }
    if (level) { /* the first one */
        for (unsigned l = 0; l < need; ++l) b[l] = term_literal(p,BASE_FLOAT,0);
        in[1] = term_use(p,b,need);
        packed = 1;
    }
    for (unsigned k = 0; k < 1u+(unsigned)packed; ++k) if (in[k].of->base != BASE_FLOAT && (packed || !p->cg->fragment || in[k].of->base != BASE_HALF)) cg_fail(p->cg,n->at,"only float coordinates are supported");
    term_lanes(term_sample(p,&like,in,1u+(unsigned)packed),out);
}

/* An operation on vectors only makes the first lane of a variable available. */
static int knows(const Term *t, unsigned lane, int single, const Ref *x, int below, unsigned *budget) {
    if (t == x->of || (t->kind == TERM_QUERY && x->of->kind == TERM_QUERY && t->web && t->web == x->of->web)) return single ? lane == x->lane || (below && term_is_leaf(t) && lane > x->lane) : !x->lane;
    if (term_is_leaf(t) || !*budget) return 0;
    --*budget;
    for (unsigned k = 0; k < t->count; ++k) if (knows(t->in[k].of,t->in[k].lane[lane < 4 && t->width > 1 ? lane : 0],term_reads(t) == 1,x,below,budget)) return 1;
    return 0;
}
int term_knows(const Term *t, unsigned lane, const Ref *x, int below) {
    unsigned budget = 256;
    return knows(t,lane,1,x,below,&budget);
}
/* Whether a difference of the sides decides without a register of its own for the value. */
static int is_near(const Ref *x, const Ref *side) {
    if (x->negative || x->absolute) return 0;
    return (x->of->kind == TERM_QUERY && !x->lane) || term_knows(side[0].of,side[0].lane,x,1) || term_knows(side[1].of,side[1].lane,x,1);
}
/* Whether an operation before the selection n has read a lane. One on vectors only makes the first lane available. */
static int is_read_before(const Program *p, const Node *n, uint32_t index, Lane l) {
    const Graph *g = p->graph;
    unsigned op = cg_node(g,l)->op;
    if (l.negative || l.absolute) return 0;
    if (op != OP_INPUT && op != OP_UNIFORM && op != OP_TEXTURE) return 0;
    for (uint32_t i = 0; i < g->looks.count && !(l.lane%4); ++i) {
        const Look *x = g->looks.items+i;
        if (x->at <= n->in[0].lane[0].node && x->block == n->block && x->lane.node == l.node && x->lane.lane/4 == l.lane/4) return 1;
    }
    for (uint32_t i = 0; i < index; ++i) {
        const Node *x = g->nodes.items+i;
        if (!p->reads[i] || x->block != n->block || x->op == OP_SELECT || x->op == OP_PHI || x->op == OP_CONVERT || (x->op == OP_TEXTURE && is_iterated(p,x))) continue;
        unsigned width = x->op == OP_DOT ? x->value : x->op == OP_TEXTURE ? 1 : x->width;
        for (unsigned k = 0; k < x->count; ++k) {
            const Lane *in = x->in[k].lane;
            int even = 1, found = 0;
            for (unsigned m = 0; m < width && m < 4; ++m) {
                even = even && in[m].node == in[0].node && in[m].lane == in[0].lane;
                found = found || (in[m].node == l.node && in[m].lane/4 == l.lane/4);
            }
            if (found && (!(l.lane%4) || (even && in[0].lane == l.lane))) return 1;
        }
    }
    return 0;
}
static int is_same(const Ref *a, const Ref *b) { return a->of == b->of && a->lane == b->lane && a->negative == b->negative && a->absolute == b->absolute; }
/* Selects by the sign of a difference, as long as every lane has its own condition or both values are constants. */
static int is_computed(const Ref *r) { return !term_is_leaf(r->of) && r->of->kind != TERM_ONE && r->of->kind != TERM_COPY; }
/* The same computation, which the source may repeat. */
static int is_repeated(const Term *a, const Term *b) {
    if (a == b) return 1;
    if (a->kind != b->kind || a->width != b->width || a->count != b->count || a->base != b->base || term_is_leaf(a) || a->leaf != b->leaf || a->lookup != b->lookup) return 0;
    for (unsigned k = 0; k < a->count; ++k) {
        if (a->in[k].negative != b->in[k].negative || a->in[k].absolute != b->in[k].absolute || memcmp(a->in[k].lane,b->in[k].lane,4)) return 0;
        int met = a->in[k].of == b->in[k].of;
        for (unsigned j = 0; j < k; ++j) met = met || (a->in[j].of == a->in[k].of && b->in[j].of == b->in[k].of);
        if (!met && !is_repeated(a->in[k].of,b->in[k].of)) return 0;
    }
    return 1;
}
static int finds_repeated(const Term *a, Term *b, const Term *of, uint32_t walk) {
    if (b->visit.of == of && b->visit.walk == walk) return 0;
    b->visit.of = of;
    b->visit.walk = walk;
    if (is_repeated(a,b)) return 1;
    for (unsigned k = 0; k < b->count && !term_is_leaf(b); ++k) if (finds_repeated(a,b->in[k].of,of,walk)) return 1;
    return 0;
}
static int is_repeated_in(const Term *a, Term *b) { return finds_repeated(a,b,b,++b->walks); }
/* Operations of the source behind a place, up to two, apart from those of the condition. */
static unsigned computes_behind(const Term *t, uint32_t place, const Ref *a, const Ref *b) {
    unsigned n = t->kind == TERM_SQRT || t->kind == TERM_FLOOR || t->kind == TERM_SIN || t->kind == TERM_COS || t->kind == TERM_SAMPLE ? 2 : t->kind != TERM_JOIN && t->kind != TERM_COPY && t->kind != TERM_ONE;
    if (term_is_leaf(t) || t->place <= place || is_repeated_in(t,a->of) || is_repeated_in(t,b->of)) return 0;
    for (unsigned k = 0; k < t->count && n < 2; ++k) n += computes_behind(t->in[k].of,place,a,b);
    return n;
}
static unsigned zero_side(Ref *side, unsigned relation) { /* zero is the second operand */
    static const uint8_t turned[] = {[REL_EQ] = REL_EQ, [REL_NE] = REL_NE, [REL_LT] = REL_GT, [REL_LE] = REL_GE, [REL_GT] = REL_LT, [REL_GE] = REL_LE};
    if (!is_zero(side) || is_zero(side+1)) return relation;
    Ref x = side[0];
    side[0] = side[1];
    side[1] = x;
    return turned[relation];
}
/* Whether a uniform of integers or booleans decides, with the relation of its lanes to other ones or constants. */
static int is_switch(Program *p, Lane l, unsigned *base, unsigned *relation, Ref *side) {
    const Node *n = cg_node(p->graph,l);
    int turned = 0;
    Operand v = {0};
    while (n->op == OP_XOR && n->base == BASE_BOOL && cg_node(p->graph,n->in[1].lane[l.lane])->op == OP_CONSTANT) {
        turned ^= cg_node(p->graph,n->in[1].lane[l.lane])->value != 0;
        l = n->in[0].lane[l.lane];
        n = cg_node(p->graph,l);
    }
    if (n->op == OP_UNIFORM && n->base == BASE_BOOL) {
        *base = BASE_BOOL;
        *relation = turned ? REL_EQ : REL_NE;
        v.lane[0] = l;
        operand_lanes(p,&v,1,side);
        side[1] = term_literal(p,BASE_BOOL,0);
        return 1;
    }
    int whole = n->op == OP_CONVERT && n->base == BASE_BOOL; /* an integer that is not zero */
    if (turned || (n->op != OP_COMPARE && !whole) || cg_node(p->graph,n->in[0].lane[l.lane])->base != BASE_INT) return 0;
    for (unsigned k = 0; k < 2u-(unsigned)whole; ++k) {
        const Node *x = cg_node(p->graph,n->in[k].lane[l.lane]);
        if (x->op != OP_UNIFORM && x->op != OP_CONSTANT) return 0;
        v.lane[0] = n->in[k].lane[l.lane];
        operand_lanes(p,&v,1,side+k);
    }
    if (whole) side[1] = term_literal(p,BASE_INT,0);
    if (side[0].of->kind == TERM_LITERAL) return 0;
    *base = BASE_INT;
    *relation = whole ? REL_NE : n->detail;
    return 1;
}
/* A part of a condition whose comparisons give flags. */
typedef struct {
    uint8_t name, depth, uniform, last; /* an operand of a FlagJoin, and the last comparison in it */
    uint32_t age;
} FlagPart;
static const Node *joins_flags(const Program *p, Lane l) {
    const Node *n = cg_node(p->graph,l);
    return n->op == OP_AND || n->op == OP_OR ? n : NULL;
}
static int is_plain_switch(Program *p, Lane l) {
    unsigned base, relation;
    Ref side[2];
    return cg_node(p->graph,l)->op == OP_UNIFORM && is_switch(p,l,&base,&relation,side) && base == BASE_BOOL && relation == REL_NE;
}
/* Whether predicates cannot join the parts: both operators occur, or a uniform is a part of its own. */
static int needs_flags(Program *p, Lane l, unsigned op) {
    const Node *n = joins_flags(p,l);
    if (!n) return is_plain_switch(p,l);
    if (n->op != op) return 1;
    return needs_flags(p,n->in[0].lane[l.lane],op) || needs_flags(p,n->in[1].lane[l.lane],op);
}
static Term *compared_part(Program *p, Lane l, uint32_t index, Term *before, Part part);
static unsigned list_parts(const Program *p, Lane l, unsigned op, Lane *out, unsigned n) {
    const Node *x = cg_node(p->graph,l);
    if (x->op == op) return list_parts(p,x->in[1].lane[l.lane],op,out,list_parts(p,x->in[0].lane[l.lane],op,out,n));
    if (n == FLAG_PARTS) cg_fail(p->cg,x->at,"this condition is not supported");
    out[n] = l;
    return n+1;
}
static unsigned flag_class(const FlagPart *x) { return x->name < FLAG_JOIN ? 0 : x->name >= FLAG_UNIFORM ? 1 : 2; }
static FlagPart join_parts(Program *p, Flags *f, const Node *n, FlagPart a, FlagPart b, uint32_t age, unsigned after) {
    unsigned x = flag_class(&a), y = flag_class(&b);
    int turn = x != y ? y < x : x == 2 ? b.age > a.age : b.name < a.name; /* the newer one of two joins comes first */
    if (f->count == COUNT(f->joins)) cg_fail(p->cg,n->at,"this condition is not supported");
    if (age < a.age) age = a.age;
    if (age < b.age) age = b.age;
    f->joins[f->count] = (FlagJoin){n->op == OP_OR,(uint8_t)after,{turn ? b.name : a.name,turn ? a.name : b.name},age};
    return (FlagPart){(uint8_t)(FLAG_JOIN+f->count++),(uint8_t)((a.depth > b.depth ? a.depth : b.depth)+1),a.uniform && b.uniform,(uint8_t)after,age};
}
/* Whether the parts from first on are the first ones of the source, which have been joined there. */
static uint32_t age_of(const FlagPart *x, unsigned count, const FlagPart *source, const uint32_t *ages, uint32_t *next) {
    for (unsigned i = 0; i < count; ++i) {
        int found = 0;
        for (unsigned k = 0; k < count; ++k) found = found || x[i].name == source[k].name;
        if (!found) return ++*next+1000u;
    }
    return ages[count-1];
}
static FlagPart plan_flags(Program *p, Flags *f, Lane l, uint32_t index, Term **last, uint32_t *next) {
    const Node *n = joins_flags(p,l);
    if (!n) {
        FlagPart x = {(uint8_t)f->parts,0,0,(uint8_t)f->parts,++*next};
        if (is_plain_switch(p,l)) {
            unsigned base, relation;
            Ref side[2];
            is_switch(p,l,&base,&relation,side);
            if (f->uniforms == FLAG_PARTS) cg_fail(p->cg,cg_node(p->graph,l)->at,"this condition is not supported");
            x.name = (uint8_t)(FLAG_UNIFORM+f->uniforms);
            x.uniform = 1;
            x.last = 0xff;
            f->uniform[f->uniforms++] = term_use(p,side,1);
            return x;
        }
        if (f->parts == FLAG_PARTS) cg_fail(p->cg,cg_node(p->graph,l)->at,"this condition is not supported");
        Term *t = compared_part(p,l,index,*last,(Part){WHEN_ALWAYS,(uint8_t)f->parts++,f});
        x.uniform = (uint8_t)(term_is_uniform(t->in[0].of) && term_is_uniform(t->in[1].of));
        *last = t;
        return x;
    }
    Lane lanes[FLAG_PARTS];
    FlagPart source[FLAG_PARTS], x[FLAG_PARTS];
    uint32_t ages[FLAG_PARTS];
    unsigned count = list_parts(p,l,n->op,lanes,0), after = 0xff, i, k;
    for (i = 0; i < count; ++i) {
        source[i] = plan_flags(p,f,lanes[i],index,last,next);
        ages[i] = i ? ++*next : source[i].age;
        if (source[i].last != 0xff) after = source[i].last;
    }
    if (after == 0xff) cg_fail(p->cg,n->at,"this condition is not supported");
    for (i = 0; i < count; ++i) { /* the deeper ones last */
        for (k = i; k > 0 && x[k-1].depth > source[i].depth; --k) x[k] = x[k-1];
        x[k] = source[i];
    }
    if (x[0].name >= FLAG_UNIFORM) { FlagPart y = x[0]; x[0] = x[1]; x[1] = y; }
    int mixed = 0;
    for (i = 1; i < count; ++i) mixed = mixed || (x[i-1].uniform && !x[i].uniform);
    if (!mixed) {
        FlagPart y = x[0];
        for (i = 1; i < count; ++i) y = join_parts(p,f,n,y,x[i],age_of(x,i+1,source,ages,next),after);
        return y;
    }
    for (i = 1; i < count; ++i) { /* those of varyings, comparisons of uniforms, uniforms */
        FlagPart y = x[i];
        #define FLAG_RANK(v) ((v).name >= FLAG_UNIFORM ? 2 : (v).uniform ? 1 : 0)
        for (k = i; k > 0 && FLAG_RANK(x[k-1]) > FLAG_RANK(y); --k) x[k] = x[k-1];
        #undef FLAG_RANK
        x[k] = y;
    }
    FlagPart y = x[count-1];
    for (i = count-1; i-- > 0;) y = join_parts(p,f,n,x[i],y,age_of(x+i,count-i,source,ages,next),after);
    return y;
}
/* The masks of a condition that needs flags, or NULL. */
static Term *flags_of(Program *p, Lane l, uint32_t index) {
    int turned = 0;
    Lane top = l;
    for (const Node *n; n = cg_node(p->graph,top), n->op == OP_XOR && n->base == BASE_BOOL && cg_node(p->graph,n->in[1].lane[top.lane])->op == OP_CONSTANT;) {
        turned ^= cg_node(p->graph,n->in[1].lane[top.lane])->value != 0;
        top = n->in[0].lane[top.lane];
    }
    const Node *n = joins_flags(p,top);
    if (!n || (!turned && !needs_flags(p,top,n->op))) return NULL;
    Flags *f = NEW(p->cg,Flags);
    Term *last = NULL;
    uint32_t next = 0;
    Ref ones = term_literal(p,BASE_BOOL,1), zero = term_literal(p,BASE_BOOL,0);
    f->turned = turned;
    f->ones = term_use(p,&ones,1);
    f->zero = term_use(p,&zero,1);
    plan_flags(p,f,top,index,&last,&next);
    for (unsigned i = 0, k; i < f->count; ++i) { /* the older ones first */
        for (k = i; k > 0 && f->joins[f->order[k-1]].age > f->joins[i].age; --k) f->order[k] = f->order[k-1];
        f->order[k] = (uint8_t)i;
    }
    return last;
}
/* The masks of a condition whose parts are joined by one kind of operator. The last part is compared first. */
static Term *chain_of(Program *p, Lane l, unsigned op, uint32_t index, Term *before) {
    const Node *n = cg_node(p->graph,l);
    if (n->op == op) return chain_of(p,n->in[0].lane[l.lane],op,index,chain_of(p,n->in[1].lane[l.lane],op,index,before));
    return compared_part(p,l,index,before,(Part){!before ? WHEN_ALWAYS : op == OP_AND ? WHEN_P0 : WHEN_NOT_P0,0,NULL});
}
/* One comparison of a condition. */
static Term *compared_part(Program *p, Lane l, uint32_t index, Term *before, Part part) {
    static const uint8_t kinds[] = {[REL_EQ] = TERM_MASK_EQ, [REL_NE] = TERM_MASK_NE, [REL_LT] = TERM_MASK_LT, [REL_LE] = TERM_MASK_LE, [REL_GT] = TERM_MASK_GT, [REL_GE] = TERM_MASK_GE};
    const Node *n = cg_node(p->graph,l);
    Ref side[2];
    unsigned base, relation;
    if (is_switch(p,l,&base,&relation,side)) { /* booleans differ from zero */
    } else {
        if (n->op != OP_COMPARE) cg_fail(p->cg,n->at,"this condition is not supported");
        base = cg_node(p->graph,n->in[0].lane[l.lane])->base;
        if (base != BASE_FLOAT && base != BASE_HALF) cg_fail(p->cg,n->at,"this condition is not supported");
        for (unsigned k = 0; k < 2; ++k) {
            Operand v = {0};
            v.lane[0] = n->in[k].lane[l.lane];
            operand_lanes(p,&v,1,side+k);
        }
        relation = zero_side(side,n->detail);
    }
    Use of[3] = {term_use(p,side,1),term_use(p,side+1,1)};
    if (before) {
        Ref x = {before,0,0,0,0,0};
        of[2] = term_use(p,&x,1);
    }
    return term_test(p,(TermKind)kinds[relation],base,1,of,before ? 3 : 2,index,part);
}
/* Whether t is computed from a lookup in a value of a selection. */
static int holds_lookup(const Term *t, unsigned depth) {
    if (t->kind == TERM_SAMPLE && t->part) return 1;
    if (!depth || term_is_leaf(t) || t->kind == TERM_SAMPLE) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (holds_lookup(t->in[k].of,depth-1)) return 1;
    return 0;
}
static int is_moved(const Ref *r) { return (r->of->kind == TERM_INPUT || r->of->kind == TERM_UNIFORM) && r->of->base == BASE_FLOAT && !r->lane && !r->negative && !r->absolute; }
static void choice(Program *p, const Node *n, uint32_t index, const Operand *when, const Ref *yes, const Ref *no, Ref *out) {
    static const uint8_t turned[] = {[REL_EQ] = REL_EQ, [REL_NE] = REL_NE, [REL_LT] = REL_GT, [REL_LE] = REL_GE, [REL_GT] = REL_LT, [REL_GE] = REL_LE};
    const Graph *g = p->graph;
    const Node *first = cg_node(g,when->lane[0]);
    unsigned base = 0, relation = first->detail, spread = 1, constants = 1, zeros[2] = {1,1}, negative = 1;
    Ref side[2][4], d[4], minus[4];
    unsigned kind_of, relation_of;
    unsigned alike = 0;
    while (alike < n->width && yes[alike].of->kind == TERM_LITERAL && no[alike].of->kind == TERM_LITERAL && yes[alike].of->bits[yes[alike].lane] == no[alike].of->bits[no[alike].lane]) ++alike;
    if (alike == n->width && p->cg->fragment && n->op == OP_PHI) { /* the statement changes nothing */
        memcpy(out,no,n->width*sizeof *out);
        return;
    }
    const Node *joined = first;
    for (Lane at = when->lane[0]; joined->op == OP_XOR && joined->base == BASE_BOOL;) { at = joined->in[0].lane[at.lane]; joined = cg_node(g,at); }
    int switches = p->cg->fragment && (n->base == BASE_FLOAT || n->base == BASE_HALF) && is_switch(p,when->lane[0],&kind_of,&relation_of,side[0]);
    if (switches || (p->cg->fragment && (joined->op == OP_AND || joined->op == OP_OR) && (n->base == BASE_FLOAT || n->base == BASE_HALF))) { /* several comparisons decide for all lanes, or a uniform that is no real number */
        int same = n->width > 1;
        for (unsigned i = 1; i < n->width; ++i) spread = spread && cg_same(when->lane[i],when->lane[0]);
        for (unsigned i = 1; i < n->width; ++i) same = same && (switches || yes[i].of->kind != TERM_LITERAL) && is_same(yes,yes+i) && is_same(no,no+i);
        if (same && spread) { /* one lane is selected for all */
            Node one = *n;
            one.width = 1;
            choice(p,&one,index,when,yes,no,out);
            for (unsigned i = 1; i < n->width; ++i) out[i] = out[0];
            return;
        }
        int fixed = (yes->of->kind == TERM_LITERAL || yes->of->kind == TERM_UNIFORM) && (no->of->kind == TERM_LITERAL || no->of->kind == TERM_UNIFORM); /* the SDK joins masks for these */
        if (!spread || (same && !switches) || (n->width < 2 && !switches && fixed)) cg_fail(p->cg,n->at,"this condition is not supported");
        Term *flags = switches ? NULL : flags_of(p,when->lane[0],index);
        Ref mask = {flags ? flags : chain_of(p,when->lane[0],switches ? OP_NONE : first->op,index,NULL),0,0,0,0,0}, lanes[4] = {mask,mask,mask,mask};
        Use uses[3] = {term_use(p,lanes,n->width),term_use(p,yes,n->width),term_use(p,no,n->width)};
        *PUSH(p->cg,p->cuts) = (Cut){index,when->lane[0].node,n->width > 1};
        term_lanes(term_make(p,TERM_IF_NE,n->base,n->width,uses,3,index),out);
        return;
    }
    for (unsigned i = 0; i < n->width; ++i) {
        const Node *c = cg_node(g,when->lane[i]);
        if (c->op != OP_COMPARE || c->detail != relation) cg_fail(p->cg,n->at,"this condition is not supported");
        base = cg_node(g,c->in[0].lane[when->lane[i].lane])->base;
        if (base != BASE_FLOAT && base != BASE_HALF) cg_fail(p->cg,n->at,"this condition is not supported");
        for (unsigned k = 0; k < 2; ++k) {
            Operand v = {0};
            v.lane[0] = c->in[k].lane[when->lane[i].lane];
            operand_lanes(p,&v,1,side[k]+i);
            zeros[k] = zeros[k] && is_zero(side[k]+i);
        }
        spread = spread && cg_same(when->lane[i],when->lane[0]);
        constants = constants && yes[i].of->kind == TERM_LITERAL && no[i].of->kind == TERM_LITERAL;
    }
    int equal = spread;
    for (unsigned i = 1; i < n->width; ++i) equal = equal && is_same(yes,yes+i) && is_same(no,no+i);
    if (equal && n->width > 1 && n->base != BASE_BOOL) { /* one lane is selected for all */
        Node one = *n;
        one.width = 1;
        choice(p,&one,index,when,yes,no,out);
        for (unsigned i = 1; i < n->width; ++i) out[i] = out[0];
        return;
    }
    if (zeros[0] && !zeros[1]) {
        Ref x[4];
        memcpy(x,side[0],sizeof x);
        memcpy(side[0],side[1],sizeof x);
        memcpy(side[1],x,sizeof x);
        relation = turned[relation];
        zeros[1] = 1;
    }
    const Ref sides[2] = {*side[0],*side[1]};
    int known[2] = {yes->of->kind == TERM_LITERAL || is_same(yes,side[0]) || is_same(yes,side[1]) || is_near(yes,sides),no->of->kind == TERM_LITERAL || is_same(no,side[0]) || is_same(no,side[1]) || is_near(no,sides)};
    for (unsigned k = 0; k < 2; ++k) if (n->op == OP_SELECT && n->width == 1 && !known[k]) known[k] = is_read_before(p,n,index,n->in[1+k].lane[0]);
    int alone = n->width == 1 && !constants && (!known[0] || !known[1]);
    int uniform = term_is_uniform(yes->of) && term_is_uniform(no->of) && term_is_uniform(side[0]->of) && term_is_uniform(side[1]->of);
    if (p->cg->fragment && n->op == OP_SELECT && spread && !constants && !uniform && (n->width > 1 || !known[0] || !known[1])) *PUSH(p->cg,p->cuts) = (Cut){index,when->lane[0].node,n->width > 1};
    int computed = p->cg->fragment && base == BASE_FLOAT && spread && (is_computed(yes) || is_computed(no)), looks = 0;
    for (unsigned i = 0; i < n->width && spread && p->cg->fragment; ++i) looks = looks || holds_lookup(yes[i].of,8) || holds_lookup(no[i].of,8);
    if (n->op == OP_PHI && n->width == 4 && is_moved(yes)) { /* a statement that moves the first lanes from a variable */
        unsigned kept = 1;
        while (kept < 4 && yes[kept].of == yes->of && !is_same(yes+kept,no+kept)) ++kept;
        unsigned rest = kept;
        while (rest < 4 && is_same(yes+rest,no+rest)) ++rest;
        if (kept < 4 && rest == 4) computed = 0;
    }
    computed = computed || looks;
    if (p->cg->fragment && n->base == BASE_HALF && base == BASE_FLOAT && spread) /* a value that is converted counts as well */
        computed = computed || (yes->of->base == BASE_FLOAT && yes->of->kind != TERM_LITERAL) || (no->of->base == BASE_FLOAT && no->of->kind != TERM_LITERAL);
    int large = p->cg->fragment && n->width == 1 && !constants && base == BASE_FLOAT && n->base == BASE_FLOAT && (computes_behind(yes->of,when->lane[0].node,side[0],side[1]) > 1 || computes_behind(no->of,when->lane[0].node,side[0],side[1]) > 1);
    if (large || (looks && base == BASE_FLOAT) || (((spread && n->width > 1) || alone) && (!zeros[1] || computed || (p->cg->fragment && side[0]->absolute)))) { /* a comparison of its own gives a mask, and so does one in front of longer computations */
        static const uint8_t kinds[] = {[REL_EQ] = TERM_MASK_EQ, [REL_NE] = TERM_MASK_NE, [REL_LT] = TERM_MASK_LT, [REL_LE] = TERM_MASK_LE, [REL_GT] = TERM_MASK_GT, [REL_GE] = TERM_MASK_GE};
        Use of[2] = {term_use(p,side[0],1),term_use(p,side[1],1)};
        Ref mask = {term_make(p,(TermKind)kinds[relation],base,1,of,2,index),0,0,0,0,0}, lanes[4] = {mask,mask,mask,mask};
        Use uses[3] = {term_use(p,lanes,n->width),term_use(p,yes,n->width),term_use(p,no,n->width)};
        term_lanes(term_make(p,TERM_IF_NE,n->base,n->width,uses,3,index),out);
        return;
    }
    if (n->width == 1 && !constants && !zeros[1] && n->base != BASE_HALF && (!known[0] || !known[1]))
        cg_fail(p->cg,n->at,"this selection is not supported");
    memcpy(minus,side[1],sizeof minus);
    for (unsigned i = 0; i < n->width; ++i) minus[i].negative ^= 1;
    for (unsigned i = 0; i < n->width; ++i) if (side[1][i].of->kind == TERM_LITERAL && !zeros[1]) *PUSH(p->cg,p->compared) = side[1][i].of->bits[side[1][i].lane];
    if (zeros[1]) memcpy(d,side[0],sizeof d);
    else {
        operation(p,TERM_ADD,base,n->width,side[0],minus,index,d);
        for (unsigned i = 0; i < n->width; ++i) if (d[i].of->kind == TERM_ADD && d[i].of->place == index) d[i].of->difference = 1;
    }
    for (unsigned i = 0; i < n->width; ++i) negative = negative && d[i].negative && !d[i].absolute;
    if (negative) {
        for (unsigned i = 0; i < n->width; ++i) d[i].negative = 0;
        relation = turned[relation];
    }
    int turn = relation == REL_GT || relation == REL_GE;
    unsigned kind = relation == REL_EQ ? TERM_IF_EQ : relation == REL_NE ? TERM_IF_NE : relation == REL_LT || relation == REL_GE ? TERM_IF_LT : TERM_IF_LE;
    Use in[3] = {term_use(p,d,n->width),term_use(p,turn ? no : yes,n->width),term_use(p,turn ? yes : no,n->width)};
    term_lanes(term_make(p,(TermKind)kind,n->base,n->width,in,3,index),out);
}

/* An if statement, whose parts may hold others, and nothing that has to run in it. */
typedef struct { Lane condition; unsigned yes, both, nested; uint32_t body; } Decision;
/* The block that decides about the part of the program that ends in block b, whose first block is given as well. */
static uint16_t head_of(const Program *p, uint16_t join);
static uint16_t branch_of(const Program *p, uint16_t b, uint16_t *first) {
    const Graph *g = p->graph;
    for (uint32_t steps = 0; steps <= g->blocks.count; ++steps) {
        const Block *x = g->blocks.items+b;
        uint16_t up = NO_BLOCK;
        if (x->from.count == 1) up = x->from.items[0];
        else if (x->from.count == 2) { b = head_of(p,b); continue; }
        if (up == NO_BLOCK) break;
        if (g->blocks.items[up].to[1] != NO_BLOCK) { *first = b; return up; }
        b = up;
    }
    cg_fail(p->cg,NULL,"branches are not supported");
    return NO_BLOCK;
}
static uint16_t head_of(const Program *p, uint16_t join) {
    const Block *x = p->graph->blocks.items+join;
    uint16_t top[2], first;
    if (x->from.count != 2) cg_fail(p->cg,NULL,"branches are not supported");
    for (unsigned i = 0; i < 2; ++i) top[i] = p->graph->blocks.items[x->from.items[i]].to[1] == NO_BLOCK ? branch_of(p,x->from.items[i],&first) : x->from.items[i];
    if (top[0] != top[1]) cg_fail(p->cg,NULL,"branches are not supported");
    return top[0];
}
static void mark_blocks(const Graph *g, uint16_t b, uint16_t join, uint8_t *seen) {
    if (b == NO_BLOCK || b == join || seen[b]) return;
    seen[b] = 1;
    for (unsigned i = 0; i < 2; ++i) mark_blocks(g,g->blocks.items[b].to[i],join,seen);
}
static Decision decision(const Program *p, uint16_t block) {
    const Graph *g = p->graph;
    const Block *join = g->blocks.items+block, *head;
    Decision d = {{0,0,0,0,0,0},0,1,0,0};
    uint8_t *seen = cg_alloc(p->cg,g->blocks.count);
    uint16_t top = head_of(p,block), first[2] = {block,block};
    for (unsigned i = 0; i < 2; ++i) {
        uint16_t from = join->from.items[i];
        int alone = g->blocks.items[from].to[1] == NO_BLOCK;
        if (alone) (void)branch_of(p,from,first+i);
        d.both = d.both && alone;
        mark_blocks(g,first[i],block,seen);
    }
    head = g->blocks.items+top;
    d.condition = head->condition;
    d.yes = first[0] == head->to[0] ? 0 : 1;
    for (uint32_t i = 0; i < g->blocks.count; ++i) d.nested |= seen[i] && g->blocks.items[i].to[1] != NO_BLOCK;
    for (uint32_t i = g->nodes.count; i-- > 0;) {
        const Node *n = g->nodes.items+i;
        if (n->block >= g->blocks.count || !seen[n->block]) continue; /* constants lie in no block */
        if (n->op == OP_KILL || n->op == OP_DDX || n->op == OP_DDY || (n->op == OP_TEXTURE && !is_iterated(p,n) && !chosen(p,n))) cg_fail(p->cg,n->at,"branches are not supported");
        d.body = i;
    }
    return d;
}

uint32_t cg_condition(const Program *p, uint32_t index) {
    const Node *n = p->graph->nodes.items+index;
    return n->op == OP_SELECT ? n->in[0].lane[0].node : n->op == OP_PHI ? decision(p,n->block).condition.node : 0;
}

static const Ref *node_lanes(Program *p, uint32_t index) {
    const Node *n = p->graph->nodes.items+index;
    Ref *out = p->lanes+4*index, a[4], b[4], c[4];
    uint32_t known = p->terms.count;
    if (out->of) return out;
    if (n->base != BASE_FLOAT && n->base != BASE_HALF && n->op != OP_CONSTANT) cg_fail(p->cg,n->at,"only values of real numbers are supported");
    switch (n->op) {
    case OP_TEXTURE:
        if (is_iterated(p,n)) term_lanes(query(p,n,index),out);
        else sample(p,n,index,out);
        break;
    case OP_SELECT:
        operand_lanes(p,n->in+1,n->width,a);
        operand_lanes(p,n->in+2,n->width,b);
        choice(p,n,index,n->in,a,b,out);
        break;
    case OP_PHI: {
        Decision d = decision(p,n->block);
        Operand when;
        for (unsigned i = 0; i < 4; ++i) when.lane[i] = d.condition;
        operand_lanes(p,n->in+d.yes,n->width,a);
        operand_lanes(p,n->in+(1-d.yes),n->width,b);
        choice(p,n,index,&when,a,b,out);
        if (term_is_choice(out->of)) {
            uint32_t at = 0; /* it is there where the ways meet, also when it is read later */
            while (at < index && (p->graph->nodes.items[at].block != n->block || p->graph->nodes.items[at].op == OP_PHI)) ++at;
            if (at < out->of->place) out->of->place = at;
            out->of->body = d.body ? d.body : at;
            out->of->both = (uint8_t)d.both;
            out->of->returned = n->block == p->graph->finish;
        }
        break;
    }
    case OP_CONVERT:
        if (cg_node(p->graph,n->in[0].lane[0])->base == BASE_BOOL) {
            fill(p,n->base,0x3f800000u,n->width,a);
            fill(p,n->base,0,n->width,b);
            choice(p,n,index,n->in,a,b,out);
            break;
        }
        operand_lanes(p,n->in,n->width,a);
        for (unsigned i = 0; i < n->width; ++i) {
            if (a[i].of->base != BASE_FLOAT && a[i].of->base != BASE_HALF) cg_fail(p->cg,n->at,"this conversion is not supported");
            if (a[i].of->kind == TERM_LITERAL) a[i] = term_literal(p,n->base,a[i].of->bits[a[i].lane]);
        }
        memcpy(out,a,n->width*sizeof *out);
        for (unsigned i = 0; i < n->width && n->detail; ++i) out[i].torn = 2;
        for (unsigned i = 1; i < n->width && !n->detail && n->base == BASE_HALF && out[0].torn != 3; ++i)
            if (a[i].of != a[0].of) for (unsigned l = 0; l < n->width; ++l) out[l].torn = 3;
        if (p->cg->fragment && n->base == BASE_HALF && p->reads[index] & READ_LATER) {
            int whole = 1;
            for (unsigned i = 0; i < n->width; ++i) whole = whole && a[i].of == a[0].of && !a[i].negative && !a[i].absolute;
            if (whole && a[0].of->base == BASE_FLOAT && (a[0].of->kind == TERM_INPUT || a[0].of->kind == TERM_UNIFORM)) *PUSH(p->cg,p->converted) = (Converted){term_use(p,a,n->width),index,n->width};
        }
        break;
    case OP_CONSTANT: *out = term_literal(p,n->base,n->value); break;
    case OP_INPUT: {
        Term *t = add_term(p,TERM_INPUT,n->base,n->width);
        t->leaf = (uint16_t)n->value;
        t->place = index;
        term_lanes(t,out);
        break;
    }
    case OP_INDEXED: {
        const Graph *g = p->graph;
        const Uniform *u = g->uniforms.items+n->value;
        const Type *t = u->type;
        Lane l = n->in[0].lane[0];
        const Node *of = cg_node(g,l);
        while (of->op == OP_CONVERT && !l.negative && !l.absolute && of->base >= BASE_CHAR && of->base <= BASE_UINT) { l = of->in[0].lane[l.lane]; of = cg_node(g,l); }
        if (t->base == BASE_ARRAY) t = t->element;
        if (p->cg->fragment || u->variable->slot < 0 || t->base != BASE_FLOAT || t->columns != 4 || u->variable->flags & IS_COLUMN_MAJOR || n->width != 4 || n->offset%4 || n->stride > 16 ||
            of->op != OP_INPUT || (of->base != BASE_FLOAT && (of->base != BASE_SHORT || !(g->inputs.items[of->value].flags & IS_RAW))) || l.negative || l.absolute) cg_fail(p->cg,n->at,"this index is not supported");
        uint32_t k = 0;
        for (; k < p->indexed.count; ++k) {
            const Indexed *x = p->indexed.items+k;
            if (x->uniform == n->value && x->offset == n->offset && x->input == of->value && x->lane == l.lane) break;
        }
        if (k == p->indexed.count) {
            Term *x = add_term(p,TERM_INPUT,BASE_FLOAT,4);
            x->leaf = (uint16_t)(g->inputs.count+k);
            x->place = index;
            *PUSH(p->cg,p->indexed) = (Indexed){n->value,n->offset,n->stride,of->value,l.lane,of->base == BASE_FLOAT,x};
        }
        term_lanes(p->indexed.items[k].term,out);
        break;
    }
    case OP_ADD: case OP_MULTIPLY: case OP_MIN: case OP_MAX:
        operand_lanes(p,n->in,n->width,a);
        operand_lanes(p,n->in+1,n->width,b);
        operation(p,n->op == OP_ADD ? TERM_ADD : n->op == OP_MULTIPLY ? TERM_MUL : n->op == OP_MIN ? TERM_MIN : TERM_MAX,
                  n->base,n->width,a,b,index,out);
        if (n->begun && term_is_leaf(a->of) && term_is_cut(p,n->begun-1u,index)) {
            int turned = 0;
            for (unsigned i = 0; i < n->width; ++i) turned = turned || a[i].of != a->of || a[i].lane != i;
            if (turned) *PUSH(p->cg,p->early_reads) = (Early){a->of,a->lane};
        }
        break;
    case OP_MAD:
        operand_lanes(p,n->in,n->width,a);
        operand_lanes(p,n->in+1,n->width,b);
        operation(p,TERM_MUL,n->base,n->width,a,b,index,c);
        operand_lanes(p,n->in+2,n->width,b);
        operation(p,TERM_ADD,n->base,n->width,c,b,index,out);
        break;
    case OP_DOT: {
        operand_lanes(p,n->in,n->value,a);
        operand_lanes(p,n->in+1,n->value,b);
        unsigned lanes = n->value, only = 0, count = 0;
        for (unsigned i = 0; i < lanes; ++i) if (!is_zero(a+i) && !is_zero(b+i)) { only = i; ++count; }
        if (count == 1) { operation(p,TERM_MUL,n->base,1,a+only,b+only,index,out); break; }
        if (lanes == 4 && (is_zero(a+3) || is_zero(b+3))) lanes = 3;
        Use in[2] = {term_use(p,a,lanes),term_use(p,b,lanes)};
        term_lanes(term_make(p,TERM_DOT,n->base,lanes,in,2,index),out);
        break;
    }
    case OP_FRACTION: case OP_FLOOR: case OP_SINE: case OP_COSINE: case OP_DDX: case OP_DDY: case OP_RECIPROCAL: case OP_INVERSE_ROOT: case OP_ROOT: case OP_LOG2: case OP_EXP2: {
        static const uint8_t kinds[] = {
            [OP_FRACTION] = TERM_FRACTION, [OP_FLOOR] = TERM_FLOOR, [OP_SINE] = TERM_SIN, [OP_COSINE] = TERM_COS, [OP_DDX] = TERM_DDX, [OP_DDY] = TERM_DDY, [OP_RECIPROCAL] = TERM_RCP,
            [OP_INVERSE_ROOT] = TERM_RSQ, [OP_ROOT] = TERM_SQRT, [OP_LOG2] = TERM_LOG, [OP_EXP2] = TERM_EXP};
        operand_lanes(p,n->in,n->width,a);
        /* The fraction of a fraction and the floor of a floor are the same again. */
        int same = n->op == OP_FRACTION || n->op == OP_FLOOR;
        for (unsigned i = 0; i < n->width; ++i) same = same && a[i].of->kind == (n->op == OP_FLOOR ? TERM_FLOOR : TERM_FRACTION) && !a[i].negative && !a[i].absolute;
        if (same) {
            memcpy(out,a,n->width*sizeof *out);
            break;
        }
        Use in[2] = {term_use(p,a,n->width),term_use(p,a,n->width)};
        term_lanes(term_make(p,(TermKind)kinds[n->op],n->base,n->width,in,n->op == OP_FRACTION ? 2 : 1,index),out);
        break;
    }
    default: cg_fail(p->cg,n->at,"this operation is not supported");
    }
    /* Equal expressions belong to the program when one of them does. */
    for (uint32_t i = known; i < p->terms.count; ++i) if (p->terms.items[i]->place == index) p->terms.items[i]->late = n->late;
    if (!n->late && out->of->late) out->of->late = 0;
    return out;
}

/* Whether a lane is one of a texel of halves, as it is or rounded. */
static int is_rounded_texel(const Graph *g, Lane l, int *rounded) {
    const Node *n = cg_node(g,l);
    if (n->op == OP_TEXTURE) return n->base == BASE_HALF;
    if (n->op != OP_CONVERT && n->op != OP_FRACTION && n->op != OP_FLOOR) return 0;
    if (n->op != OP_CONVERT) *rounded = 1;
    return n->base == BASE_FLOAT && is_rounded_texel(g,n->in[0].lane[l.lane],rounded);
}
static void round_halves(Graph *g, Lane l) {
    for (Node *n = g->nodes.items+l.node; n->op == OP_CONVERT || n->op == OP_FRACTION || n->op == OP_FLOOR; n = g->nodes.items+l.node) {
        l = n->in[0].lane[l.lane];
        n->base = BASE_HALF;
    }
}
/* A color of texels that are only rounded is computed in halves. */
static void settle_roundings(Program *p) {
    Graph *g = p->graph;
    int rounded = 0;
    if (!p->cg->fragment || g->outputs.count != 1) return;
    const Output *o = g->outputs.items;
    unsigned width = o->io.type->columns ? o->io.type->columns : 1;
    for (uint32_t i = 0; i < g->nodes.count; ++i) if (g->nodes.items[i].op == OP_KILL || g->nodes.items[i].op == OP_PHI) return;
    for (unsigned l = 0; l < width; ++l) if (!is_rounded_texel(g,o->value.lane[l],&rounded)) return;
    for (unsigned l = 0; l < width && rounded; ++l) round_halves(g,o->value.lane[l]);
}

/* The largest value of an integer type that an attribute may have in memory, or 0. */
static float largest(unsigned base) { return base == BASE_SHORT ? 32767.0f : base == BASE_USHORT ? 65535.0f : base == BASE_UCHAR ? 255.0f : base == BASE_CHAR ? 127.0f : 0; }
static uint32_t lane_constant(const Graph *g, Lane l) {
    uint32_t bits = cg_node(g,l)->value;
    return (l.absolute ? bits & 0x7fffffffu : bits) ^ (uint32_t)l.negative<<31;
}
/* Integers that the program only reads as numbers are unpacked by the program. When the only use of these is a product with a constant, they
 * are unpacked as parts of the largest one, and the constant makes up for that. */
static void unpack_integers(Program *p, uint32_t index) {
    Graph *g = p->graph;
    Node *n = g->nodes.items+index, *number = NULL, *user = NULL;
    Interface *io = &g->inputs.items[n->value];
    unsigned numbers = 0, users = 0;
    float most = largest(n->base);
    if (!most || !(io->flags & IS_RAW)) return;
#define READS(x,k,at) (((Node *)(x))->in[k].lane[l].node == (at))
    for (uint32_t i = index+1; i < g->nodes.count; ++i) {
        Node *x = g->nodes.items+i;
        int reads = 0;
        for (unsigned k = 0; k < x->count; ++k) for (unsigned l = 0; l < x->width && l < 4; ++l) reads |= READS(x,k,index);
        if (!reads) continue;
        if (x->op != OP_CONVERT || (x->base != BASE_FLOAT && x->base != BASE_HALF)) return;
        number = x;
        ++numbers;
    }
    for (uint32_t i = index+1; i < g->nodes.count && numbers == 1; ++i) {
        Node *x = g->nodes.items+i;
        int reads = 0;
        for (unsigned k = 0; k < x->count; ++k) for (unsigned l = 0; l < 4; ++l) reads |= l < (x->op == OP_DOT ? x->value : x->width) && READS(x,k,(uint32_t)(number-g->nodes.items));
        if (reads) { user = x; ++users; }
    }
    for (uint32_t i = 0; i < g->outputs.count; ++i) for (unsigned l = 0; l < 4; ++l) if (numbers == 1 && l < (g->outputs.items[i].io.type->columns ? g->outputs.items[i].io.type->columns : 1u) && g->outputs.items[i].value.lane[l].node == (uint32_t)(number-g->nodes.items)) users = 2;
#undef READS
    if (users == 1 && user->op == OP_MULTIPLY) for (unsigned k = 0; k < 2; ++k) {
        int constant = 1, plain = 1, ones = 1;
        for (unsigned l = 0; l < user->width; ++l) {
            constant = constant && cg_node(g,user->in[k].lane[l])->op == OP_CONSTANT;
            plain = plain && user->in[!k].lane[l].node == (uint32_t)(number-g->nodes.items);
        }
        if (!constant || !plain) continue;
        io->flags |= IS_SCALED;
        uint32_t at = (uint32_t)(user-g->nodes.items);
        float c[4];
        for (unsigned l = 0; l < user->width; ++l) {
            uint32_t bits = lane_constant(g,user->in[k].lane[l]);
            memcpy(c+l,&bits,4);
            c[l] *= most;
            ones = ones && c[l] > 0.999f && c[l] < 1.001f;
        }
        if (ones) {
            user->op = OP_CONVERT;
            user->count = 1;
            user->in[0] = user->in[!k];
            break;
        }
        for (unsigned l = 0; l < g->nodes.items[at].width; ++l) {
            Node one = {0};
            Lane to = {0};
            one.op = OP_CONSTANT;
            one.base = BASE_FLOAT;
            one.width = 1;
            memcpy(&one.value,c+l,4);
            to.node = g->nodes.count & 0xffffu;
            if (g->nodes.count >= NO_BLOCK) cg_fail(p->cg,NULL,"the program is too large");
            *PUSH(p->cg,g->nodes) = one;
            g->nodes.items[at].in[k].lane[l] = to;
        }
        break;
    }
    g->nodes.items[index].base = BASE_FLOAT;
}
/* Vertex programs compute halves as floats. Only uniforms keep their form, and attributes that are read as they lie in memory. */
static void widen_halves(Program *p) {
    Graph *g = p->graph;
    for (uint32_t i = 0; i < g->nodes.count; ++i) {
        Node *n = g->nodes.items+i;
        if (n->base != BASE_HALF || n->op == OP_UNIFORM || n->op == OP_INDEXED || ((n->op == OP_TEXTURE || (n->op == OP_INPUT && g->inputs.items[n->value].flags & IS_RAW)) && !p->cg->hints.single)) continue;
        n->base = BASE_FLOAT;
    }
    for (uint32_t i = 0, count = g->nodes.count; i < count; ++i) if (g->nodes.items[i].op == OP_INPUT) unpack_integers(p,i);
}

/* Finds the values that the outputs need, and the texels that float operations read. */
static void find_reads(Program *p) {
    const Graph *g = p->graph;
    p->reads = cg_alloc(p->cg,g->nodes.count+1);
    for (uint32_t i = 0; i < g->outputs.count; ++i) {
        const Output *o = g->outputs.items+i;
        for (unsigned k = 0; k < (o->io.type->columns ? o->io.type->columns : 1u); ++k) p->reads[o->value.lane[k].node] |= READ_PLAIN;
    }
    uint8_t *before = cg_alloc(p->cg,g->nodes.count+1);
    do {
        memcpy(before,p->reads,g->nodes.count);
        for (uint32_t i = g->nodes.count; i-- > 0;) {
            const Node *n = g->nodes.items+i;
            if (n->op == OP_KILL) { p->reads[n->in[0].lane[0].node] |= READ_PLAIN; continue; }
            if (!p->reads[i]) continue;
            if (n->op == OP_PHI) for (uint32_t k = 0; k < g->blocks.items[n->block].from.count; ++k) { /* the condition decides */
                const Block *b = g->blocks.items+g->blocks.items[n->block].from.items[k];
                if (b->to[1] == NO_BLOCK && b->from.count == 1) b = g->blocks.items+b->from.items[0];
                if (b->to[1] != NO_BLOCK) p->reads[b->condition.node] |= READ_PLAIN;
            }
            int apart = 0; /* a vector that is converted reads its texels as floats when all lanes are from one of them */
            for (unsigned l = 1; l < n->width && n->op == OP_CONVERT && p->cg->fragment; ++l) apart = apart || n->in->lane[l].node != n->in->lane[0].node;
            if (n->op == OP_CONVERT && n->detail == 2) apart = 0; /* something reads single lanes of it */
            for (unsigned k = 0; k < n->count; ++k) for (unsigned l = 0; l < (n->op == OP_DOT ? n->value : n->op != OP_TEXTURE ? n->width : k ? 1u : n->stride); ++l) {
                unsigned x = n->in[k].lane[l].node;
                if (x == i) continue;
                const Node *y = g->nodes.items+x;
                if (y->op == OP_CONVERT && n->op != OP_CONVERT && g->nodes.items[y->in->lane[n->in[k].lane[l].lane].node].op == OP_TEXTURE)
                    p->reads[y->in->lane[n->in[k].lane[l].lane].node] |= y->statement == n->statement ? READ_HERE : READ_BEFORE;
                if (y->op == OP_CONVERT && n->op != OP_CONVERT && y->statement != n->statement) p->reads[x] |= READ_LATER;
                unsigned base = n->op == OP_COMPARE ? cg_node(g,n->in[k].lane[l])->base : n->base;
                if (apart && base == BASE_FLOAT && y->op == OP_TEXTURE && y->base == BASE_HALF) { p->reads[x] |= READ_HALF; continue; }
                unsigned as = base == BASE_FLOAT || n->op == OP_TEXTURE ? READ_FLOAT : base == BASE_HALF ? READ_HALF : 0;
                p->reads[x] |= (uint8_t)(n->op != OP_CONVERT ? READ_PLAIN | as : p->reads[i] & as ? as : as && p->reads[i] & READ_FLOAT ? READ_FLOAT : READ_PLAIN);
            }
        }
    } while (memcmp(before,p->reads,g->nodes.count)); /* the value where two ways meet may be numbered behind what reads it */
}

/* The parts of a condition, the last one first. A fragment is discarded when the condition holds, or when it does not. */
static void add_tests(Program *p, Lane l, int holds, unsigned when) {
    static const uint8_t opposite[] = {[REL_EQ] = REL_NE, [REL_NE] = REL_EQ, [REL_LT] = REL_GE, [REL_LE] = REL_GT, [REL_GT] = REL_LE, [REL_GE] = REL_LT};
    const Node *n = cg_node(p->graph,l);
    uint32_t bits;
    if (n->op == OP_XOR && cg_node(p->graph,n->in[1].lane[l.lane])->op == OP_CONSTANT) {
        bits = cg_node(p->graph,n->in[1].lane[l.lane])->value;
        add_tests(p,n->in[0].lane[l.lane],bits ? !holds : holds,when);
        return;
    }
    for (unsigned k = 0; k < 2 && (n->op == OP_AND || n->op == OP_OR); ++k) { /* one that does not decide */
        const Node *c = cg_node(p->graph,n->in[k].lane[l.lane]);
        if (c->op != OP_CONSTANT || !c->value != (n->op == OP_OR)) continue;
        add_tests(p,n->in[!k].lane[l.lane],holds,when);
        return;
    }
    if (n->op == OP_AND || n->op == OP_OR) {
        unsigned chain = (n->op == OP_OR) == holds ? WHEN_P1 : WHEN_NOT_P1; /* all parts have to let it survive, or one of them */
        if (when != WHEN_ALWAYS && when != chain) cg_fail(p->cg,n->at,"this condition of a discard is not supported");
        add_tests(p,n->in[1].lane[l.lane],holds,when);
        add_tests(p,n->in[0].lane[l.lane],holds,chain);
        return;
    }
    Result side[2];
    memset(side,0,sizeof side);
    Test t = {0,(uint8_t)when,0,p->discards,l.node};
    unsigned kind_of, relation_of;
    Ref sides[2];
    if (is_switch(p,l,&kind_of,&relation_of,sides)) {
        t.relation = (uint8_t)(holds ? opposite[relation_of] : relation_of);
        *PUSH(p->cg,p->tests) = t;
        for (unsigned k = 0; k < 2; ++k) {
            side[k].width = 1;
            side[k].side = (uint8_t)k;
            side[k].test = (uint16_t)p->tests.count;
            side[k].lane[0] = sides[k];
        }
        for (unsigned k = 0; k < 2; ++k) *PUSH(p->cg,p->results) = side[k];
        return;
    }
    int truth = n->op == OP_CONVERT && n->base == BASE_BOOL;
    if (n->op != OP_COMPARE && !truth) cg_fail(p->cg,n->at,"this condition of a discard is not supported");
    unsigned base = cg_node(p->graph,n->in[0].lane[l.lane])->base;
    if (base != BASE_FLOAT && base != BASE_HALF) cg_fail(p->cg,n->at,"this condition of a discard is not supported");
    t.relation = truth ? REL_NE : n->detail;
    if (holds) t.relation = opposite[t.relation];
    *PUSH(p->cg,p->tests) = t;
    for (unsigned k = 0; k < 2; ++k) {
        side[k].width = 1;
        side[k].side = (uint8_t)k;
        side[k].test = (uint16_t)p->tests.count;
        if (truth && k) side[k].lane[0] = term_literal(p,base,0);
        else {
            Operand v = {0};
            v.lane[0] = n->in[k].lane[l.lane];
            operand_lanes(p,&v,1,side[k].lane);
        }
    }
    for (unsigned k = 0; k < 2; ++k) { /* a texel that other operations read as floats is compared as one */
        Ref *r = side[k].lane;
        if (r->of->base != BASE_HALF || side[!k].lane->of->base != BASE_FLOAT) continue;
        if (r->of->kind == TERM_LITERAL) { *r = term_literal(p,BASE_FLOAT,r->of->bits[r->lane]); continue; }
        Ref one = term_literal(p,BASE_FLOAT,0x3f800000u);
        Use in[2] = {term_use(p,r,1),term_use(p,&one,1)};
        *r = (Ref){term_make(p,TERM_MUL,BASE_FLOAT,1,in,2,l.node),0,0,0,0,0};
    }
    for (unsigned k = 0; k < 2; ++k) *PUSH(p->cg,p->results) = side[k];
}

static int is_unset(const Graph *g, Lane l) { const Node *n = cg_node(g,l); return n->op == OP_CONSTANT && n->detail; }
/* The outputs in the order of their last assignments, the parts of a structure in that of the declaration. */
#define NO_OUTPUT 0xffffffffu
static int comes_later(const Graph *g, uint32_t a, uint32_t b) { return g->outputs.items[a].assigned != g->outputs.items[b].assigned ? g->outputs.items[a].assigned > g->outputs.items[b].assigned : a > b; }
static uint32_t next_output(const Graph *g, uint32_t last) {
    uint32_t next = NO_OUTPUT;
    for (uint32_t i = 0; i < g->outputs.count; ++i) if ((last == NO_OUTPUT || comes_later(g,i,last)) && (next == NO_OUTPUT || comes_later(g,next,i))) next = i;
    return next;
}
void cg_terms(Program *p) {
    const Graph *g = p->graph;
    if (!p->cg->fragment) widen_halves(p);
    settle_roundings(p);
    find_reads(p);
    for (uint32_t i = 0; i < g->nodes.count; ++i) if (g->nodes.items[i].op == OP_KILL) for (uint32_t k = 0; k < g->blocks.count; ++k) /* a discard in a statement */
        if (g->blocks.items[k].to[1] != NO_BLOCK && (g->blocks.items[k].to[0] == g->nodes.items[i].block || g->blocks.items[k].to[1] == g->nodes.items[i].block)) cg_fail(p->cg,NULL,"branches are not supported");
    for (uint32_t i = 0; i < g->nodes.count; ++i) if (g->nodes.items[i].op == OP_PHI && p->reads[i])
        for (uint32_t k = 0; k < i; ++k) if (g->nodes.items[k].op == OP_PHI && p->reads[k] && g->nodes.items[k].block == g->nodes.items[i].block) cg_fail(p->cg,NULL,"branches are not supported"); /* two values change */
    p->lanes = cg_alloc(p->cg,4*(size_t)g->nodes.count*sizeof *p->lanes);
    for (uint32_t i = 0; i < g->nodes.count; ++i) if (g->nodes.items[i].op == OP_KILL) {
        add_tests(p,g->nodes.items[i].in[0].lane[0],1,p->tests.count ? WHEN_P1 : WHEN_ALWAYS); /* all discards are done at once */
        ++p->discards;
    }
    if (p->tests.count) p->tests.items[p->tests.count-1].last = 1;
    for (uint32_t i = next_output(g,NO_OUTPUT); i != NO_OUTPUT; i = next_output(g,i)) {
        const Output *o = g->outputs.items+i;
        unsigned width = o->io.type->columns ? o->io.type->columns : 1, first = 0, end;
        for (; !p->cg->fragment && first < width; first = end+1) { /* vertex outputs are written as far as the source does */
            Result part = {0};
            Operand v = {0};
            for (end = first; end < width && !is_unset(g,o->value.lane[end]); ++end) v.lane[end-first] = o->value.lane[end];
            if (end == first || end-first == width) continue;
            part.width = (uint8_t)(end-first);
            part.first = (uint8_t)first;
            part.output = (uint16_t)i;
            operand_lanes(p,&v,part.width,part.lane);
            *PUSH(p->cg,p->results) = part;
        }
        unsigned set = 0;
        while (set < width && !is_unset(g,o->value.lane[set])) ++set;
        if (!p->cg->fragment && set < width) continue;
        Result r = {0};
        r.width = (uint8_t)width;
        r.output = (uint16_t)i;
        operand_lanes(p,&o->value,r.width,r.lane);
        if (!p->cg->fragment && r.width == 1 && cg_is_point_size(g->outputs.items[i].io.semantic)) { /* from 1 to 511 */
            static const uint32_t limits[] = {0x3f800000u,0x43ff8000u};
            for (unsigned k = 0; k < 2; ++k) {
                Ref limit = term_literal(p,BASE_FLOAT,limits[k]);
                Use in[2] = {term_use(p,r.lane,1),term_use(p,&limit,1)};
                r.lane[0] = (Ref){term_make(p,k ? TERM_MIN : TERM_MAX,BASE_FLOAT,1,in,2,r.lane[0].of->place),0,0,0,0,0};
            }
        }
        *PUSH(p->cg,p->results) = r;
    }
}

/* Lanes -------------------------------------------------------------------- */

typedef struct {
    Term *term, *trimmed;
    uint8_t same[4];    /* the first lane with the same value */
    uint8_t needed;
    uint8_t lane[4];    /* the lanes that were kept */
} Trim;
typedef struct { Program *p; LIST(Trim) list; } Trims;

static Trim *find_trim(Trims *s, const Term *t) {
    for (uint32_t i = s->list.count; i-- > 0;) if (s->list.items[i].term == t) return s->list.items+i;
    return NULL;
}

static void collect(Trims *s, Term *t) {
    if (term_is_leaf(t) || find_trim(s,t)) return;
    for (unsigned k = 0; k < t->count; ++k) collect(s,t->in[k].of);
    if (!find_trim(s,t)) PUSH(s->p->cg,s->list)->term = t;
}

static uint8_t first_same(Trims *s, const Term *t, uint8_t lane) {
    const Trim *x = lane < LANE_0 ? find_trim(s,t) : NULL;
    return x ? x->same[lane] : lane;
}

static void need(Trims *s, const Term *t, uint8_t lane) {
    Trim *x = lane < LANE_0 ? find_trim(s,t) : NULL;
    if (x) x->needed |= (uint8_t)(1u << x->same[lane]);
}

/* An operand with the given lanes of its old self, renumbered for the trimmed term. */
static Use moved(Trims *s, const Use *u, const uint8_t *lanes, unsigned count) {
    Use out = term_pick(u,lanes,count);
    const Trim *x = find_trim(s,u->of);
    if (!x) return out;
    out.of = x->trimmed;
    for (unsigned i = 0; i < count; ++i) if (out.lane[i] < LANE_0) out.lane[i] = x->lane[x->same[out.lane[i]]];
    return out;
}

static int is_whole_use(const Use *u) {
    for (unsigned l = 0; l < 4; ++l) if (u->lane[l] != l) return 0;
    return !u->negative && !u->absolute && u->of->width == 4 && u->of->base == BASE_FLOAT;
}
static int equal_uses(const Use *a, const Use *b) { return a->of == b->of && !memcmp(a->lane,b->lane,4) && a->negative == b->negative && a->absolute == b->absolute; }

/* Whether four values are the dot products of uniform rows with one vector. */
static int is_transform(Term *const *value, Term **row, Use *vector) {
    for (unsigned first = 0; first < 2; ++first) { /* the operand with the row */
        unsigned i = 0;
        for (; i < 4; ++i) {
            const Term *t = value[i];
            if (t->kind != TERM_DOT || t->lanes != 4 || t->base != BASE_FLOAT) return 0;
            const Use *u = t->in+first, *v = t->in+1-first;
            if (!is_whole_use(u) || !term_is_uniform(u->of) || term_is_uniform(v->of) || (i && !equal_uses(v,vector))) break;
            row[i] = u->of;
            *vector = *v;
        }
        if (i == 4) return 1;
    }
    return 0;
}
static int transformed(Program *p, Term **value) {
    Term *outer[4], *inner[4], *part[4], *row[4];
    Use v, w;
    int found = 0;
    while (is_transform(value,outer,&v) && is_whole_use(&v) && v.of->kind == TERM_JOIN) {
        for (unsigned j = 0; j < 4; ++j) {
            const Use *u = v.of->in+j;
            if (u->negative || u->absolute || u->lane[0]) return found;
            part[j] = u->of;
        }
        if (!is_transform(part,inner,&w)) return found;
        for (unsigned i = 0; i < 4; ++i) {
            Term *sum = NULL;
            for (unsigned j = 0; j < 4; ++j) {
                Use in[3] = {{inner[j],{0,1,2,3},0,0,0,0,0,0,NULL,0,0},{outer[i],{(uint8_t)j,(uint8_t)j,(uint8_t)j,(uint8_t)j},0,0,0,0,0,0,NULL,0,0},{sum,{0,1,2,3},0,0,0,0,0,0,NULL,0,0}};
                sum = term_make(p,j ? TERM_MAD : TERM_MUL,BASE_FLOAT,4,in,j ? 3 : 2,value[i]->place);
            }
            row[i] = sum;
        }
        for (unsigned i = 0; i < 4; ++i) {
            Use in[2] = {{row[i],{0,1,2,3},0,0,0,0,0,0,NULL,0,0},w};
            value[i] = term_make(p,TERM_DOT,BASE_FLOAT,4,in,2,value[i]->place);
        }
        found = 1;
    }
    return found;
}
/* An attribute of which one operation changes some lanes, as one operation on all of them, or NULL. */
static Term *joined_attribute(Program *p, const Term *t, unsigned *first) {
    if ((t->kind != TERM_MUL && t->kind != TERM_ADD) || t->width > 3 || t->base != BASE_FLOAT) return NULL;
    for (unsigned k = 0; k < 2; ++k) {
        const Use *u = t->in+k, *o = t->in+1-k;
        unsigned l = 0;
        if (u->of->kind != TERM_INPUT || u->of->width != 4 || u->negative || u->absolute || !(term_is_leaf(o->of) || (t->kind == TERM_MUL && t->width > 1 && o->of->width == 1 && term_is_uniform(o->of))) || o->of == u->of || (t->kind == TERM_MUL && o->negative) || o->absolute) continue;
        while (l < t->width && u->lane[l] == u->lane[0]+l && o->lane[l] < LANE_0) ++l;
        if (l < t->width || u->lane[0]+t->width > 4) continue;
        Use in[2];
        in[k] = *u;
        in[1-k] = *o;
        *first = u->lane[0];
        for (l = 0; l < 4; ++l) {
            in[k].lane[l] = (uint8_t)l;
            in[1-k].lane[l] = l >= *first && l < *first+t->width ? o->lane[l-*first] : t->kind == TERM_MUL ? LANE_1 : LANE_0;
        }
        return term_make(p,t->kind,BASE_FLOAT,4,in,2,t->place);
    }
    return NULL;
}
/* The lane that a row of the product of a vector with a matrix multiplies, or NULL. */
static Use *row_factor(Term *t) {
    for (unsigned k = 0; k < 2 && (t->kind == TERM_MUL || t->kind == TERM_MAD) && t->width == 4 && t->base == BASE_FLOAT; ++k) {
        Use *u = t->in+k;
        if (is_whole_use(t->in+1-k) && term_is_uniform(t->in[1-k].of) && !u->negative && !u->absolute && u->lane[0] < LANE_0 && u->lane[1] == u->lane[0] && u->lane[2] == u->lane[0] && u->lane[3] == u->lane[0]) return u;
    }
    return NULL;
}
/* Such a product reads the lanes of the vector one by one. An attribute that has changed in some of them stays one vector there. */
static void join_attributes(Program *p) {
    Trims state = {p,{0}}, *s = &state;
    for (uint32_t i = 0; i < p->results.count; ++i) for (unsigned k = 0; k < p->results.items[i].width; ++k) collect(s,p->results.items[i].lane[k].of);
    for (uint32_t i = 0; i < s->list.count; ++i) {
        Term *row = (Term *)s->list.items[i].term, *whole = NULL;
        const Term *part = NULL;
        Use *factor[4];
        unsigned first = 0, lanes = 0, n = 0;
        for (; n < 4 && row && (factor[n] = row_factor(row)) != NULL; row = row->kind == TERM_MAD && !row->in[2].negative && !row->in[2].absolute ? row->in[2].of : NULL) ++n;
        if (n < 4 || row) continue;
        for (n = 0; n < 4; ++n) if (!term_is_leaf(factor[n]->of)) part = factor[n]->of;
        if (!part || !(whole = joined_attribute(p,part,&first))) continue;
        const Term *of = term_is_leaf(whole->in[0].of) && whole->in[0].of->kind == TERM_INPUT && whole->in[0].lane[3] == LANE_W && whole->in[0].lane[0] == LANE_X ? whole->in[0].of : whole->in[1].of;
        for (n = 0; n < 4; ++n) {
            unsigned l = factor[n]->lane[0];
            if (factor[n]->of == part) lanes |= 1u<<(first+l);
            else if (factor[n]->of == of && (l < first || l >= first+part->width)) lanes |= 1u<<l;
        }
        if (lanes != 15) continue;
        for (n = 0; n < 4; ++n) if (factor[n]->of == of) factor[n]->of = whole;
        for (uint32_t k = 0; k < s->list.count; ++k) {
            Term *y = (Term *)s->list.items[k].term;
            for (unsigned j = 0; j < y->count; ++j) if (y->in[j].of == part) {
                y->in[j].of = whole;
                for (unsigned l = 0; l < 4; ++l) if (y->in[j].lane[l] < LANE_0) y->in[j].lane[l] = (uint8_t)(y->in[j].lane[l]+first);
            }
        }
        for (uint32_t k = 0; k < p->results.count; ++k) for (unsigned l = 0; l < p->results.items[k].width; ++l) {
            Ref *r = p->results.items[k].lane+l;
            if (r->of == part) { r->of = whole; r->lane = (uint8_t)(r->lane+first); }
        }
    }
}
/* Whether t gives some lanes of the vector x, which begin with lane first: as a part of it or by the same operation. */
static int is_part_of(const Term *t, const Term *x, unsigned *first) {
    *first = 0;
    if (x->kind == TERM_JOIN) {
        const Term *of = NULL;
        while (*first < 4 && x->in[*first].of != t) ++*first;
        if (*first+t->width > 4 || t->width > 3) return 0;
        for (unsigned l = 0; l < 4; ++l) {
            const Use *u = x->in+l;
            int inner = l >= *first && l < *first+t->width;
            if (u->negative || u->absolute || u->lane[0] != (inner ? l-*first : l) || (inner ? u->of != t : u->of->kind != TERM_INPUT || (of && u->of != of))) return 0;
            if (!inner) of = u->of;
        }
        for (unsigned k = 0; k < t->count; ++k) if (t->in[k].of == of) return 1;
        return 0;
    }
    if (x->kind != t->kind || (x->kind != TERM_MUL && x->kind != TERM_ADD) || t->width > 3) return 0;
    for (; *first+t->width <= 4; ++*first) for (unsigned turn = 0; turn < 2; ++turn) {
        unsigned same = 0;
        for (unsigned k = 0; k < 2; ++k) {
            const Use *a = t->in+k, *b = x->in+(k^turn);
            for (unsigned l = 0; l < t->width; ++l) same += a->of == b->of && a->negative == b->negative && a->absolute == b->absolute && a->lane[l] == b->lane[*first+l];
        }
        if (same == 2*t->width) return 1;
    }
    return 0;
}
/* An output that has the changed lanes of an attribute copies them from the vector that a dot product reads. */
static void share_attributes(Program *p) {
    Trims state = {p,{0}}, *s = &state;
    for (uint32_t i = 0; i < p->results.count; ++i) for (unsigned k = 0; k < p->results.items[i].width; ++k) collect(s,p->results.items[i].lane[k].of);
    for (uint32_t i = 0; i < p->results.count; ++i) {
        Result *r = p->results.items+i;
        for (unsigned l = 0; l < r->width; ++l) {
            const Term *t = r->lane[l].of;
            unsigned first = 0;
            if (term_is_leaf(t) || t->base != BASE_FLOAT || (t->kind != TERM_MUL && t->kind != TERM_ADD && t->kind != TERM_MAD) || term_is_uniform(t)) continue;
            for (uint32_t n = 0; n < s->list.count; ++n) {
                const Term *y = s->list.items[n].term;
                for (unsigned k = 0; k < 2 && y->kind == TERM_DOT && y->lanes == 4; ++k) if (is_whole_use(y->in+k) && !term_is_leaf(y->in[k].of) && is_part_of(t,y->in[k].of,&first)) {
                    r->lane[l].of = y->in[k].of;
                    r->lane[l].lane = (uint8_t)(r->lane[l].lane+first);
                    n = s->list.count-1;
                    break;
                }
            }
        }
    }
}
/* Three rows of a product with a matrix are read from the whole product when another operation reads all four. */
static void share_rows(Program *p) {
    Trims state = {p,{0}}, *s = &state;
    for (uint32_t i = 0; i < p->results.count; ++i) for (unsigned k = 0; k < p->results.items[i].width; ++k) collect(s,p->results.items[i].lane[k].of);
    for (uint32_t i = 0; i < s->list.count; ++i) {
        Term *whole = (Term *)s->list.items[i].term;
        int rows = whole->kind == TERM_JOIN && whole->width == 4 && whole->base == BASE_FLOAT;
        for (unsigned l = 0; l < 4 && rows; ++l) rows = whole->in[l].of->kind == TERM_DOT && !whole->in[l].negative && !whole->in[l].absolute;
        for (uint32_t n = 0; n < s->list.count && rows; ++n) {
            const Term *part = s->list.items[n].term;
            unsigned same = 0;
            if (part == whole || part->kind != TERM_JOIN || part->width > 3) continue;
            while (same < part->width && part->in[same].of == whole->in[same].of && part->in[same].negative == part->in[0].negative && !part->in[same].absolute) ++same;
            if (same < part->width) continue;
            for (uint32_t j = 0; j < s->list.count; ++j) for (unsigned k = 0; k < s->list.items[j].term->count; ++k) {
                Use *u = ((Term *)s->list.items[j].term)->in+k;
                if (u->of != part || (u->absolute && part->in[0].negative)) continue;
                u->of = whole;
                u->negative ^= part->in[0].negative;
            }
        }
        for (uint32_t n = 0; n < p->results.count && rows; ++n) { /* so does an output */
            Result *r = p->results.items+n;
            unsigned same = 0;
            while (same < r->width && r->lane[same].of == whole->in[same].of && !r->lane[same].lane && r->lane[same].negative == r->lane[0].negative && !r->lane[same].absolute) ++same;
            for (unsigned l = 0; l < r->width && same == r->width && same > 1; ++l) { r->lane[l].of = whole; r->lane[l].lane = (uint8_t)l; }
        }
    }
}
/* The value that gives some of these lanes of an attribute new contents, or NULL. All lanes may have the same sign. */
static const Term *changed_lanes(const Use *lanes, unsigned count, const Term **of) {
    const Term *part = NULL;
    *of = NULL;
    for (unsigned l = 0; l < count; ++l) {
        const Use *u = lanes+l;
        if (u->negative != lanes->negative || u->absolute) return NULL;
        if (u->of->kind == TERM_INPUT) {
            if (u->lane[0] != l || u->of->width != 4 || u->of->base != BASE_FLOAT || (*of && *of != u->of)) return NULL;
            *of = u->of;
        } else if (term_is_leaf(u->of) || u->of->base != BASE_FLOAT || (part && part != u->of)) return NULL;
        else part = u->of;
    }
    return *of ? part : NULL;
}
/* Whether lane l of x is what u reads: a changed lane or the same one of the attribute. */
static int has_lane(const Term *x, unsigned l, const Use *u, const Term *of) {
    unsigned first = 0;
    if (u->of == x) return u->lane[0] == l;
    if (x->kind == TERM_JOIN) return x->in[l].of == u->of && x->in[l].lane[0] == u->lane[0] && !x->in[l].negative && !x->in[l].absolute;
    if (x->kind != TERM_MUL && x->kind != TERM_ADD) return 0;
    for (unsigned k = 0; k < 2; ++k) if (u->of == of && x->in[k].of == of && x->in[k].lane[l] == l && !x->in[k].negative && x->in[1-k].lane[l] == (x->kind == TERM_MUL ? LANE_1 : LANE_0)) return 1;
    return u->of != of && is_part_of(u->of,x,&first) && first+u->lane[0] == l;
}
/* The vector of four lanes that begins with these ones: one that is there, or one that is put together for the rows that read its lanes one by one. */
static Term *whole_vector(Program *p, Trims *s, const Use *lanes, unsigned count, const Term *of) {
    for (uint32_t n = 0; n < s->list.count; ++n) {
        Term *x = (Term *)s->list.items[n].term;
        int same = x->width == 4 && x->base == BASE_FLOAT && !term_is_leaf(x) && !term_is_uniform(x);
        for (unsigned l = 0; l < count && same; ++l) same = has_lane(x,l,lanes+l,of);
        if (same) return x;
    }
    for (uint32_t n = 0; n < s->list.count; ++n) {
        Term *row = (Term *)s->list.items[n].term;
        Use *factor[4], in[4];
        uint8_t at[4] = {0};
        unsigned rows = 0, seen = 0;
        for (; rows < 4 && row && (factor[rows] = row_factor(row)) != NULL; row = row->kind == TERM_MAD && !row->in[2].negative && !row->in[2].absolute ? row->in[2].of : NULL) ++rows;
        if (rows < 4 || row) continue;
        memset(in,0,sizeof in);
        for (unsigned l = 0; l < 4; ++l) {
            if (l < count) { in[l].of = lanes[l].of; in[l].lane[0] = lanes[l].lane[0]; }
            else { in[l].of = (Term *)of; in[l].lane[0] = (uint8_t)l; }
        }
        for (unsigned k = 0; k < 4; ++k) for (unsigned l = 0; l < 4; ++l) if (factor[k]->of == in[l].of && factor[k]->lane[0] == in[l].lane[0]) { seen |= 1u<<l; at[k] = (uint8_t)l; }
        if (seen != 15) continue;
        Term *whole = term_make(p,TERM_JOIN,BASE_FLOAT,4,in,4,lanes->of->place);
        for (unsigned k = 0; k < 4; ++k) { factor[k]->of = whole; memset(factor[k]->lane,at[k],4); }
        return whole;
    }
    return NULL;
}
/* Everything that reads a position which has changed in some lanes reads one vector. */
static void share_vectors(Program *p) {
    Trims state = {p,{0}}, *s = &state;
    for (uint32_t i = 0; i < p->results.count; ++i) for (unsigned k = 0; k < p->results.items[i].width; ++k) collect(s,p->results.items[i].lane[k].of);
    for (uint32_t i = 0; i < s->list.count; ++i) {
        const Term *t = s->list.items[i].term, *of;
        if (t->kind != TERM_JOIN || t->width != 3 || t->base != BASE_FLOAT || !changed_lanes(t->in,3,&of)) continue;
        Term *whole = whole_vector(p,s,t->in,3,of);
        for (uint32_t n = 0; n < s->list.count && whole; ++n) for (unsigned k = 0; k < s->list.items[n].term->count; ++k) {
            Use *u = ((Term *)s->list.items[n].term)->in+k;
            if (u->of != t || (u->absolute && t->in[0].negative)) continue;
            u->of = whole;
            u->negative ^= t->in[0].negative;
        }
    }
    for (uint32_t i = 0; i < p->results.count; ++i) {
        Result *r = p->results.items+i;
        Use lanes[4];
        const Term *of;
        if (r->width < 3 || r->first) continue;
        memset(lanes,0,sizeof lanes);
        for (unsigned l = 0; l < r->width; ++l) { lanes[l].of = r->lane[l].of; lanes[l].lane[0] = r->lane[l].lane; lanes[l].negative = r->lane[l].negative; lanes[l].absolute = r->lane[l].absolute; }
        if (!changed_lanes(lanes,r->width,&of) || lanes->negative) continue;
        Term *whole = whole_vector(p,s,lanes,r->width,of);
        for (unsigned l = 0; l < r->width && whole; ++l) { r->lane[l].of = whole; r->lane[l].lane = (uint8_t)l; }
    }
}
void cg_fold_matrices(Program *p) {
    if (!p->cg->fragment && !p->cg->hints.single) { /* which needs a register more at times */
        join_attributes(p);
        share_attributes(p);
        share_vectors(p);
    }
    for (uint32_t i = 0; i < p->results.count; ++i) {
        Result *r = p->results.items+i;
        Term *value[4];
        unsigned l = 0;
        if (r->width != 4) continue;
        for (; l < 4 && !r->lane[l].lane && !r->lane[l].negative && !r->lane[l].absolute && r->lane[l].of->kind == TERM_DOT; ++l) value[l] = r->lane[l].of;
        if (l == 4 && transformed(p,value)) for (l = 0; l < 4; ++l) r->lane[l].of = value[l];
    }
    if (!p->cg->fragment) share_rows(p);
}

void cg_trim(Program *p) {
    Trims state = {p,{0}}, *s = &state;
    static const uint8_t identity[4] = {0,1,2,3};
    for (uint32_t i = 0; i < p->results.count; ++i)
        for (unsigned k = 0; k < p->results.items[i].width; ++k) collect(s,p->results.items[i].lane[k].of);
    for (uint32_t i = 0; i < s->list.count; ++i) {
        Trim *x = s->list.items+i;
        const Term *t = x->term;
        for (unsigned l = 0; l < 4; ++l) {
            unsigned first = term_is_lanewise(t) && l < t->width && !t->wide && !t->taken ? 0 : l;
            for (unsigned k = 0; k < t->count; ++k) if (term_is_lanewise(t) && term_is_spread(t,k)) first = l;
            for (; first < l; ++first) {
                unsigned k = 0;
                while (k < t->count && first_same(s,t->in[k].of,t->in[k].lane[first]) == first_same(s,t->in[k].of,t->in[k].lane[l])) ++k;
                if (k == t->count) break;
            }
            x->same[l] = (uint8_t)first;
        }
    }
    for (uint32_t i = 0; i < p->results.count; ++i) for (unsigned k = 0; k < p->results.items[i].width; ++k)
        need(s,p->results.items[i].lane[k].of,p->results.items[i].lane[k].lane);
    for (uint32_t i = s->list.count; i-- > 0;) {
        const Term *t = s->list.items[i].term;
        unsigned needed = s->list.items[i].needed;
        int cut = t->kind == TERM_JOIN && p->cg->fragment && needed && !(needed & (needed+1u)); /* the lanes behind the last one that is read */
        for (unsigned k = 0; k < t->count; ++k) for (unsigned l = 0; l < term_reads(t); ++l)
            if (cut && !(needed>>k & 1)) continue;
            else if (!term_is_lanewise(t) || s->list.items[i].needed>>l & 1) need(s,t->in[k].of,t->in[k].lane[l]);
    }
    for (uint32_t i = 0; i < s->list.count; ++i) {
        Trim *x = s->list.items+i;
        Term *t = x->term;
        uint8_t kept[4];
        unsigned count = 0, low = 0;
        Use in[4];
        memcpy(kept,identity,4);
        if (term_is_lanewise(t)) {
            unsigned needed = t->wide || t->taken ? (1u<<t->width)-1 : x->needed ? x->needed : 1u;
            while (!(needed>>low & 1)) ++low;
            while (needed>>(low+count) & 1) ++count;
            if (needed>>(low+count)) { low = 0; count = t->width; } /* with a hole, all lanes stay */
            for (unsigned l = 0; l < count; ++l) kept[l] = needed>>(low+l) & 1 ? (uint8_t)(low+l) : x->same[low+l];
            for (unsigned l = 0; l < 4; ++l) x->lane[l] = (uint8_t)(l >= low ? l-low : 0);
            for (unsigned k = 0; k < t->count; ++k) in[k] = moved(s,t->in+k,kept,count);
            x->trimmed = term_test(p,(TermKind)t->kind,t->base,count,in,t->count,t->place,term_part(t));
            x->trimmed->live = (uint8_t)(needed>>low);
            x->trimmed->body = t->body;
            x->trimmed->both = t->both;
            x->trimmed->returned = t->returned;
            if (count == 1 && t->width > 1) x->trimmed->alike = 1;
            for (unsigned k = 0; k < t->count; ++k) if (count == 1 && t->width > 1 && (t->narrow || in[k].of->width > 1)) x->trimmed->narrow = 1;
        } else {
            memcpy(x->lane,identity,4);
            for (unsigned k = 0; k < t->count; ++k) in[k] = moved(s,t->in+k,identity,term_reads(t));
            if (t->kind == TERM_JOIN && p->cg->fragment && x->needed && x->needed < (1u<<t->width)-1 && !(x->needed & (x->needed+1u))) { /* the lanes behind the last one that is read */
                while (x->needed>>count & 1) ++count;
                int whole = 1;
                for (unsigned k = 0; k < count; ++k) whole = whole && in[k].of == in[0].of && in[k].of->kind != TERM_LITERAL && !in[k].negative && !in[k].absolute;
                if (whole) { /* one value has all of them */
                    x->trimmed = in[0].of;
                    for (unsigned k = 0; k < 4; ++k) x->lane[k] = k < count ? in[k].lane[0] : 0;
                } else x->trimmed = term_make(p,TERM_JOIN,t->base,count,in,count,t->place);
                continue;
            }
            x->trimmed = t->kind == TERM_SAMPLE ? term_sample(p,t,in,t->count) : term_test(p,(TermKind)t->kind,t->base,t->kind == TERM_DOT ? t->lanes : t->width,in,t->count,t->place,term_part(t));
        }
        if (!x->trimmed->sequence) x->trimmed->sequence = t->sequence;
    }
    for (uint32_t i = 0; i < p->results.count; ++i) for (unsigned k = 0; k < p->results.items[i].width; ++k) {
        Ref *r = p->results.items[i].lane+k;
        const Trim *x = find_trim(s,r->of);
        if (x) { r->lane = x->lane[x->same[r->lane]]; r->of = x->trimmed; }
    }
}
