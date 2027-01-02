#include "terms.h"
#include <string.h>

/* The algebra of -O3. Sums and products are brought into one order, products
 * are distributed over sums of a uniform and a varying part, common factors are
 * taken out and uniform operands meet, so that the secondary program computes
 * them. The terms become items for that, with signs, swizzles and differences
 * of their own, and return with their products joined into sums. */

typedef enum {
    ITEM_LEAF = TERM_KINDS, ITEM_NUMBER, ITEM_NEGATE, ITEM_ABSOLUTE,
    ITEM_SWIZZLE,   /* lanes of one vector */
    ITEM_SPLAT,     /* one lane in all places */
    ITEM_SUBTRACT,
    ITEM_CONVERT,   /* between floats and halves, which are not computed together */
    ITEM_OUTPUT
} ItemKind;

/* Items of these classes come first in a sum or product. */
enum { CLASS_NONE, CLASS_DIFFERENCE, CLASS_SUM };
/* Inputs of less than four lanes come late, in the order of their declaration. */
enum { RANK_PAIR, RANK_VALUE, RANK_PART, RANK_RECIPROCAL, RANK_BUILT, RANK_ARGUMENT, RANK_SUM, RANK_NUMBER };
enum { LATE = 1u<<24, BUCKETS = 256 };

typedef struct Item Item;
struct Item {
    uint8_t op, width, count, uniform, class, base;
    uint8_t lane[4];
    uint8_t numbered, listed, fresh, apart;
    uint8_t read;           /* lanes that anything reads */
    uint8_t gathers;        /* put together from the same operations on all four lanes */
    uint8_t joined;         /* put together from the operations of three lanes and of the last one */
    uint8_t merged;         /* one operation of the two lanes of a coordinate */
    uint8_t nested;         /* the same inside of a coordinate */
    uint8_t gathered;       /* as in Term */
    uint8_t wide;           /* equal lanes are computed in all places */
    uint8_t narrow;         /* a dot product that has one lane for all places */
    uint8_t flips;          /* as in Term */
    uint8_t twin;           /* one of the two products that a distributed factor gave */
    uint8_t alike;          /* one lane of an operation of vectors whose lanes are equal */
    uint8_t both, returned, difference; /* as in Term */
    Part part;
    uint8_t kept;           /* lanes that are not merged */
    uint8_t tested;         /* what a discard has read */
    uint8_t taken;          /* as in Term */
    uint8_t alone;          /* a sum of two rows that does not join the products in them */
    uint8_t minus;          /* of the product with the negative term of a distributed difference: one more than the place of that term */
    uint8_t selected;       /* its lanes were selected in its operands: it counts as a value and not as an operation. 2 for repeated lanes */
    uint8_t copied_last;         /* a row whose last lane is copied behind the operation that gives the others */
    uint8_t torn;           /* lanes of a changed variable or a constructor, a computed value to the SDK */
    uint32_t body;
    uint32_t late;          /* LATE for the bodies of library functions */
    uint32_t id, sub;       /* order of the source */
    uint16_t arm;           /* the part of the program that has read it first */
    uint32_t place;
    uint32_t bits[4];       /* of a number */
    Item *in[4];
    Term *leaf;
    uint32_t uses, seen, done;
    uint32_t bases;         /* those with which the search for texels has come here */
    Item *to;               /* what the pass with the stamp done made of it */
    Item *next;             /* in the same bucket */
    Use value;              /* the term it became */
};
typedef LIST(Item *) Items;
typedef struct { const Item *item; uint16_t arm; uint32_t id; } Again;

typedef struct {
    Program *p;
    Cg *cg;
    Item *table[BUCKETS];
    uint32_t next, sub, stamp;
    uint32_t factors;       /* of normalized vectors so far */
    uint32_t late;
    Items roots;
    Items put_off;          /* variables that only blocks have read so far */
    LIST(Again) again;      /* variables in values of a selection and bodies of statements that other ones have read before */
    unsigned arm;           /* the part of the program whose operands are numbered or ordered */
    uint8_t *reads;         /* lanes of the inputs that anything reads */
    int tests;              /* whether anything is discarded */
} Rewrite;

static float as_float(uint32_t bits) { float f; memcpy(&f,&bits,sizeof f); return f; }
static uint32_t as_bits(float f) { uint32_t bits; memcpy(&bits,&f,sizeof bits); return bits; }

static int is_number(const Item *x) { return x->op == ITEM_NUMBER; }
static int is_value(const Item *x, float v);
/* A maximum with zero, a square and the product of a vector with itself have no sign that has to be removed. */
static int never_negative(const Item *x) {
    while (x->op == ITEM_SWIZZLE || x->op == ITEM_SPLAT) x = x->in[0];
    if (x->op == TERM_MAX) return is_value(x->in[0],0) || is_value(x->in[1],0);
    return x->count == 2 && (x->op == TERM_MUL || x->op == TERM_DOT) && x->in[0] == x->in[1];
}
static int is_value(const Item *x, float v) {
    if (!is_number(x)) return 0;
    for (unsigned i = 0; i < x->width; ++i) if (as_float(x->bits[i]) != v) return 0;
    return 1;
}
static int is_chain(unsigned op) { return op == TERM_ADD || op == TERM_MUL || op == TERM_MIN || op == TERM_MAX; }
static int is_sum(unsigned op) { return op == TERM_ADD || op == ITEM_SUBTRACT; }
static int is_single(const Item *x) { return x->uses <= 1; }
/* A texel is a computed value, it is converted from halves. */
static int is_query(const Item *x) { return x->op == TERM_SAMPLE || (x->op == ITEM_LEAF && x->leaf->kind == TERM_QUERY); }

/* Uniforms become halves in the secondary program, other values where they are read. */
static int is_packed(const Item *x) { return x->op == ITEM_CONVERT && x->uniform && x->base == BASE_HALF; }

/* Items -------------------------------------------------------------------- */

static Item *new_item(Rewrite *r, unsigned op, unsigned width, Item *const *in, unsigned count) {
    Item *x = NEW(r->cg,Item);
    x->op = (uint8_t)op;
    x->width = (uint8_t)width;
    x->count = (uint8_t)count;
    x->uniform = 1;
    x->late = r->late;
    for (unsigned k = 0; k < count; ++k) {
        x->in[k] = in[k];
        x->uniform = x->uniform && in[k]->uniform;
        x->base = in[k]->base;
        if (in[k]->place > x->place) x->place = in[k]->place;
    }
    return x;
}
/* The same item with other operands. */
static Item *with(Rewrite *r, const Item *of, Item *const *in) {
    Item *x = NEW(r->cg,Item);
    *x = *of;
    if (of->count) x->uniform = of->op != ITEM_OUTPUT;
    x->uses = x->seen = x->done = 0;
    x->to = x->next = NULL;
    x->value.of = NULL;
    for (unsigned k = 0; k < of->count; ++k) { x->in[k] = in[k]; x->uniform = x->uniform && in[k]->uniform; }
    return x;
}
static Item *two(Rewrite *r, unsigned op, Item *a, Item *b, const Item *place) {
    Item *in[2] = {a,b}, *x = new_item(r,op,a->width > b->width ? a->width : b->width,in,2);
    x->id = place->id;
    x->sub = place->sub;
    x->place = place->place;
    x->late = place->late;
    x->base = place->base;
    x->difference = is_sum(op) && place->difference;
    if (op == TERM_MUL && place->op == TERM_MUL) x->twin = place->twin;
    return x;
}
/* A new item that belongs to the operation at place. */
static Item *part(Rewrite *r, unsigned op, Item *a, Item *b, const Item *place) {
    Item *x = two(r,op,a,b,place);
    x->sub = ++r->sub;
    return x;
}

static uint32_t mix(uint32_t h, uintptr_t v) { return (h^(uint32_t)(v ^ v>>7))*16777619u; }
static int same_node(const Item *a, const Item *b, int exact) {
    if (a->op != b->op || a->width != b->width || a->count != b->count || a->leaf != b->leaf || a->base != b->base || a->body != b->body || a->difference != b->difference || a->part.when != b->part.when || a->part.flags != b->part.flags || a->part.flag != b->part.flag) return 0;
    if (a->op == ITEM_NUMBER) return !memcmp(a->bits,b->bits,a->width*sizeof *a->bits);
    if (a->flips != b->flips) return 0;
    if (a->op == ITEM_SWIZZLE && (memcmp(a->lane,b->lane,a->width) || a->torn != b->torn)) return 0;
    if (a->op == ITEM_CONVERT && a->torn != b->torn) return 0;
    if (!exact && is_chain(a->op) && a->in[0] == b->in[1] && a->in[1] == b->in[0]) return 1;
    for (unsigned k = 0; k < a->count; ++k) if (a->in[k] != b->in[k]) return 0;
    return 1;
}
/* An equal item that is known already, or x. */
static Item *shared(Rewrite *r, Item *x, int exact) {
    uint32_t h = mix(2166136261u,(uintptr_t)x->op<<8|x->width);
    uintptr_t sum = 0;
    for (unsigned k = 0; k < x->count; ++k) sum += (uintptr_t)x->in[k]>>4;
    h = mix(mix(h,sum),(uintptr_t)x->leaf>>4);
    if (x->op == ITEM_NUMBER) for (unsigned i = 0; i < x->width; ++i) h = mix(h,x->bits[i]);
    Item **bucket = r->table+(h ^ h>>16)%BUCKETS;
    for (Item *y = *bucket; y; y = y->next) if (same_node(x,y,exact)) {
        if (x->late < y->late) y->late = x->late;
        return y;
    }
    x->next = *bucket;
    return *bucket = x;
}
static void forget(Rewrite *r) { memset(r->table,0,sizeof r->table); }

static Item *number(Rewrite *r, unsigned base, const uint32_t *bits, unsigned width) {
    Item *x = new_item(r,ITEM_NUMBER,width,NULL,0);
    x->base = (uint8_t)base;
    memcpy(x->bits,bits,width*sizeof *bits);
    return x;
}
static Item *constant(Rewrite *r, const Item *like, float v) {
    uint32_t bits[4];
    for (unsigned i = 0; i < 4; ++i) bits[i] = as_bits(v);
    return number(r,like->base,bits,like->width);
}

static float compute(unsigned op, float a, float b) {
    switch (op) {
    case TERM_ADD: return a+b;
    case ITEM_SUBTRACT: return a-b;
    case TERM_MUL: return a*b;
    case TERM_MIN: return a < b ? a : b;
    default: return a > b ? a : b;
    }
}
static Item *calculate(Rewrite *r, unsigned op, const Item *a, const Item *b) {
    unsigned width = a->width > b->width ? a->width : b->width;
    uint32_t bits[4];
    for (unsigned i = 0; i < width; ++i) bits[i] = as_bits(compute(op,as_float(a->bits[a->width > 1 ? i : 0]),as_float(b->bits[b->width > 1 ? i : 0])));
    return number(r,a->base,bits,width);
}
static Item *negated_number(Rewrite *r, const Item *x) {
    uint32_t bits[4];
    for (unsigned i = 0; i < x->width; ++i) bits[i] = x->bits[i] ^ 0x80000000u;
    return number(r,x->base,bits,x->width);
}

/* A product with a sum of a varying and a uniform is distributed first, which hides a literal behind it. */
static int is_distributed(const Item *x) {
    if (x->op != TERM_MUL) return 0;
    for (unsigned k = 0; k < 2; ++k) {
        const Item *s = x->in[k], *other = x->in[1-k];
        if (!is_sum(s->op) || s->selected || s->in[0]->uniform == s->in[1]->uniform) continue;
        const Item *u = s->in[s->in[0]->uniform ? 0 : 1];
        return is_number(u) ? !is_number(other) : !other->uniform;
    }
    return 0;
}
/* An operation of the source after the identities. Literals of nested sums and products become one. */
static Item *simplified(Rewrite *r, Item *x) {
    Item *a = x->in[0], *b = x->count > 1 ? x->in[1] : NULL;
    if (x->op == ITEM_NEGATE) return a->op == ITEM_NEGATE ? a->in[0] : is_number(a) ? shared(r,negated_number(r,a),0) : shared(r,x,0);
    if (x->op == TERM_RCP && a->op == TERM_RCP) return a->in[0];
    if (x->op == ITEM_SPLAT && is_number(a)) {
        uint32_t bits[4];
        for (unsigned i = 0; i < 4; ++i) bits[i] = a->bits[0];
        return shared(r,number(r,a->base,bits,x->width),0);
    }
    if (!is_chain(x->op) && x->op != ITEM_SUBTRACT) return shared(r,x,0);
    if (is_number(a) && is_number(b)) return shared(r,calculate(r,x->op,a,b),0);
    if (x->op == ITEM_SUBTRACT) {
        if (is_value(b,0)) return a;
        if (is_value(a,0)) {
            Item *n = new_item(r,ITEM_NEGATE,x->width,&b,1);
            n->place = x->place;
            return simplified(r,n);
        }
        if (b->op == ITEM_NEGATE) {
            Item *n = two(r,TERM_ADD,a,b->in[0],x);
            return simplified(r,n);
        }
        return shared(r,x,0);
    }
    for (unsigned k = 0; k < 2; ++k) {
        Item *u = x->in[k], *v = x->in[1-k];
        if (x->op == TERM_MUL && is_value(v,0)) return v;
        if ((x->op == TERM_MUL && is_value(v,1)) || (x->op == TERM_ADD && is_value(v,0))) return u;
    }
    if (x->op == TERM_MUL || (x->op == TERM_ADD && !x->difference)) for (unsigned k = 0; k < 2; ++k) {
        Item *u = x->in[k], *v = x->in[1-k];
        if (!is_number(v) || u->op != x->op || u->in[0]->op == x->op || u->in[1]->op == x->op) continue;
        unsigned c = !is_number(u->in[0]);
        if (!is_number(u->in[c]) || (x->op == TERM_ADD && is_distributed(u->in[1-c]))) continue;
        Item *in[2];
        in[c] = shared(r,calculate(r,x->op,u->in[c],v),0);
        in[1-c] = u->in[1-c];
        return simplified(r,two(r,x->op,in[0],in[1],x));
    }
    return shared(r,x,0);
}

/* From terms --------------------------------------------------------------- */

static Item *load_term(Rewrite *r, Term *t);

static Item *converted(Rewrite *r, Item *x, unsigned base) {
    x = new_item(r,ITEM_CONVERT,x->width,&x,1);
    x->base = (uint8_t)base;
    return shared(r,x,0);
}
static int has_constant_lane(const Item *x);
static Item *arranged_row(Rewrite *r, Item *const *from);
static Item *register_of(Item *x, uint8_t *lane);
static Item *lane_of(Rewrite *r, Item *x, unsigned i);
static uint8_t selector_of(const Item *x);
/* The lanes of a uniform beside constants are converted, the constants are lanes of the operand. */
static Item *convert_lanes(Rewrite *r, const Item *x, unsigned base) {
    uint8_t from[4] = {0}, at[4] = {0};
    unsigned n = 0;
    for (unsigned l = 0; l < x->width; ++l) {
        unsigned k = 0;
        if (x->lane[l] > LANE_W) { at[l] = x->lane[l]; continue; }
        while (k < n && from[k] != x->lane[l]) ++k;
        if (k == n) from[n++] = x->lane[l];
        at[l] = (uint8_t)k;
    }
    Item *y = x->in[0];
    int whole = n == y->width;
    for (unsigned l = 0; l < n; ++l) whole = whole && from[l] == l;
    if (!whole) {
        y = new_item(r,ITEM_SWIZZLE,n,&y,1);
        memcpy(y->lane,from,4);
        y = shared(r,y,0);
    }
    y = converted(r,y,base);
    y = new_item(r,ITEM_SWIZZLE,x->width,&y,1);
    y->base = (uint8_t)base;
    memcpy(y->lane,at,4);
    return shared(r,y,0);
}
/* Three lanes of a uniform and a constant that the hardware lacks. */
static Item *constant_row(Rewrite *r, const Item *x) {
    Item *lane[4], *of = NULL;
    uint8_t place[4], first = 0;
    if (x->op != TERM_JOIN || x->width != 4 || !is_number(x->in[3]) || selector_of(x->in[3])) return NULL;
    for (unsigned l = 0; l < 3; ++l) {
        Item *y = register_of(x->in[l],place+l);
        if (!y || (l && y != of)) return NULL;
        of = y;
        if (!l) first = place[0];
    }
    int same = place[1] == first && place[2] == first;
    Item *y = of;
    if (same) y = x->in[0];
    else if (of->width != 3 || first || place[1] != 1 || place[2] != 2) {
        y = new_item(r,ITEM_SWIZZLE,3,&of,1);
        memcpy(y->lane,place,3);
        y = shared(r,y,0);
    }
    y = converted(r,y,BASE_HALF);
    for (unsigned l = 0; l < 3; ++l) lane[l] = lane_of(r,y,l);
    lane[3] = shared(r,number(r,BASE_HALF,x->in[3]->bits,1),0);
    y = new_item(r,TERM_JOIN,4,lane,4);
    y->base = BASE_HALF;
    y->place = x->place;
    return shared(r,y,0);
}
/* Lanes of one uniform and constants that the hardware has. Other rows are returned as they are. */
static Item *selected_row(Rewrite *r, Item *x) {
    Item *of = NULL;
    uint8_t lane[4] = {0};
    if (x->op != TERM_JOIN) return x;
    for (unsigned l = 0; l < x->width; ++l) {
        if (is_number(x->in[l])) lane[l] = selector_of(x->in[l]);
        if (lane[l]) continue;
        Item *y = register_of(x->in[l],lane+l);
        if (!y || (of && y != of)) return x;
        of = y;
    }
    if (!of) return x;
    Item *y = new_item(r,ITEM_SWIZZLE,x->width,&of,1);
    memcpy(y->lane,lane,4);
    return shared(r,y,0);
}
/* An operand of an operation on numbers of the given base. */
static Item *load_use(Rewrite *r, const Use *u, unsigned width, int flip, unsigned base) {
    uint32_t bits[4];
    unsigned known = 0, same = 1, plain = width == u->of->width;
    Item *x;
    for (unsigned i = 0; i < width; ++i) {
        known += (unsigned)term_constant(u,i,bits+i);
        same = same && u->lane[i] == u->lane[0];
        plain = plain && u->lane[i] == i;
    }
    if (known == width) {
        if (flip) for (unsigned i = 0; i < width; ++i) bits[i] ^= 0x80000000u;
        return shared(r,number(r,base,bits,width),0);
    }
    Item *row = NULL;
    x = load_term(r,u->of);
    int convert = x->base != base && !is_query(x), late = convert && x->uniform; /* uniforms are packed when their lanes are arranged */
    int built = u->torn == 2 && plain && width > 1 && r->cg->fragment; /* a constructor is a computed value */
    if (convert && !late) {
        x = new_item(r,ITEM_CONVERT,x->width,&x,1);
        x->base = (uint8_t)base;
        x->torn = (uint8_t)built;
        x = shared(r,x,0);
    } else if (built && !convert && is_query(x)) {
        x = new_item(r,ITEM_SWIZZLE,width,&x,1);
        for (unsigned i = 0; i < width; ++i) x->lane[i] = (uint8_t)i;
        x->torn = 1;
        x = shared(r,x,0);
    }
    if (!plain && (u->of->width > 1 || !same)) {
        int one = same && !(u->selected && u->of->width > 1);
        Item *y = new_item(r,ITEM_SWIZZLE,one ? 1 : width,&x,1);
        memcpy(y->lane,u->lane,4);
        y->torn = u->torn && r->cg->fragment && u->lane[0] != LANE_X;
        x = shared(r,y,0);
    }
    if (late && r->cg->fragment && u->torn != 3 && base == BASE_HALF) x = selected_row(r,x);
    if (late && r->cg->fragment && u->torn != 3 && base == BASE_HALF && has_constant_lane(x)) x = convert_lanes(r,x,base);
    else if (late && r->cg->fragment && u->torn != 3 && base == BASE_HALF && (row = constant_row(r,x)) != NULL) x = row;
    else if (late) {
        row = r->cg->fragment && u->torn != 3 && base == BASE_HALF && x->op == TERM_JOIN && x->width == 4 && x->uniform ? arranged_row(r,x->in) : NULL;
        x = row ? row : converted(r,x,base);
        if (r->cg->fragment && u->torn != 3 && (row || x->in[0]->op == TERM_JOIN) && !x->torn) { /* and so is a row of converted parts */
            x = with(r,x,x->in);
            x->torn = 1;
            x = shared(r,x,0);
        }
    }
    if (x->width == 1 && width > 1) x = shared(r,new_item(r,ITEM_SPLAT,width,&x,1),0);
    if (u->absolute && !never_negative(x)) x = shared(r,new_item(r,ITEM_ABSOLUTE,width,&x,1),0);
    if (u->negative ^ flip) x = simplified(r,new_item(r,ITEM_NEGATE,width,&x,1));
    return x;
}

/* The first lookup of its kind stands for the sampler. */
static Term *kind_of(const Rewrite *r, Term *t) {
    for (uint32_t i = 0; i < r->p->terms.count; ++i) {
        Term *x = r->p->terms.items[i];
        if (x->kind == TERM_SAMPLE && x->leaf == t->leaf && x->lookup == t->lookup && x->shadowed == t->shadowed && x->lanes == t->lanes && x->base == t->base && x->part == t->part) return x;
    }
    return t;
}
static Item *load_term(Rewrite *r, Term *t) {
    Item *in[4], *x;
    if (t->item) return t->item;
    if (term_is_leaf(t)) {
        x = new_item(r,ITEM_LEAF,t->width,NULL,0);
        x->uniform = t->kind == TERM_UNIFORM;
        x->base = t->base;
        x->place = t->place;
        x->leaf = t;
    } else {
        unsigned op = t->kind;
        for (unsigned k = 0; k < t->count; ++k) {
            int flip = t->kind == TERM_ADD && k == 1 && t->in[1].negative;
            if (flip) op = ITEM_SUBTRACT;
            in[k] = load_use(r,t->in+k,t->kind == TERM_SAMPLE && k ? 1 : term_reads(t),flip,t->kind == TERM_SAMPLE ? BASE_FLOAT : (t->kind == TERM_JOIN && t->in[k].of->kind != TERM_LITERAL) || term_is_mask(t->in[k].of) || t->kind == TERM_SHADOW ? t->in[k].of->base : t->base);
        }
        r->late = t->late*LATE;
        x = new_item(r,op,t->width,in,t->count);
        x->place = t->place;
        x->base = t->base;
        if (t->kind == TERM_SAMPLE) x->leaf = kind_of(r,t);
        x->body = t->body;
        x->both = t->both;
        x->returned = t->returned;
        x->part = term_part(t);
        x->difference = t->difference;
        r->late = 0;
    }
    return t->item = shared(r,x,0);
}

/* Passes ------------------------------------------------------------------- */

static void start_pass(Rewrite *r) { ++r->stamp; }
static Item *known(const Rewrite *r, const Item *x) { return x->done == r->stamp ? x->to : NULL; }
static Item *finish(const Rewrite *r, Item *x, Item *to) { x->done = r->stamp; return x->to = to; }

static void count_item(Rewrite *r, Item *x) {
    if (x->seen == r->stamp) return;
    x->seen = r->stamp;
    for (unsigned k = 0; k < x->count; ++k) if (x->in[k]->seen != r->stamp) x->in[k]->uses = 0;
    for (unsigned k = 0; k < x->count; ++k) {
        count_item(r,x->in[k]);
        x->in[k]->uses += 1u+(x->difference && is_sum(x->in[k]->op));
    }
}
static void clear_uses(Rewrite *r, Item *x) {
    if (x->seen == r->stamp) return;
    x->seen = r->stamp;
    x->uses = 0;
    for (unsigned k = 0; k < x->count; ++k) clear_uses(r,x->in[k]);
}
static void count_uses(Rewrite *r) {
    ++r->stamp;
    for (uint32_t i = 0; i < r->roots.count; ++i) clear_uses(r,r->roots.items[i]);
    ++r->stamp;
    for (uint32_t i = 0; i < r->roots.count; ++i) {
        count_item(r,r->roots.items[i]);
        r->roots.items[i]->uses = 1;
    }
}

typedef Item *(*Pass)(Rewrite *r, Item *x);
static void run(Rewrite *r, Pass pass) {
    start_pass(r);
    for (uint32_t i = 0; i < r->roots.count; ++i) r->roots.items[i] = pass(r,r->roots.items[i]);
}
static int unchanged(const Item *x, Item *const *in) {
    for (unsigned k = 0; k < x->count; ++k) if (x->in[k] != in[k]) return 0;
    return 1;
}

/* Literals go last, whole variables behind parts and computed values. */
static unsigned weight(const Item *x) {
    if (x->op == ITEM_SPLAT && is_packed(x->in[0]) && x->in[0]->in[0]->op == ITEM_LEAF) x = x->in[0]; /* one converted lane is as good as a converted vector */
    if (is_packed(x) && x->in[0]->op == ITEM_SWIZZLE && x->in[0]->in[0]->op == ITEM_LEAF) return 1;
    return is_number(x) ? 0 : (x->op == ITEM_LEAF && !is_query(x)) || (is_packed(x) && x->in[0]->op == ITEM_LEAF) ? 1 : 2;
}
/* Among operations of the secondary program a converted uniform keeps its place. */
static int is_ahead(const Rewrite *r, const Item *x, Item *const *in) {
    if (x->count != 2 || !r->cg->fragment || x->base != BASE_HALF || !in[1]->uniform) return 0;
    const Item *a = in[0]->op == ITEM_SPLAT ? in[0]->in[0] : in[0], *b = in[1]->op == ITEM_SPLAT ? in[1]->in[0] : in[1];
    return is_packed(a) && (is_chain(b->op) || b->op == ITEM_SUBTRACT);
}
/* One value in all lanes or its reciprocal, and the same with another number of lanes. */
static int is_one_value(const Item *x) { return x->op == ITEM_SPLAT || (x->op == TERM_RCP && x->in[0]->op == ITEM_SPLAT); }
static Item *one_value(Rewrite *r, const Item *x, unsigned width) {
    if (x->op == ITEM_SPLAT) return new_item(r,ITEM_SPLAT,width,x->in,1);
    Item *y = shared(r,new_item(r,ITEM_SPLAT,width,x->in[0]->in,1),0);
    y = with(r,x,&y);
    y->width = (uint8_t)width;
    return y;
}
/* The lanes of an operand that x selects from an operation. */
static Item *lanes_of(Rewrite *r, Item *of, const Item *x) {
    if (is_one_value(of)) return one_value(r,of,x->width);
    if (is_number(of)) {
        uint32_t bits[4] = {0};
        for (unsigned l = 0; l < x->width; ++l) bits[l] = of->bits[x->lane[l]];
        return number(r,of->base,bits,x->width);
    }
    Item *y = new_item(r,ITEM_SWIZZLE,x->width,of->op == ITEM_SWIZZLE ? of->in : &of,1);
    for (unsigned l = 0; l < x->width; ++l) y->lane[l] = of->op == ITEM_SWIZZLE ? of->lane[x->lane[l]] : x->lane[l];
    return y;
}
/* Lanes that are selected from an operation of a vector and one value are selected in the vector instead. */
static Item *select_before(Rewrite *r, Item *x) {
    Item *in[4], *y = known(r,x), *of = x->count ? x->in[0] : NULL, *v = NULL;
    if (y) return y;
    unsigned plain = 1, k = 0, again = 0;
    if (x->op == ITEM_SWIZZLE && x->width > 1 && x->base == BASE_FLOAT && is_single(of) && !has_constant_lane(x) && (is_chain(of->op) || of->op == ITEM_SUBTRACT)) {
        k = is_number(of->in[1]) || (of->op != ITEM_SUBTRACT && is_one_value(of->in[1]));
        for (unsigned l = 0; l < x->width; ++l) plain = plain && x->lane[l] == l;
        for (unsigned l = 1; l < x->width; ++l) for (unsigned i = 0; i < l; ++i) again |= x->lane[i] == x->lane[l];
        if (is_one_value(of->in[k]) || (is_number(of->in[k]) && is_value(of->in[k],as_float(of->in[k]->bits[0])))) v = of->in[1-k];
        if (plain || (v && (is_one_value(v) || is_number(v) || (v->count == 2 && v->op != of->op)))) v = NULL;
    }
    if (x->op == ITEM_SWIZZLE && x->width > 1 && x->width < of->width && x->base == BASE_FLOAT && is_single(of) && (is_chain(of->op) || of->op == ITEM_SUBTRACT)) { /* the first lanes are computed alone */
        unsigned ascending = x->lane[x->width-1] <= LANE_W;
        for (unsigned l = 1; l < x->width; ++l) ascending = ascending && x->lane[l] > x->lane[l-1];
        for (unsigned i = 0; i < 2; ++i) if (is_one_value(of->in[i]) && of->in[1-i]->count == 2 && of->in[1-i]->op != of->op) ascending = 0;
        if (ascending) {
            for (unsigned i = 0; i < 2; ++i) in[i] = select_before(r,shared(r,lanes_of(r,of->in[i],x),0));
            y = two(r,of->op,in[0],in[1],of);
            y->width = x->width;
            return finish(r,x,shared(r,y,0));
        }
    }
    if (v) {
        uint32_t bits[4]; /* all lanes of the number are the same, but it may have less than the result */
        for (unsigned l = 0; l < 4; ++l) bits[l] = of->in[k]->bits[0];
        in[k] = is_number(of->in[k]) ? number(r,of->in[k]->base,bits,x->width) : one_value(r,of->in[k],x->width);
        in[1-k] = new_item(r,ITEM_SWIZZLE,x->width,v->op == ITEM_SWIZZLE ? v->in : &v,1);
        for (unsigned l = 0; l < x->width; ++l) in[1-k]->lane[l] = v->op == ITEM_SWIZZLE ? v->lane[x->lane[l]] : x->lane[l];
        for (unsigned i = 0; i < 2; ++i) in[i] = select_before(r,shared(r,in[i],0));
        y = two(r,of->op,in[0],in[1],of);
        y->width = x->width;
        y->selected = again ? 2 : 1;
        return finish(r,x,shared(r,y,0));
    }
    if (!x->count) return finish(r,x,x);
    for (unsigned i = 0; i < x->count; ++i) in[i] = select_before(r,x->in[i]);
    return finish(r,x,unchanged(x,in) ? x : shared(r,with(r,x,in),0));
}

static Item *commute(Rewrite *r, Item *x) {
    Item *in[4] = {NULL}, *y = known(r,x);
    unsigned op = x->op;
    if (y) return y;
    for (unsigned k = 0; k < x->count; ++k) in[k] = commute(r,x->in[k]);
    if (op == ITEM_SUBTRACT && is_number(in[1])) { op = TERM_ADD; in[1] = shared(r,negated_number(r,in[1]),0); }
    int lanes = x->count == 2 && x->width == 1 && x->base == BASE_HALF && r->cg->fragment && is_packed(in[0]) && !is_number(in[0]) && in[1]->op == ITEM_SWIZZLE; /* single lanes stay as they are */
    if (is_chain(op) && !lanes && !is_ahead(r,x,in) && weight(in[0]) < weight(in[1])) { y = in[0]; in[0] = in[1]; in[1] = y; }
    y = with(r,x,in);
    y->op = (uint8_t)op;
    return finish(r,x,x->count ? simplified(r,y) : shared(r,y,0));
}

static void number_items(Rewrite *r, Item *x);
static void number_item(Rewrite *r, Item *x);
/* A varying or uniform, or lanes of one. */
static int is_variable(const Item *x) {
    while (x->op == ITEM_SWIZZLE || x->op == ITEM_SPLAT) x = x->in[0];
    return x->op == ITEM_LEAF && !is_query(x);
}
/* Every part of the program reads variables on its own unless one around it has done so before. */
static unsigned part_of(const Rewrite *r, const Item *x) { return x->place < r->p->graph->nodes.count ? r->p->graph->nodes.items[x->place].arm : 0; }
static uint32_t number_in(const Rewrite *r, const Item *x, unsigned arm) {
    for (uint32_t i = 0; i < r->again.count; ++i) if (r->again.items[i].item == x && cg_surrounds(r->p->graph,r->again.items[i].arm,arm)) return r->again.items[i].id;
    return x->id;
}
/* Whether one lane decides for a vector. */
static int is_masked(const Item *x) {
    return x->op >= TERM_IF_EQ && x->op <= TERM_IF_LE && (x->width > 1 ? x->in[0]->op == ITEM_SPLAT || x->in[0]->width == 1 : x->in[0]->op >= TERM_MASK_EQ && x->in[0]->op <= TERM_MASK_GE);
}
/* The first lane and the lower half of a variable are numbered with it. */
static void number_items(Rewrite *r, Item *x) {
    unsigned outer = r->arm;
    if (x->op != ITEM_LEAF && x->op != ITEM_SWIZZLE && x->op != ITEM_SPLAT && x->place && x->place < r->p->graph->nodes.count) r->arm = r->p->graph->nodes.items[x->place].arm;
    if (!x->numbered) { x->arm = (uint16_t)r->arm; number_item(r,x); }
    else if (is_variable(x) && !cg_surrounds(r->p->graph,x->arm,r->arm) && number_in(r,x,r->arm) == x->id) *PUSH(r->cg,r->again) = (Again){x,(uint16_t)r->arm,++r->next+x->late};
    r->arm = outer;
}
static void number_item(Rewrite *r, Item *x) {
    if (x->late == 2*LATE && x->op == TERM_RSQ) { /* the last factor is the first one of them */
        number_items(r,x->in[0]->in[0]);
        x->numbered = x->in[0]->numbered = 1;
        x->id = x->in[0]->id = 3u*LATE-++r->factors;
        return;
    }
    if (x->op == ITEM_SPLAT && x->in[0]->late == 2*LATE && x->in[0]->op == TERM_RSQ) {
        number_items(r,x->in[0]);
        x->numbered = 1;
        x->id = x->in[0]->id;
        return;
    }
    unsigned turn = x->op == ITEM_SUBTRACT && !is_ahead(r,x,x->in) && weight(x->in[0]) < weight(x->in[1]);
    /* The arguments of an interpolation are met in their order, the weight behind the second value. */
    if (x->late && x->op == TERM_MUL && x->in[1]->op == ITEM_SUBTRACT && x->in[1]->late && x->in[0]->op != ITEM_SUBTRACT && x->in[1]->in[0]->op != ITEM_LEAF) number_items(r,x->in[1]->in[0]);
    for (unsigned k = 0; k < x->count; ++k) {
        Item *in = x->in[k^turn];
        if (r->cg->fragment && k && x->width == 1 && is_masked(x) && x->base == BASE_FLOAT && in->op == ITEM_SWIZZLE && in->in[0]->op == ITEM_LEAF && !is_query(in->in[0]) && !in->in[0]->numbered) { /* a block of its own */
            *PUSH(r->cg,r->put_off) = in;
            continue;
        }
        /* The body of a library function reads whole variables where it uses them. */
        if (x->late && !in->numbered && in->op == ITEM_LEAF && (r->cg->fragment || in->width == 4) && !is_query(in)) in->late = x->late;
        if (r->cg->fragment && x->op == ITEM_SPLAT && in->op == ITEM_SWIZZLE && in->lane[0] <= LANE_W) in = in->in[0]; /* the lane itself has not been read yet */
        number_items(r,in);
    }
    x->numbered = 1;
    x->id = is_masked(x) ? 3u*LATE+ ++r->next : ++r->next+(x->op == TERM_MUL && x->width == 1 && x->in[0] == x->in[1] && r->cg->fragment ? x->in[0]->late : x->late); /* a selection by a mask comes behind the other operands, a square is numbered like its factor */
    if (x->op == ITEM_LEAF) for (unsigned n = 1; n <= (is_query(x) ? 1u : 2u) && n < x->width; ++n) {
        Item *y = new_item(r,ITEM_SWIZZLE,n,&x,1);
        y->lane[1] = n > 1 ? LANE_Y : 0;
        number_items(r,shared(r,y,0));
    }
}

/* Two lanes, none of which is taken from a vector. */
static int is_scalars(const Item *x) {
    for (unsigned l = 0; l < x->width; ++l) if (x->width != 2 || x->op != TERM_JOIN || x->in[l]->op == ITEM_SWIZZLE) return 0;
    return 1;
}
/* One lane of halves that an operation on floats reads is a value of its own: it is converted. */
static int is_converted_lane(const Rewrite *r, const Item *x, unsigned base) {
    if (x->op != ITEM_SPLAT || x->in[0]->op != ITEM_SWIZZLE || base != BASE_FLOAT) return 0;
    unsigned lane = x->in[0]->lane[0];
    x = x->in[0]->in[0];
    for (uint32_t i = 0; is_query(x) && i < r->p->graph->singles.count; ++i) if (r->p->graph->singles.items[i].node == x->place && r->p->graph->singles.items[i].lane == lane) return 1;
    return x->op == ITEM_CONVERT ? !x->uniform : is_query(x) && (x->base == BASE_HALF || x->leaf->retyped);
}
static uint64_t rank(const Rewrite *r, const Item *x, unsigned base) {
    unsigned class = RANK_VALUE, vertex = !r->cg->fragment;
    uint32_t id = number_in(r,x,r->arm);
    int built = x->op == TERM_JOIN || (x->op == ITEM_SWIZZLE && x->width > 1 && (x->lane[0] >= LANE_0 || x->lane[1] >= LANE_0 || (x->width > 2 && x->lane[2] >= LANE_0) || (x->width > 3 && x->lane[3] >= LANE_0)));
    if (is_number(x)) class = RANK_NUMBER;
    else if (!vertex && is_scalars(x)) class = RANK_PAIR;
    else if (x->selected) class = RANK_VALUE;
    else if (x->width > 1 && built) class = x->late ? RANK_BUILT : RANK_PART;
    else if (!vertex && is_converted_lane(r,x,base)) class = RANK_VALUE;
    else if (x->torn) class = RANK_PART;
    else if (x->op == ITEM_SPLAT && x->in[0]->op == ITEM_SWIZZLE) class = RANK_PART;
    else if (vertex && x->op == ITEM_LEAF && x->width < 4 && !x->uniform) { class = RANK_ARGUMENT; id = x->leaf->leaf; }
    else if (vertex && x->op == ITEM_SWIZZLE && x->width == 1 && x->lane[0] == LANE_X && x->in[0]->op == ITEM_LEAF && x->in[0]->width < 4 && !x->uniform) { class = RANK_ARGUMENT; id = x->in[0]->leaf->leaf; }
    else if (!vertex && x->op == ITEM_SWIZZLE && (x->width > 1 || x->lane[0] == LANE_X) && x->width < x->in[0]->width && (is_chain(x->in[0]->op) || x->in[0]->op == ITEM_SUBTRACT)) class = RANK_SUM; /* the first lanes are the value itself */
    else if (x->width > 1 && (x->op == ITEM_LEAF || x->op == ITEM_SWIZZLE || x->op == ITEM_SPLAT)) class = RANK_VALUE;
    else if (is_chain(x->op) || x->class == CLASS_SUM) class = RANK_SUM;
    else if (x->class == CLASS_DIFFERENCE) class = RANK_PART;
    else if (x->op == TERM_RCP) class = RANK_RECIPROCAL;
    return (uint64_t)class<<56 | (uint64_t)id<<24 | (x->sub & 0xffffffu);
}

/* A product of the distribution. */
static Item *times(Rewrite *r, const Item *place, Item *a, Item *b, int inner) {
    for (unsigned k = 0; k < 2; ++k) {
        Item *u = k ? b : a, *v = k ? a : b;
        if (!is_number(v)) continue;
        if (is_value(v,1)) return u;
        if (is_number(u)) return calculate(r,TERM_MUL,u,v);
        if (inner && u->op == TERM_MUL && is_number(u->in[1]) && u->in[0]->op != TERM_MUL) {
            Item *c = calculate(r,TERM_MUL,u->in[1],v);
            return is_value(c,1) ? u->in[0] : part(r,TERM_MUL,u->in[0],c,place);
        }
        return part(r,TERM_MUL,u,v,place);
    }
    return part(r,TERM_MUL,a,b,place);
}

/* The reciprocal of one uniform in all lanes is a single value for another one. */
static Item *once(Rewrite *r, Item *x, const Item *beside) {
    if (!r->cg->fragment || x->op != TERM_RCP || x->in[0]->op != ITEM_SPLAT || !x->uniform || beside->op != ITEM_SPLAT || !beside->uniform) return x;
    Item *one = with(r,x,x->in[0]->in);
    one->width = 1;
    one = shared(r,one,0);
    return shared(r,new_item(r,ITEM_SPLAT,x->width,&one,1),0);
}
/* A uniform or one lane of it, converted to halves. */
static int is_packed_factor(const Item *x) { return !is_number(x) && is_packed(x->op == ITEM_SPLAT ? x->in[0] : x); }
/* a*(x+u) is a*x+a*u when one of x and u is uniform. */
static Item *spread(Rewrite *r, Item *x, unsigned user) {
    Item *in[4], *y = known(r,x);
    if (y) return y;
    for (unsigned k = 0; k < x->count; ++k) in[k] = spread(r,x->in[k],x->op);
    y = unchanged(x,in) ? x : with(r,x,in);
    if (x->op == TERM_ADD && y != x && !x->difference) for (unsigned k = 0; k < 2; ++k) {
        Item *u = in[k], *v = in[1-k];
        if (is_number(v) && u->op == TERM_ADD && is_number(u->in[1]) && u->in[0]->op != TERM_ADD) {
            y = two(r,TERM_ADD,u->in[0],calculate(r,TERM_ADD,u->in[1],v),x);
            break;
        }
    }
    if (x->op == TERM_MUL) for (unsigned k = 0; k < 2; ++k) {
        Item *s = in[k], *other = in[1-k], *t[2];
        if (!is_sum(s->op) || s->selected) continue;
        if (s->in[0]->uniform != s->in[1]->uniform && is_single(x->in[k])) {
            unsigned first = !is_number(s->in[0]) && is_number(s->in[1]);
            for (unsigned n = 0; n < 2; ++n) {
                unsigned i = n ? 1-first : first;
                int inner = is_number(s->in[i]) && (is_sum(user) || user == TERM_MUL);
                Item *factor = once(r,other,s->in[i]);
                t[i] = k ? times(r,x,factor,s->in[i],inner) : times(r,x,s->in[i],factor,inner);
            }
            for (unsigned n = 0; n < 2; ++n) t[n]->twin |= t[n]->op == TERM_MUL && t[n]->in[0] != s->in[n] && t[n]->place == x->place;
            if (s->op == ITEM_SUBTRACT && t[1]->op == TERM_MUL && r->cg->fragment && x->base == BASE_HALF && is_packed_factor(t[1]->in[0]) && is_packed_factor(t[1]->in[1])) t[1]->minus = (uint8_t)(t[1]->in[0] == s->in[1] ? 1 : 2);
            y = part(r,s->op,t[0],t[1],x);
            y->class = CLASS_DIFFERENCE;
            break;
        }
        if (!is_sum(user) && user != TERM_MUL) break;
    }
    return finish(r,x,y);
}
static Item *distribute(Rewrite *r, Item *x) { return spread(r,x,ITEM_OUTPUT); }

/* Sums and products as lists ----------------------------------------------- */

static int equal_items(const Item *a, const Item *b) {
    if (a == b) return 1;
    if (a->op != b->op || a->width != b->width || a->leaf != b->leaf || a->count != b->count) return 0;
    if (a->op == ITEM_NUMBER) return !memcmp(a->bits,b->bits,a->width*sizeof *a->bits);
    if (a->op == ITEM_SWIZZLE && memcmp(a->lane,b->lane,a->width)) return 0;
    for (unsigned k = 0; k < a->count; ++k) if (!equal_items(a->in[k],b->in[k])) return 0;
    return 1;
}

static void add_item(Rewrite *r, Items *list, Item *x) { *PUSH(r->cg,*list) = x; }

static Item *arrange(Rewrite *r, Item *x);

/* Whether y is an operation of the kind op that the operand of x stands for, without a selection between them. */
static int is_open(const Rewrite *r, const Item *y, const Item *x, unsigned op) { return y->op == op && is_single(y) && !y->selected && !term_is_cut(r->p,y->place,x->place); }
/* The operands of nested operations of one kind. Sums that a common factor left stay closed. */
static void open_chain(Rewrite *r, Items *out, Item *x, unsigned op) {
    for (unsigned k = 0; k < x->count; ++k) {
        Item *y = x->in[k];
        if (is_open(r,y,x,op) && !y->fresh) open_chain(r,out,y,op);
        else add_item(r,out,y);
    }
}
static void open_difference(Rewrite *r, Items *out, Item *a, Item *b, const Item *x) {
    if (a->op == TERM_ADD && is_single(a)) open_chain(r,out,a,TERM_ADD);
    else add_item(r,out,a);
    Item *n = new_item(r,ITEM_NEGATE,b->width,&b,1);
    n->id = x->id;
    n->sub = x->sub;
    n->place = x->place;
    n->class = CLASS_SUM;
    add_item(r,out,n);
}
static void open_source(Rewrite *r, Items *out, Item *x) {
    for (unsigned k = 0; k < x->count; ++k) {
        Item *y = x->in[k];
        if (is_open(r,y,x,x->op)) open_source(r,out,y);
        else if (x->op == TERM_ADD && y->op == ITEM_SUBTRACT && is_single(y)) {
            Item *a = arrange(r,y->in[0]), *b = arrange(r,y->in[1]);
            open_difference(r,out,a,b,y);
        } else {
            y = arrange(r,y);
            if (is_open(r,y,x,x->op)) open_chain(r,out,y,x->op);
            else add_item(r,out,y);
        }
    }
}

static void sort_items(const Rewrite *r, Items *list, unsigned base) {
    for (uint32_t i = 1; i < list->count; ++i) {
        Item *x = list->items[i];
        uint64_t key = rank(r,x,base);
        for (unsigned j = 0; j < list->count && x->op == ITEM_ABSOLUTE; ++j) if (list->items[j] == x->in[0]) key = rank(r,x->in[0],base)+1; /* behind the same value with its sign */
        uint32_t k = i;
        for (; k > 0 && rank(r,list->items[k-1],base) > key; --k) list->items[k] = list->items[k-1];
        list->items[k] = x;
    }
}
static void remove_item(Items *list, uint32_t at) {
    memmove(list->items+at,list->items+at+1,(list->count-at-1)*sizeof *list->items);
    --list->count;
}

/* Literals become one at the end. Opposite terms, reciprocal factors and repeated operands of minima vanish. */
static void join_numbers(Rewrite *r, Items *list, unsigned op, const Item *like) {
    Item *v = NULL;
    for (uint32_t i = 0; i < list->count;) {
        Item *x = list->items[i];
        if (!is_number(x)) { ++i; continue; }
        v = v ? calculate(r,op,v,x) : x;
        remove_item(list,i);
    }
    unsigned inverse = op == TERM_ADD ? ITEM_NEGATE : op == TERM_MUL ? TERM_RCP : 0;
    for (uint32_t i = 0; i < list->count; ++i) {
        Item *x = list->items[i];
        if (inverse && x->op != inverse) continue;
        for (uint32_t k = inverse ? 0 : i+1; k < list->count; ++k) {
            if (k == i || !equal_items(list->items[k],inverse ? x->in[0] : x)) continue;
            remove_item(list,k > i ? k : i);
            if (inverse) { remove_item(list,k > i ? i : k); i = (k < i ? k : i)-1; break; }
            --k;
        }
    }
    int neutral = v && ((op == TERM_ADD && is_value(v,0)) || (op == TERM_MUL && is_value(v,1)));
    if (v && !(neutral && list->count)) add_item(r,list,v);
    else if (!list->count) add_item(r,list,constant(r,like,op == TERM_ADD ? 0.0f : 1.0f));
}

/* The variable below signs, conversions and swizzles. */
static const Item *source_of(const Item *x) {
    while (x->op == ITEM_NEGATE || x->op == ITEM_ABSOLUTE || x->op == ITEM_CONVERT || x->op == ITEM_SWIZZLE || x->op == ITEM_SPLAT) x = x->in[0];
    return x;
}
/* Whether two operands of an operation whose lanes were selected before and of the other one are the same variable. */
static int reads_again(const Item *x, const Item *other) {
    for (unsigned k = 0; k < x->count; ++k) if (source_of(x->in[k]) == source_of(other)) return !x->in[k]->uniform;
    return 0;
}

/* The first two operands are computed first. The last operation takes the place of the source when it ends the expression. */
static Item *build_chain(Rewrite *r, unsigned op, const Items *list, const Item *place, int last) {
    Item *x = list->items[0];
    for (uint32_t i = 1; i < list->count; ++i) x = last && i+1 == list->count ? two(r,op,x,list->items[i],place) : part(r,op,x,list->items[i],place);
    return x;
}

static Item *build_sum(Rewrite *r, Items *list, const Item *place, int last) {
    r->arm = part_of(r,place);
    sort_items(r,list,place->base);
    join_numbers(r,list,TERM_ADD,place);
    /* Three equal terms or more are one product. */
    Items extra = {0};
    for (uint32_t i = 0; i < list->count; ++i) {
        unsigned n = 1;
        for (uint32_t k = i+1; k < list->count; ++k) n += (unsigned)equal_items(list->items[i],list->items[k]);
        if (n < 3) continue;
        Item *x = list->items[i];
        add_item(r,&extra,part(r,TERM_MUL,x,constant(r,x,(float)n),place));
        for (uint32_t k = list->count; k-- > i;) if (equal_items(x,list->items[k])) remove_item(list,k);
        --i;
    }
    if (extra.count) {
        Item *v = list->count && is_number(list->items[list->count-1]) ? list->items[--list->count] : NULL;
        for (uint32_t i = 0; i < extra.count; ++i) add_item(r,list,extra.items[i]);
        if (v) add_item(r,list,v);
        return list->count == 1 ? list->items[0] : build_chain(r,TERM_ADD,list,place,last);
    }
    /* The factor of the most terms is taken out, of several the first one. */
    Items *factors = cg_alloc(r->cg,(list->count+1)*sizeof *factors);
    for (uint32_t i = 0; i < list->count; ++i)
        if (list->items[i]->op == TERM_MUL && is_single(list->items[i])) open_chain(r,factors+i,list->items[i],TERM_MUL);
    Item *best = NULL;
    unsigned most = 1;
    for (uint32_t i = 0; i < list->count; ++i) for (uint32_t k = factors[i].count; k-- > 0;) {
        Item *f = factors[i].items[k];
        unsigned n = 0;
        for (uint32_t j = 0; j < list->count; ++j) for (uint32_t m = 0; m < factors[j].count; ++m) if (equal_items(f,factors[j].items[m])) { ++n; break; }
        if (n > most || (n == most && best && rank(r,f,place->base) < rank(r,best,place->base))) { best = f; most = n; }
    }
    if (!best) return build_chain(r,TERM_ADD,list,place,last);
    Items rest = {0}, inner = {0};
    Item *factor = NULL;
    for (uint32_t i = 0; i < list->count; ++i) {
        uint32_t k = 0;
        while (k < factors[i].count && !equal_items(best,factors[i].items[k])) ++k;
        if (k == factors[i].count) { add_item(r,&rest,list->items[i]); continue; }
        if (!factor) factor = factors[i].items[k];
        remove_item(factors+i,k);
        for (uint32_t a = 0, b = factors[i].count; a+1 < b;) {
            Item *x = factors[i].items[a];
            factors[i].items[a++] = factors[i].items[--b];
            factors[i].items[b] = x;
        }
        if (factors[i].count == 2 && is_number(factors[i].items[0]) && !is_number(factors[i].items[1])) { /* a constant stays the second factor */
            Item *x = factors[i].items[0];
            factors[i].items[0] = factors[i].items[1];
            factors[i].items[1] = x;
        }
        add_item(r,&inner,build_chain(r,TERM_MUL,factors+i,place,0));
    }
    Item *sum = build_sum(r,&inner,place,0);
    sum->fresh = 1;
    if (!rest.count) return last ? two(r,TERM_MUL,factor,sum,place) : part(r,TERM_MUL,factor,sum,place);
    add_item(r,&rest,part(r,TERM_MUL,factor,sum,place));
    return build_chain(r,TERM_ADD,&rest,place,last);
}

static Item *arrange(Rewrite *r, Item *x) {
    Item *in[4], *y = known(r,x);
    if (y) return y;
    Items list = {0};
    if (x->op == TERM_ADD) {
        open_source(r,&list,x);
        y = build_sum(r,&list,x,1);
    } else if (x->op == ITEM_SUBTRACT) {
        in[0] = arrange(r,x->in[0]);
        in[1] = arrange(r,x->in[1]);
        if (!x->difference && ((in[0]->op == TERM_ADD && is_single(x->in[0])) || in[1]->op == TERM_ADD)) {
            open_difference(r,&list,in[0],in[1],x);
            y = build_sum(r,&list,x,1);
        } else y = with(r,x,in);
    } else if (is_chain(x->op)) {
        open_source(r,&list,x);
        r->arm = part_of(r,x);
        sort_items(r,&list,x->base);
        join_numbers(r,&list,x->op,x);
        y = build_chain(r,x->op,&list,x,1);
        if (x->minus && list.count == 2 && y->in[0] == arrange(r,x->in[x->minus-1])) y->minus = 1; /* only a first factor takes the sign */
    } else if (x->count) {
        for (unsigned k = 0; k < x->count; ++k) in[k] = arrange(r,x->in[k]);
        y = with(r,x,in);
    } else y = x;
    if (y != x) y->uses = x->uses;
    if (x->selected && y->op == x->op) y->selected = x->selected;
    return finish(r,x,y);
}

/* After the lists ---------------------------------------------------------- */

/* Operations on replicated lanes are done once. */
static Item *sink(Rewrite *r, Item *x) {
    Item *in[4], *y = known(r,x);
    if (y) return y;
    for (unsigned k = 0; k < x->count; ++k) in[k] = sink(r,x->in[k]);
    y = with(r,x,in);
    if (x->width > 1 && (is_chain(x->op) || x->op == ITEM_SUBTRACT) && (in[0]->op == ITEM_SPLAT || in[1]->op == ITEM_SPLAT)) {
        int all = 1;
        for (unsigned k = 0; k < 2; ++k) {
            if (in[k]->op == ITEM_SPLAT) { in[k] = in[k]->in[0]; continue; }
            all = all && is_number(in[k]) && is_value(in[k],as_float(in[k]->bits[0]));
            if (all) in[k] = number(r,in[k]->base,in[k]->bits,1);
        }
        if (all) {
            Item *one = with(r,x,in);
            one->width = 1;
            one->alike = 1;
            one = shared(r,one,0);
            y = new_item(r,ITEM_SPLAT,x->width,&one,1);
            y->place = x->place;
        }
    }
    return finish(r,x,shared(r,y,0));
}

/* Factors of one half and of the powers of x*x in sin(x/2)/x and cos(x/2), the highest power first. */
static Item *series(Rewrite *r, Item *square, const double *factor, unsigned count, const Item *place) {
    Item *y = constant(r,square,(float)factor[0]);
    for (unsigned i = 1; i < count; ++i) y = shared(r,two(r,TERM_ADD,shared(r,two(r,TERM_MUL,square,y,place),0),constant(r,square,(float)factor[i]),place),0);
    return y;
}
/* a*b+a*b */
static Item *twice(Rewrite *r, Item *a, Item *b, const Item *place) {
    if (a->width > 1) {
        Item *y = shared(r,two(r,TERM_MUL,a,b,place),0);
        return shared(r,two(r,TERM_ADD,y,y,place),0);
    }
    Item *in[2] = {shared(r,new_item(r,ITEM_SPLAT,2,&a,1),0),shared(r,new_item(r,ITEM_SPLAT,2,&b,1),0)};
    Item *y = new_item(r,TERM_DOT,1,in,2);
    y->place = place->place;
    y->narrow = 1;
    return shared(r,y,0);
}
/* The angle is reduced to one turn around zero. The values of its half give those of the angle. */
static Item *wave(Rewrite *r, const Item *x, Item *a) {
    static const double sine[] = {-1.0/81749606400.0,1.0/185794560.0,-1.0/645120.0,1.0/3840.0,-1.0/48.0,0.5};
    static const double cosine[] = {-1.0/3715891200.0,1.0/10321920.0,-1.0/46080.0,1.0/384.0,-0.125,1};
    Item *y = shared(r,two(r,TERM_ADD,shared(r,two(r,TERM_MUL,a,constant(r,a,0.15915494309189535f),x),0),constant(r,a,0.5),x),0);
    y = shared(r,two(r,TERM_FRACTION,y,y,x),0);
    y = shared(r,two(r,TERM_ADD,shared(r,two(r,TERM_MUL,y,constant(r,a,6.283185307179586f),x),0),constant(r,a,-3.141592653589793f),x),0);
    Item *square = shared(r,two(r,TERM_MUL,y,y,x),0), *half = shared(r,two(r,TERM_MUL,series(r,square,sine,COUNT(sine),x),y,x),0);
    if (x->op == TERM_SIN) return twice(r,series(r,square,cosine,COUNT(cosine),x),half,x);
    return two(r,ITEM_SUBTRACT,constant(r,a,1),twice(r,half,half,x),x);
}

/* Roots and roundings become the operations of the machine: fraction(a,b) is a-floor(b). */
/* Whether x selects different lanes of a vector. */
static int is_mixed_swizzle(const Item *x) {
    for (unsigned l = 1; l < x->width; ++l) if (x->op == ITEM_SWIZZLE && x->lane[l] != x->lane[0]) return 1;
    return 0;
}
static Item *expand(Rewrite *r, Item *x) {
    Item *in[4], *y = known(r,x);
    if (y) return y;
    for (unsigned k = 0; k < x->count; ++k) in[k] = expand(r,x->in[k]);
    if (x->op == TERM_FLOOR && in[0]->op == TERM_MUL) { /* the product is multiplied again and joins the sum */
        y = shared(r,two(r,TERM_FRACTION,in[0],in[0],x),0);
        y = two(r,ITEM_SUBTRACT,in[0],y,x);
    } else if (x->op == TERM_FLOOR) {
        in[1] = in[0];
        in[0] = constant(r,in[1],0);
        y = two(r,TERM_FRACTION,in[0],in[1],x);
        y->wide = (uint8_t)(r->cg->fragment && is_mixed_swizzle(in[1]));
        y = shared(r,y,0);
        y = new_item(r,ITEM_NEGATE,x->width,&y,1);
    } else if (x->op == TERM_SIN || x->op == TERM_COS) {
        y = wave(r,x,in[0]);
    } else if (x->op == TERM_SQRT) {
        y = with(r,x,in);
        y->op = TERM_RSQ;
        y = shared(r,y,0);
        y = with(r,x,&y);
        y->op = TERM_RCP;
    } else y = with(r,x,in);
    y->place = x->place;
    return finish(r,x,shared(r,y,0));
}

/* Uniform operands of a chain meet, the last ones first. */
static void flatten(Rewrite *r, Items *out, const Item *x, unsigned op) {
    for (unsigned k = 0; k < 2; ++k) {
        const Item *y = x->in[k];
        if (y->selected ? y->selected == 1 && y->op == op && is_single(y) && !x->selected && !reads_again(y,x->in[1-k]) : is_open(r,y,x,op)) flatten(r,out,y,op);
        else add_item(r,out,x->in[k]);
    }
}
static int holds_mask(const Item *x) {
    if (is_masked(x)) return 1;
    for (unsigned k = 0; k < x->count; ++k) if (holds_mask(x->in[k])) return 1;
    return 0;
}
static Item *gather_uniforms(Rewrite *r, Item *x);
/* The lanes of a coordinate that are one chain each keep the order of their operands, for they are joined first. */
static Item *gather_lanes(Rewrite *r, Item *x) {
    Item *lane[2];
    if (x->op != TERM_JOIN || x->width != 2 || x->in[0]->op != x->in[1]->op || !is_chain(x->in[0]->op) || x->in[0]->width != 1 || x->in[1]->width != 1) return gather_uniforms(r,x);
    for (unsigned l = 0; l < 2; ++l) {
        Items list = {0};
        flatten(r,&list,x->in[l],x->in[l]->op);
        for (uint32_t i = 0; i < list.count; ++i) list.items[i] = gather_uniforms(r,list.items[i]);
        lane[l] = list.items[0];
        for (uint32_t i = 1; i < list.count; ++i) lane[l] = shared(r,two(r,x->in[l]->op,lane[l],list.items[i],x->in[l]),0);
    }
    return with(r,x,lane);
}
/* The operands of a chain in the order that they have. */
static Item *keep_chain(Rewrite *r, Item *x, unsigned op) {
    Item *in[4], *y = known(r,x);
    if (y) return y;
    for (unsigned k = 0; k < x->count; ++k) in[k] = is_open(r,x->in[k],x,op) ? keep_chain(r,x->in[k],op) : gather_uniforms(r,x->in[k]);
    return finish(r,x,unchanged(x,in) ? x : with(r,x,in));
}
/* The operation of which a color has the three lanes when its alpha is one of the same kind: they are one operation before the uniforms
 * are put together. */
static Item *color_chain(const Rewrite *r, const Item *x) {
    if (!r->cg->fragment || r->cg->hints.settled || x->op != TERM_JOIN || x->width != 4 || x->in[0]->op != ITEM_SWIZZLE) return NULL;
    Item *p = x->in[0]->in[0];
    for (unsigned l = 0; l < 3; ++l) if (x->in[l]->op != ITEM_SWIZZLE || x->in[l]->in[0] != p || x->in[l]->lane[0] != l) return NULL;
    return p->width == 3 && is_chain(p->op) && p->op == x->in[3]->op && !p->selected && p->base == x->in[3]->base ? p : NULL;
}
static Item *gather_uniforms(Rewrite *r, Item *x) {
    Item *in[4], *y = known(r,x);
    if (y) return y;
    if ((y = color_chain(r,x)) != NULL) keep_chain(r,y,y->op);
    if (is_chain(x->op)) {
        Items list = {0}, sorted = {0};
        int uniforms = 0, varying = 0, mixed = 0, masked = 0, wide;
        flatten(r,&list,x,x->op);
        for (uint32_t i = 0; i < list.count; ++i) {
            list.items[i] = gather_uniforms(r,list.items[i]);
            if (list.items[i]->uniform) {
                ++uniforms;
                masked = masked || holds_mask(list.items[i]);
            } else { varying = 1; mixed = mixed || uniforms; }
        }
        wide = r->cg->fragment && uniforms > 1 && x->width > 1;
        if (uniforms && varying && mixed) {
            for (unsigned turn = 0; turn < 2; ++turn) for (uint32_t i = list.count; i-- > 0;)
                if (list.items[i]->uniform != turn) add_item(r,&sorted,list.items[i]);
            y = sorted.items[0];
            for (uint32_t i = 1; i < sorted.count; ++i) {
                Item *b = sorted.items[i];
                y = is_number(y) && is_number(b) ? calculate(r,x->op,y,b) : two(r,x->op,y,b,x);
                y->wide = (uint8_t)(wide && !masked);
                if (wide && masked && y->uniform) y->narrow = 1;
            }
            return finish(r,x,y);
        }
    }
    for (unsigned k = 0; k < x->count; ++k) in[k] = x->op == TERM_SAMPLE && !k ? gather_lanes(r,x->in[k]) : gather_uniforms(r,x->in[k]);
    return finish(r,x,unchanged(x,in) ? x : with(r,x,in));
}

/* (x+c)*d is x*d+c*d for literals. */
static Item *clean(Rewrite *r, Item *x) {
    Item *in[4], *y = known(r,x);
    if (y) return y;
    for (unsigned k = 0; k < x->count; ++k) in[k] = clean(r,x->in[k]);
    y = with(r,x,in);
    if (x->op == TERM_MUL) for (unsigned k = 0; k < 2; ++k) {
        Item *u = in[k], *v = in[1-k];
        if (!is_number(v) || !is_sum(u->op) || (!is_number(u->in[0]) && !is_number(u->in[1])) || u->in[0]->op == TERM_MUL || u->in[1]->op == TERM_MUL) continue;
        Item *a = shared(r,times(r,x,u->in[0],v,0),1), *b = shared(r,times(r,x,u->in[1],v,0),1);
        y = two(r,u->op,a,b,x);
        break;
    }
    if (is_chain(y->op) && is_number(y->in[0]) && is_number(y->in[1])) y = calculate(r,y->op,y->in[0],y->in[1]);
    return finish(r,x,shared(r,y,1));
}

/* Vectors ------------------------------------------------------------------ */

/* One lane of an item. */
static Item *lane_of(Rewrite *r, Item *x, unsigned i) {
    if (x->width == 1 && x->op != ITEM_SPLAT) return x;
    switch (x->op) {
    case ITEM_NUMBER: return shared(r,number(r,x->base,x->bits+i,1),1);
    case ITEM_SPLAT: return x->in[0];
    case TERM_JOIN: return x->in[i];
    case ITEM_NEGATE: case ITEM_ABSOLUTE: {
        Item *in = lane_of(r,x->in[0],i), *y = new_item(r,x->op,1,&in,1);
        y->place = x->place;
        return is_number(in) && x->op == ITEM_NEGATE ? shared(r,negated_number(r,in),1) : shared(r,y,1);
    }
    case ITEM_SWIZZLE:
        if (x->lane[i] >= LANE_0) return constant(r,&(Item){.base = x->base, .width = 1},x->lane[i] == LANE_0 ? 0.0f : x->lane[i] == LANE_1 ? 1.0f : x->lane[i] == LANE_2 ? 2.0f : 0.5f);
        if (x->in[0]->width == 1) return x->in[0];
        break;
    default: break;
    }
    Item *y = new_item(r,ITEM_SWIZZLE,1,x->op == ITEM_SWIZZLE ? x->in : &x,1);
    y->lane[0] = x->op == ITEM_SWIZZLE ? x->lane[i] : (uint8_t)i;
    y->place = x->place;
    return shared(r,y,1);
}
/* The vector and the lanes of a plain register operand. */
static Item *register_of(Item *x, uint8_t *lane) {
    unsigned width = x->width, splat = x->op == ITEM_SPLAT;
    if (splat) x = x->in[0];
    if (width > 4) return NULL;
    for (unsigned i = 0; i < width; ++i) lane[i] = x->op == ITEM_SWIZZLE ? x->lane[splat ? 0 : i] : (uint8_t)(splat ? 0 : i);
    for (unsigned i = 0; i < width; ++i) if (lane[i] > LANE_W) return NULL;
    if (x->op == ITEM_SWIZZLE) x = x->in[0];
    return x->op == ITEM_LEAF ? x : NULL;
}
/* Whether w is lane w of the vector from which p takes its lanes. The vector may be computed, but the lanes of a product join a sum. */
static int completes(const Rewrite *r, Item *p, Item *w, int sum) {
    uint8_t a[4], b[4];
    Item *x = register_of(p,a);
    if (sum && r->cg->fragment && p->op == ITEM_SPLAT && p->in[0] == w && w->base == BASE_FLOAT) return 1; /* one lane that is added in all places */
    if (x) return x == register_of(w,b) && b[0] == LANE_W && !(is_query(x) && x->base == BASE_FLOAT && r->cg->fragment && a[0] == a[1] && a[0] == a[2]);
    return r->cg->fragment && p->op == ITEM_SWIZZLE && w->op == ITEM_SWIZZLE && p->in[0] == w->in[0] && w->lane[0] == LANE_W && p->in[0]->width == 4 && p->in[0]->base == BASE_FLOAT &&
        p->in[0]->op != TERM_JOIN && !(sum && p->in[0]->op == TERM_MUL) && p->lane[0] <= LANE_W && p->lane[1] <= LANE_W && p->lane[2] <= LANE_W;
}

/* A literal in the lanes that are its own, with a constant in the others. */
static Item *with_constants(Rewrite *r, Item *x, unsigned own, const uint8_t *at, unsigned selector);
static Item *vector_of(Rewrite *r, Item *rgb, Item *alpha);
static int is_texel(const Item *x);
/* Three lanes and one more, each computed where it is. */
static Item *row_of(Rewrite *r, Item *rgb, Item *alpha) {
    Item *in[4];
    for (unsigned i = 0; i < 4; ++i) in[i] = i < 3 ? lane_of(r,rgb,i) : alpha;
    return shared(r,new_item(r,TERM_JOIN,4,in,4),1);
}
/* Whether a and b are the lanes of one vector, one lane for all or both uniform. */
static int fills_row(Item *a, Item *b) {
    uint8_t x[4], y[4];
    Item *of = register_of(a,x);
    if (a->uniform && b->uniform) return 1;
    return of && of == register_of(b,y) && ((x[0] == LANE_X && x[1] == LANE_Y && x[2] == LANE_Z && y[0] == LANE_W) || (x[0] == y[0] && x[1] == y[0] && x[2] == y[0]));
}
/* The products of both parts of a sum are only one operation when all of their factors are such rows, and not two texels. */
static Item *product_row(Rewrite *r, Item *a, Item *b) {
    for (unsigned turn = 0; turn < 2; ++turn) {
        if (!fills_row(a->in[0],b->in[turn]) || !fills_row(a->in[1],b->in[!turn]) || (is_texel(a->in[0]) && is_texel(a->in[1]))) continue;
        Item *in[2];
        for (unsigned k = 0; k < 2; ++k) {
            Item *lane = lane_of(r,a->in[k],0), *last = b->in[k^turn];
            in[k] = lane == lane_of(r,a->in[k],1) && lane == lane_of(r,a->in[k],2) && lane == last ? shared(r,new_item(r,ITEM_SPLAT,4,&lane,1),1) : vector_of(r,a->in[k],last);
        }
        Item *y = two(r,TERM_MUL,in[0],in[1],a);
        y->joined = 1;
        return shared(r,y,1);
    }
    return NULL;
}
/* Three lanes of a varying beside another variable. */
static int leads_row(Item *x) {
    uint8_t lane[4];
    if (x->op != TERM_JOIN || x->width != 4) return 0;
    Item *of = register_of(x->in[0],lane);
    return of && of->leaf->kind == TERM_INPUT && of->width == 4 && lane[0] == LANE_X && register_of(x->in[3],lane) != of && of == register_of(x->in[1],lane) && of == register_of(x->in[2],lane);
}
/* One number in the first three lanes. */
static int repeats_number(Rewrite *r, Item *x) {
    return x->op == TERM_JOIN && x->width == 4 && lane_of(r,x,0) == lane_of(r,x,1) && lane_of(r,x,0) == lane_of(r,x,2);
}
static int stays_there(const Item *x, int tests);
/* A variable or a texel of which a discard has read a lane. */
static int is_read_before(const Item *x) {
    while (x->op == ITEM_SWIZZLE) x = x->in[0];
    return x->op == ITEM_LEAF ? x->leaf->tested && !term_is_uniform(x->leaf) : x->op == TERM_SAMPLE && x->tested;
}
/* Whether x is a lane of a computed color which a discard has read. */
static int is_tested_product(const Item *x) {
    while (x->op == ITEM_SWIZZLE) x = x->in[0];
    return x->op == TERM_MUL && stays_there(x,0);
}
static Item *merged(Rewrite *r, Item *p, Item *w) {
    unsigned op = p->op, first = 0, alone = 0;
    Item *in[2] = {NULL,NULL}, *y;
    uint8_t lane[4];
    int shared_lane = r->cg->fragment && !w->uniform && w->base == BASE_FLOAT && w->uses > 1; /* what others read as well is not taken apart */
    if (!shared_lane && (is_chain(op) || op == ITEM_SUBTRACT) && w->op == op) {
        int cross = 0; /* a variable whose last lane a discard has read stays whole */
        for (unsigned k = 0; k < 2 && op == TERM_MUL && r->cg->fragment; ++k) cross |= (is_read_before(w->in[!k]) || (stays_there(w->in[!k],0) && !is_number(p->in[!k]))) && !completes(r,p->in[k],w->in[k],0) && completes(r,p->in[k],w->in[!k],0);
        if (!cross && op == TERM_MUL && r->cg->fragment && (is_read_before(w->in[1]) || stays_there(w->in[1],0)) && !completes(r,p->in[1],w->in[1],0)) cross = 1; /* otherwise it goes with the first factor */
        for (unsigned k = 0; k < 2 && op == TERM_MUL && r->cg->fragment; ++k) if (is_tested_product(w->in[k])) cross = (int)k; /* that of a computed color always goes with the first factor */
        for (unsigned k = 0; k < 2; ++k) {
            Item *a = p->in[k], *b = w->in[k^(unsigned)cross];
            if (r->cg->fragment && is_sum(op) && p->base == BASE_FLOAT && a->op == TERM_MUL && b->op == TERM_MUL) {
                alone = 1;
                if (!(in[k] = product_row(r,a,b))) in[k] = row_of(r,a,b);
            } else if (op == TERM_MUL && r->cg->fragment && (is_read_before(b) || stays_there(b,0))) (in[k] = row_of(r,a,b))->copied_last = 1; /* the lane is copied */
            else in[k] = vector_of(r,a,b);
        }
    } else if (op == TERM_MUL || (is_sum(op) && p->in[0]->op != TERM_MUL && p->in[1]->op != TERM_MUL)) {
        while (first < 2 && ((op == ITEM_SUBTRACT && first) || !completes(r,p->in[first],w,is_sum(op)))) ++first;
        if (first < 2) {
            alone = r->cg->fragment && is_sum(op) && p->in[first]->op == ITEM_SPLAT && p->in[first]->in[0] == w && !w->uniform;
            in[first] = vector_of(r,p->in[first],w);
            in[1-first] = r->cg->fragment && is_number(p->in[1-first]) ? with_constants(r,p->in[1-first],7,(const uint8_t[]){0,1,2,3},op == TERM_MUL ? LANE_1 : LANE_0) :
                vector_of(r,p->in[1-first],constant(r,w,op == TERM_MUL ? 1.0f : 0.0f));
        }
    }
    if (!in[0] && !shared_lane && (w->op == TERM_MUL || w->op == TERM_ADD)) {
        Item *x = register_of(p,lane);
        for (first = 0; first < 2 && !(x && lane[0] == LANE_X && lane[1] == LANE_Y && lane[2] == LANE_Z && completes(r,p,w->in[first],w->op == TERM_ADD));) ++first;
        if (first < 2) {
            Item like = {0};
            like.base = w->base;
            like.width = 3;
            op = w->op;
            in[0] = r->cg->fragment && is_number(w->in[1-first]) ? with_constants(r,w->in[1-first],8,(const uint8_t[]){0,0,0,0},op == TERM_MUL ? LANE_1 : LANE_0) :
                vector_of(r,constant(r,&like,op == TERM_MUL ? 1.0f : 0.0f),w->in[1-first]);
            in[1] = x;
        }
    }
    if (!in[0]) return NULL;
    if (r->cg->fragment && op == TERM_MUL && leads_row(in[1]) && repeats_number(r,in[0])) { Item *x = in[0]; in[0] = in[1]; in[1] = x; }
    y = two(r,op,in[0],in[1],p->place > w->place ? p : w);
    y->joined = 1;
    y->alone = (uint8_t)alone;
    return shared(r,y,1);
}
/* Three lanes and one more, by one operation when both parts are of the same kind. */
static Item *vector_of(Rewrite *r, Item *rgb, Item *alpha) {
    Item *y;
    uint8_t a[4], b[4];
    y = register_of(rgb,a);
    if (!(y && y == register_of(alpha,b)) && !(is_number(rgb) && is_number(alpha)) && (y = merged(r,rgb,alpha))) return y;
    return row_of(r,rgb,alpha);
}
/* The three first lanes as one item, or NULL. */
static Item *leading_lanes(Rewrite *r, const Item *join) {
    Item *x = NULL, *y;
    uint8_t lane[4] = {0};
    if (join->in[0] == join->in[1] && join->in[0] == join->in[2]) {
        y = join->in[0];
        return shared(r,new_item(r,ITEM_SPLAT,3,&y,1),1);
    }
    for (unsigned i = 0; i < 3; ++i) {
        y = join->in[i];
        if (y->op != ITEM_SWIZZLE || (x && y->in[0] != x)) return NULL;
        x = y->in[0];
        lane[i] = y->lane[0];
    }
    if (x->width == 3 && lane[0] == 0 && lane[1] == 1 && lane[2] == 2) return x;
    y = new_item(r,ITEM_SWIZZLE,3,&x,1);
    memcpy(y->lane,lane,4);
    return shared(r,y,1);
}
/* The lanes of a color that come from textures are halves, which are not joined with others. */
static int is_texel(const Item *x) {
    while (x->op == ITEM_SWIZZLE || x->op == ITEM_NEGATE || x->op == ITEM_ABSOLUTE) x = x->in[0];
    return is_query(x);
}
static Item *merge_lanes(Rewrite *r, Item *const *lane, const Item *like);
/* A lane of a product or sum of halves. */
static int is_operation(const Item *x) {
    if (x->op == ITEM_SWIZZLE) x = x->in[0];
    return x->base == BASE_HALF && (is_chain(x->op) || x->op == ITEM_SUBTRACT);
}
/* A vector of a merged operation on halves: a texel in place, one value in several lanes, or literals. */
static int is_half_row(const Item *x) {
    uint8_t place[4];
    if (x->base != BASE_HALF) return 0;
    if (x->op != TERM_JOIN) return 1;
    const Item *first = NULL;
    int row = 1, even = 1, numbers = 1, joined = 1; /* lanes of several variables are copied into one register */
    for (unsigned l = 0; l < 4; ++l) {
        const Item *y = x->in[l];
        if (is_number(y) && l && (is_value(y,1) || is_value(y,0))) continue;
        numbers = numbers && is_number(y);
        const Item *of = register_of((Item *)y,place);
        if (!first) first = y;
        even = even && equal_items(first,y);
        row = row && of && of == register_of((Item *)first,place+1) && place[0] == l;
        const Item *z = y->op == ITEM_SWIZZLE ? y->in[0] : y;
        joined = joined && (is_number(y) || is_query(z) || (is_packed(z) && register_of(z->in[0],place)));
    }
    return row || even || numbers || joined;
}
/* The number of a lane that instructions have as a constant, or 0. */
static uint8_t selector_of(const Item *x) {
    return is_value(x,0) ? LANE_0 : is_value(x,1) ? LANE_1 : is_value(x,2) ? LANE_2 : is_value(x,0.5f) ? LANE_HALF : 0;
}
/* Lanes of uniforms among which the first one is repeated. Every other lane takes its own place in the register of its variable
 * when that is free, and the lowest free one otherwise. */
static Item *arranged_row(Rewrite *r, Item *const *from) {
    Item *at[4] = {NULL,NULL,NULL,NULL}, *of[4], *y;
    uint8_t place[4], to[4];
    unsigned count = 0, repeats = 0;
    for (unsigned l = 0; l < 4; ++l) {
        of[l] = register_of(from[l],place+l);
        if (!of[l]) return NULL;
        if (l && from[l] == from[0]) { to[l] = to[0]; ++repeats; continue; }
        unsigned k = place[l];
        if (at[k]) for (k = 0; at[k]; ++k) {}
        at[k] = from[l];
        to[l] = (uint8_t)k;
        if (k >= count) count = k+1;
    }
    if (!repeats || repeats == 3 || (to[3] == LANE_W && at[2]) || (to[0] != LANE_W && to[2] == LANE_W && to[3] == LANE_Y)) return NULL;
    for (unsigned k = 0; k < count; ++k) for (unsigned l = 0; l < 4 && !at[k]; ++l) /* what lies between them stays there */
        if (to[l] == place[l] && of[l]->width > k) at[k] = lane_of(r,of[l],k);
    for (unsigned k = 0; k < count; ++k) if (!at[k]) return NULL;
    y = shared(r,new_item(r,TERM_JOIN,count,at,count),1);
    y = new_item(r,ITEM_SWIZZLE,4,&y,1);
    memcpy(y->lane,to,4);
    return converted(r,shared(r,y,1),BASE_HALF);
}
/* Lanes of uniforms that are converted to halves are put together as floats and converted once. Constants are lanes of the operand. */
static Item *packed_row(Rewrite *r, Item *const *lane) {
    Item *from[4], *x, *y;
    uint8_t at[4], place[4], other[4];
    unsigned known = 0;
    for (unsigned l = 0; l < 4; ++l) {
        x = lane[l]->op == ITEM_SWIZZLE ? lane[l]->in[0] : lane[l];
        from[l] = NULL;
        at[l] = is_number(lane[l]) ? selector_of(lane[l]) : 0;
        if (at[l]) { known |= 1u<<l; continue; }
        if (!is_packed(x) || (lane[l]->op == ITEM_SWIZZLE && lane[l]->lane[0] > LANE_W)) return NULL;
        from[l] = lane[l]->op == ITEM_SWIZZLE ? lane_of(r,x->in[0],lane[l]->lane[0]) : x->in[0];
        if (!register_of(from[l],place)) return NULL;
    }
    int three = from[0] && from[1] && from[2], same = three && from[0] == from[1] && from[0] == from[2];
    if (known == 15 || (same && from[3] == from[0])) return NULL;
    if ((known == 8 && same) || known == 7) { /* one lane and constants */
        x = converted(r,from[known == 7 ? 3 : 0],BASE_HALF);
        for (unsigned l = 0; l < 4; ++l) if (from[l]) at[l] = 0;
        y = new_item(r,ITEM_SWIZZLE,4,&x,1);
        y->base = BASE_HALF;
        memcpy(y->lane,at,4);
        return shared(r,y,1);
    }
    if (known && known != 8) return NULL;
    if (!known && !(register_of(from[1],other) == (x = register_of(from[0],place)) && register_of(from[2],other) == x && register_of(from[3],other) == x) && (y = arranged_row(r,from)) != NULL) return y;
    x = register_of(from[0],place);
    for (unsigned l = 1; l < 3 && x; ++l) {
        if (register_of(from[l],other) != x) x = NULL;
        place[l] = other[0];
    }
    if (!x) return NULL;
    int outside = !known && register_of(from[3],other) != x;
    int repeats = !known && !outside && !same && (other[0] == place[0] || other[0] == place[1] || other[0] == place[2]);
    if (!known && !outside && !repeats) { /* four lanes of one variable */
        place[3] = other[0];
        if (x->width == 4 && place[0] == 0 && place[1] == 1 && place[2] == 2 && place[3] == 3) return converted(r,x,BASE_HALF);
        y = new_item(r,ITEM_SWIZZLE,4,&x,1);
        memcpy(y->lane,place,4);
        return converted(r,shared(r,y,1),BASE_HALF);
    }
    if (outside) return converted(r,shared(r,new_item(r,TERM_JOIN,4,from,4),1),BASE_HALF);
    if (x->width != 3 || place[0] != 0 || place[1] != 1 || place[2] != 2) {
        y = new_item(r,ITEM_SWIZZLE,3,&x,1);
        memcpy(y->lane,place,4);
        x = shared(r,y,1);
    }
    x = converted(r,x,BASE_HALF);
    y = new_item(r,ITEM_SWIZZLE,4,&x,1);
    y->base = BASE_HALF;
    for (unsigned l = 0; l < 4; ++l) y->lane[l] = l < 3 ? (uint8_t)l : at[3];
    for (unsigned l = 0; l < 3 && repeats; ++l) if (place[l] == other[0]) { y->lane[3] = (uint8_t)l; break; }
    return shared(r,y,1);
}
static Item *vector_from(Rewrite *r, Item *const *lane, const Item *like) {
    Item *y = like->base == BASE_HALF && r->cg->fragment ? packed_row(r,lane) : NULL;
    if (y) return y;
    y = lane[0]->op == ITEM_SWIZZLE ? lane[0]->in[0] : NULL; /* all lanes of one value */
    for (unsigned l = 0; l < 4 && y; ++l) if (y->width != 4 || y->base != BASE_HALF || y->op == ITEM_LEAF || lane[l]->op != ITEM_SWIZZLE || lane[l]->in[0] != y || lane[l]->lane[0] != l) y = NULL;
    if (y && r->cg->fragment) return y;
    y = merge_lanes(r,lane,like);
    return y ? y : shared(r,new_item(r,TERM_JOIN,4,lane,4),1);
}
/* An operand of a merged operation on halves with a constant in the lanes that are not its own, or NULL. */
static Item *with_constants(Rewrite *r, Item *x, unsigned own, const uint8_t *at, unsigned selector) {
    uint8_t place[4] = {0,1,2,3};
    int numbers = is_number(x);
    for (unsigned l = 1; l < x->width && numbers; ++l) numbers = x->bits[l] == x->bits[0];
    Item *of = numbers && x->width > 1 ? lane_of(r,x,0) : x;
    if (numbers) memset(place,0,4);
    else if (x->op == ITEM_SPLAT) {
        of = x->in[0];
        memset(place,0,4);
        if (of->op == ITEM_SWIZZLE) {
            memset(place,of->lane[0],4);
            of = of->in[0];
        }
    } else if (x->op == ITEM_SWIZZLE) {
        memcpy(place,x->lane,4);
        of = x->in[0];
    } else if (x->op == TERM_JOIN || x->op == ITEM_NEGATE || x->op == ITEM_ABSOLUTE) return NULL;
    Item *y = new_item(r,ITEM_SWIZZLE,4,&of,1);
    y->base = x->base;
    y->place = x->place;
    for (unsigned l = 0; l < 4; ++l) y->lane[l] = own>>l & 1 ? place[at[l]] : (uint8_t)selector;
    return shared(r,y,1);
}
/* An operation that changes some lanes of a computed value and leaves the others. */
static Item *partial(Rewrite *r, Item *const *lane, const Item *like) {
    for (unsigned c = 0; c < 4 && r->cg->fragment; ++c) {
        int part = lane[c]->op == ITEM_SWIZZLE && lane[c]->lane[0] <= LANE_W;
        Item *sum = part ? lane[c]->in[0] : lane[c];
        if (sum->op != TERM_MUL && !is_sum(sum->op)) continue;
        for (unsigned first = 0; first < 2 && !(first && sum->op == ITEM_SUBTRACT); ++first) {
            const Item *whole = NULL;
            Item *in[4], *converted = NULL;     /* the other lanes are read before the conversion of the value */
            uint8_t at[4] = {0,0,0,0};
            unsigned own = 0, good = 0;
            for (unsigned l = 0; l < 4; ++l) {
                int swizzle = lane[l]->op == ITEM_SWIZZLE && lane[l]->lane[0] <= LANE_W;
                const Item *x = lane[l];
                in[l] = constant(r,lane[l],sum->op == TERM_MUL ? 1.0f : 0.0f);
                if ((swizzle ? lane[l]->in[0] : lane[l]) == sum) {
                    at[l] = swizzle ? lane[l]->lane[0] : 0;
                    own |= 1u<<l;
                    x = lane_of(r,sum->in[first],at[l]);
                    in[l] = lane_of(r,sum->in[1-first],at[l]);
                }
                if (x->op != ITEM_SWIZZLE || x->lane[0] != l) break;
                if (x->in[0]->op == ITEM_CONVERT && !x->in[0]->uniform) converted = x->in[0];
                x = x->in[0] == converted ? converted->in[0] : x->in[0];
                if (whole && x != whole) break;
                whole = x;
                ++good;
            }
            if (good < 4 || own == 15 || whole->width != 4 || whole->op == ITEM_LEAF || whole->op == TERM_JOIN || is_query(whole) || (whole->op == TERM_MUL && sum->op != TERM_MUL && !converted) || (converted && sum->op == TERM_MUL)) continue;
            Item *y = with_constants(r,sum->in[1-first],own,at,sum->op == TERM_MUL ? LANE_1 : LANE_0);
            if (!y) y = vector_from(r,in,like);
            if (converted && !(own & 1)) continue;
            if (converted) whole = converted;
            int turn = first;
            if (whole->op == TERM_MUL && y->uniform && whole->in[0]->uniform != whole->in[1]->uniform) { /* the uniforms will meet: one value for several lanes is the second factor, others are the first one */
                unsigned lanes = 0, same = 1, one = 4;
                for (unsigned l = 0; l < 4; ++l) if (own>>l & 1) { ++lanes; if (one == 4) one = l; else same = same && in[l] == in[one]; }
                turn = !(same && lanes > 1);
            }
            y = two(r,sum->op,turn ? y : (Item *)whole,turn ? (Item *)whole : y,converted ? sum : like);
            y->width = 4;
            y->joined = 1;
            return shared(r,y,1);
        }
    }
    return NULL;
}
/* Four lanes of operations of the same kind are one operation, and so are those of one operation and the other lanes of its operand. */
static Item *merge_lanes(Rewrite *r, Item *const *lane, const Item *like) {
    Item *of[4], *in[2][4], *sum = NULL, *part[2], *y;
    uint8_t at[4], place[4];
    unsigned kinds = 0, first = 0;
    if ((y = partial(r,lane,like)) != NULL) return y;
    for (unsigned l = 0; l < 4; ++l) {
        int swizzle = lane[l]->op == ITEM_SWIZZLE && lane[l]->lane[0] <= LANE_W;
        of[l] = swizzle ? lane[l]->in[0] : lane[l];
        at[l] = swizzle ? lane[l]->lane[0] : 0;
        kinds += (is_chain(of[l]->op) || of[l]->op == ITEM_SUBTRACT) && of[l]->op == of[0]->op && of[l]->base == of[0]->base;
        if (of[l]->op == TERM_MUL || is_sum(of[l]->op)) sum = of[l];
    }
    if (kinds == 4) {
        if (of[0] == of[1] && of[0] == of[2] && of[0] == of[3]) return NULL;
        for (unsigned l = 0; l < 4; ++l) for (unsigned k = 0; k < 2; ++k) in[k][l] = lane_of(r,of[l]->in[k],at[l]);
    } else {
        if (!sum || (sum->op != TERM_MUL && (sum->in[0]->op == TERM_MUL || sum->in[1]->op == TERM_MUL))) return NULL;
        for (; first < 2; ++first) {
            Item *v = sum->op == ITEM_SUBTRACT && first ? NULL : register_of(sum->in[first],place);
            unsigned good = 0;
            for (unsigned l = 0; v && l < 4; ++l) good += of[l] == sum || (register_of(lane[l],place) == v && place[0] == l);
            if (good == 4) break;
        }
        if (first == 2) return NULL;
        for (unsigned l = 0; l < 4; ++l) {
            in[first][l] = of[l] == sum ? lane_of(r,sum->in[first],at[l]) : lane[l];
            in[1-first][l] = of[l] == sum ? lane_of(r,sum->in[1-first],at[l]) : constant(r,lane[l],sum->op == TERM_MUL ? 1.0f : 0.0f);
        }
    }
    for (unsigned k = 0; k < 2; ++k) part[k] = vector_from(r,in[k],like);
    if (kinds < 4 && (like->base == BASE_HALF || (r->cg->fragment && is_number(sum->in[1-first])))) {
        unsigned own = 0;
        for (unsigned l = 0; l < 4; ++l) own |= (unsigned)(of[l] == sum)<<l;
        y = with_constants(r,sum->in[1-first],own,at,sum->op == TERM_MUL ? LANE_1 : LANE_0);
        if (y) part[1-first] = y;
    }
    y = two(r,kinds == 4 ? of[0]->op : sum->op,part[0],part[1],like);
    y->joined = 1;
    y->gathers = kinds == 4 && y->base == BASE_HALF;
    return shared(r,y,1);
}
static Item *take_constants(Rewrite *r, Item *x);
static Item *merge_coordinate(Rewrite *r, Item *x, int inner);
/* The lanes of one uniform with a negated one in front are multiplied by a row of signs. */
static Item *with_signs(Rewrite *r, Item *x) {
    Item *of = NULL;
    uint8_t lane[4] = {0};
    unsigned mask = 0, plain;
    uint32_t bits[4] = {0x3f800000u,0x3f800000u,0x3f800000u,0x3f800000u};
    if (x->op != TERM_JOIN || !x->uniform || x->base != BASE_FLOAT || x->width < 2) return x;
    for (unsigned l = 0; l < x->width; ++l) {
        Item *y = x->in[l];
        if (y->op == ITEM_NEGATE) { mask |= 1u<<l; y = y->in[0]; }
        if (y->op == ITEM_SWIZZLE) { lane[l] = y->lane[0]; y = y->in[0]; }
        if (y->op != ITEM_LEAF || (of && y != of) || lane[l] > LANE_W) return x;
        of = y;
    }
    if (!(mask & 1) || mask == (1u<<x->width)-1) return x;
    plain = of->width == x->width;
    for (unsigned l = 0; l < x->width; ++l) plain = plain && lane[l] == l;
    Item *one = number(r,x->base,bits,x->width), *signs = new_item(r,TERM_COPY,x->width,&one,1);
    signs->flips = (uint8_t)mask;
    signs->place = x->place;
    if (!plain) {
        Item *y = new_item(r,ITEM_SWIZZLE,x->width,&of,1);
        memcpy(y->lane,lane,4);
        y->flips = 1; /* it reads its lanes alone */
        of = shared(r,y,1);
    }
    return shared(r,two(r,TERM_MUL,of,shared(r,signs,1),x),1);
}
/* What the tests of a discard read. */
static void mark_tested(Item *x) {
    if (x->op == ITEM_LEAF) { x->leaf->tested = 1; return; }
    if (!x->tested) x->tested = 1;
    for (unsigned k = 0; k < x->count; ++k) {
        Item *y = x->in[k];
        int first = (is_sum(x->op) || x->op == ITEM_SUBTRACT) && (y->op != ITEM_SWIZZLE || y->lane[0] == LANE_X); /* the sum takes the product in */
        while (y->op == ITEM_SWIZZLE) y = y->in[0];
        if (y->op == TERM_MUL && y->width > 1 && !first) y->tested = 2;
        mark_tested(x->in[k]);
    }
}
/* The last lane stays in its register when the program has read it before a discard. */
static int stays_there(const Item *x, int tests) {
    while (x->op == ITEM_SWIZZLE) x = x->in[0];
    if (x->op == ITEM_LEAF) return (x->leaf->tested || (tests && x->leaf->kind == TERM_QUERY && x->leaf->base == BASE_FLOAT)) && !term_is_uniform(x->leaf);
    return x->width == 4 && x->base == BASE_FLOAT && !x->uniform && (x->op == TERM_SAMPLE ? tests : x->tested && (x->op == TERM_MUL || x->op == TERM_ADD));
}
/* So does the varying that gives a color its first lanes when the last one is computed from a lane that was read before. */
static int is_computed_there(const Item *first, const Item *last) {
    while (first->op == ITEM_SWIZZLE) first = first->in[0];
    for (unsigned k = 0; k < last->count && (is_chain(last->op) || last->op == ITEM_SUBTRACT); ++k) {
        const Item *x = last->in[k];
        while (x->op == ITEM_SWIZZLE) x = x->in[0];
        if (x == first && stays_there(x,0)) return 1;
    }
    return 0;
}
/* A sum of halves whose product of floats joins it is a mad, which merges with no constant. */
static int is_open_sum(const Item *x) {
    if (x->op == ITEM_SWIZZLE) x = x->in[0];
    if (!is_sum(x->op) || x->base != BASE_HALF) return 0;
    for (unsigned k = 0; k < 2; ++k) {
        const Item *y = x->in[k];
        if (y->op == ITEM_NEGATE) y = y->in[0];
        if (y->op == ITEM_SWIZZLE) y = y->in[0];
        if (y->op == ITEM_CONVERT && !is_packed(y) && y->in[0]->op == TERM_MUL) return 1;
    }
    return 0;
}
/* A uniform beside an operation of the same kind joins its uniform or takes the place of its second operand, when lanes have
 * been put together into one of the two. */
static Item *move_uniform(Rewrite *r, Item *x) {
    if (!r->cg->fragment || x->base != BASE_HALF || x->width != 4 || (x->op != TERM_MUL && x->op != TERM_ADD)) return x;
    for (unsigned k = 0; k < 2; ++k) {
        Item *a = x->in[k], *u = x->in[1-k];
        if (a->op != x->op || a->uniform || !u->uniform || a->base != BASE_HALF || !a->gathers == !x->gathers || (a->joined && !a->gathers)) continue;
        unsigned own = a->in[0]->uniform ? 0 : 1;
        Item *v = a->in[own]->uniform ? a->in[own] : NULL;
        Item *y = v ? two(r,x->op,shared(r,two(r,x->op,is_number(u) ? u : v,is_number(u) ? v : u,a),1),a->in[1-own],x)
                    : two(r,x->op,shared(r,two(r,x->op,u,a->in[1],a),1),a->in[0],x);
        return shared(r,y,1);
    }
    return x;
}
/* Whether a value is a lane of a register behind the first one. */
static int is_later_lane(const Item *x) { return x->op == ITEM_SWIZZLE && x->in[0]->op == ITEM_LEAF && x->lane[0] != LANE_X; }
/* A product with a uniform, or a sum with one, is computed together with the constants of the vector when these begin behind it. */
static Item *take_constants(Rewrite *r, Item *x) {
    unsigned first = 0, n = 1, back[4] = {0};
    Item *in[4], *row[2], *y;
    uint8_t lane[2][4] = {{0}};
    if (x->op != TERM_JOIN && (x->op != ITEM_SWIZZLE || x->in[0]->width > 1)) return NULL;
    for (unsigned l = 0; l < x->width; ++l) in[l] = lane_of(r,x,l);
    while (first < x->width && !is_number(in[first])) ++first;
    if (!first || first == x->width || (first == 1 && x->width == 4 && is_number(in[2]) && is_number(in[3]))) return NULL;
    Item *e = in[first-1];
    if (e->width != 1 || e->base != BASE_FLOAT || e->uniform || (e->op != TERM_MUL && !is_sum(e->op))) return NULL;
    Item *v = e->in[0], *u = e->in[1];
    int negative = e->op == ITEM_SUBTRACT, product = e->op == TERM_MUL;
    if (negative || (is_later_lane(v) && v->uniform && !is_later_lane(u))) { v = e->in[1]; u = e->in[0]; }
    if (v->uniform || !u->uniform || is_texel(v) || (is_later_lane(v) && !is_later_lane(u))) return NULL;
    if (product ? v->op == ITEM_NEGATE || v->op == ITEM_ABSOLUTE || u->op == ITEM_NEGATE || (v->op == TERM_MUL && v->in[1]->uniform) : v->op == TERM_MUL || u->op == TERM_MUL) return NULL;
    for (unsigned l = first; l < x->width; ++l) {
        if (!is_number(in[l])) continue;
        int k = cg_constant_lane(in[l]->bits[0]);
        if (k < 0) return NULL;
        lane[0][n] = (uint8_t)(product ? k : k == LANE_1 || negative ? LANE_0 : k);
        lane[1][n] = (uint8_t)(product ? LANE_1 : k == LANE_1 || negative ? k : LANE_0);
        back[l] = n++;
    }
    for (unsigned k = 0; k < 2; ++k) {
        Item *of = k ? u : v;
        if (of->op == ITEM_NEGATE || of->op == ITEM_ABSOLUTE) return NULL;
        lane[k][0] = of->op == ITEM_SWIZZLE ? of->lane[0] : (uint8_t)LANE_X;
        if (of->op == ITEM_SWIZZLE) of = of->in[0];
        row[k] = new_item(r,ITEM_SWIZZLE,n,&of,1);
        row[k]->base = BASE_FLOAT;
        row[k]->place = e->place;
        memcpy(row[k]->lane,lane[k],4);
        row[k] = shared(r,row[k],1);
    }
    y = two(r,e->op,negative ? row[1] : row[0],negative ? row[0] : row[1],e);
    y->width = (uint8_t)n;
    y->joined = 1;
    y->taken = 1;
    y = shared(r,y,1);
    if (x->width == 2) return y;
    for (unsigned l = 0; l < x->width; ++l) if (l+1 == first || back[l]) in[l] = lane_of(r,y,back[l]);
    return shared(r,with(r,x,in),1);
}
static Item *join_lanes(Rewrite *r, Item *x) {
    Item *in[4], *y = known(r,x), *rgb;
    if (y) return y;
    for (unsigned k = 1; k < 3 && x->body; ++k) if (x->in[k]->op == TERM_JOIN) for (unsigned l = 0; l < x->in[k]->count; ++l) { /* the operation of a statement stays apart from the lanes that it leaves */
        const Item *z = x->in[k]->in[l]->op == ITEM_SWIZZLE ? x->in[k]->in[l]->in[0] : x->in[k]->in[l];
        if (z->count && z->place >= x->body) x->in[k]->kept = 1;
    }
    for (unsigned k = 0; k < x->count; ++k) in[k] = join_lanes(r,x->in[k]);
    if (x->op == TERM_SAMPLE && (y = merge_coordinate(r,in[0],0)) != NULL) in[0] = y;
    y = shared(r,with(r,x,in),1);
    if (y != x && y->uses < x->uses) y->uses = x->uses;
    if (y->op == TERM_JOIN && (rgb = with_signs(r,y)) != y) return finish(r,x,rgb);
    y = move_uniform(r,y);
    if (x->op == TERM_JOIN && x->width == 4 && x->base == BASE_FLOAT && r->cg->fragment) {
        for (uint32_t i = 0; i < r->roots.count; ++i) if (r->roots.items[i]->in[0] == x && (rgb = take_constants(r,y)) != NULL) return finish(r,x,rgb);
    }
    if (x->op == TERM_JOIN && x->width == 4 && (x->kept || stays_there(y->in[3],r->tests) || is_computed_there(y->in[0],y->in[3]))) return finish(r,x,y);
    if (x->op == TERM_JOIN && x->width == 4 && r->cg->fragment && is_number(y->in[3]) && is_open_sum(y->in[0])) return finish(r,x,y);
    if (x->op == TERM_JOIN && x->width == 4 && r->cg->fragment) { /* halves are merged when every operand is one row */
        int halves = 0, all = 1;
        for (unsigned k = 0; k < 4; ++k) {
            halves += is_operation(y->in[k]);
            all = all && y->in[k]->base == BASE_HALF && !is_number(y->in[k]);
        }
        Item like = *y;
        if (all) like.base = BASE_HALF;
        Item *z = halves ? merge_lanes(r,y->in,&like) : NULL;
        if (z && z->base == BASE_HALF && is_half_row(z->in[0]) && is_half_row(z->in[1])) return finish(r,x,move_uniform(r,z));
    }
    if (x->op == TERM_JOIN && x->width == 4 && (rgb = partial(r,y->in,y)) != NULL) return finish(r,x,rgb);
    if (x->op == TERM_JOIN && x->width == 4 && (rgb = leading_lanes(r,y)) != NULL) {
        int closed = 0;
        for (uint32_t i = 0; i < r->roots.count; ++i) closed = closed || r->roots.items[i]->in[0] == x;
        for (unsigned k = 0; k < 4 && closed == 1; ++k) if (is_texel(y->in[k])) closed = 2;
        if (closed < 2) {
            Item *z = vector_of(r,rgb,y->in[3]);
            if (z->op == TERM_JOIN || (!is_operation(rgb) && !is_operation(y->in[3])) || (z->base == BASE_HALF && is_half_row(z->in[0]) && is_half_row(z->in[1]))) y = z;
        }
    } else if (x->op == TERM_JOIN && x->width == 4 && r->p->cg->fragment) {
        int closed = 0;
        for (unsigned k = 0; k < 4; ++k) closed = closed || is_texel(y->in[k]);
        if (!closed) y = vector_from(r,y->in,y);
    }
    return finish(r,x,y);
}

static int is_simple_sum(const Item *x) { return (x->op == TERM_ADD || x->op == ITEM_SUBTRACT) && x->in[0]->op != TERM_MUL && x->in[1]->op != TERM_MUL; }
/* Whether the lanes in mask are literals or come from one value. */
static int is_row(Item *const *lane, unsigned mask) {
    const Item *from = NULL;
    int numbers = 1, same = 1;
    for (unsigned l = 0; l < 4; ++l) if (mask>>l & 1) {
        const Item *x = lane[l];
        numbers = numbers && is_number(x);
        if (x->op == ITEM_SWIZZLE) x = x->in[0];
        if (!from) from = x;
        same = same && x == from;
    }
    return numbers || same;
}
static int is_even_number(const Item *x) {
    for (unsigned l = 1; l < x->width; ++l) if (!is_number(x) || x->bits[l] != x->bits[0]) return 0;
    return is_number(x);
}
/* An operation with the untouched lanes of one of its operands and constants behind it is one operation. */
static Item *merge_row(Rewrite *r, Item *x, int output) {
    Item *in[2][4], *of[4], *lane[4], *sum = NULL, *part[2], *y;
    unsigned own = 0, others = 0, n = 0, first = 0;
    uint8_t place[4], at[4];
    for (unsigned l = 0; l < x->width; ++l) {
        Item *z = lane[l] = lane_of(r,x,l);
        int swizzle = z->op == ITEM_SWIZZLE && z->lane[0] <= LANE_W;
        of[l] = swizzle ? z->in[0] : z;
        at[l] = swizzle ? z->lane[0] : 0;
        if (of[l]->op != TERM_MUL && !is_simple_sum(of[l])) continue;
        if (sum && sum != of[l]) return NULL;
        sum = of[l];
        own |= 1u<<l;
    }
    if (!sum) return NULL;
    int product = sum->op == TERM_MUL;
    for (; first < 2 && !others; first += !others) {
        const Item *v = sum->op == ITEM_SUBTRACT && first ? NULL : register_of(sum->in[first],place);
        for (unsigned l = 0; l < x->width && v; ++l) if (!(own>>l & 1) && register_of(lane[l],place) == v && place[0] == l) others |= 1u<<l;
    }
    if (!others) for (first = 0; first < 2; ++first) { /* a register and one uniform value */
        const Item *u = sum->in[1-first];
        if (u->op == ITEM_SPLAT) u = u->in[0];
        if ((u->uniform || is_number(u)) && (u->width == 1 || is_even_number(u)) && sum->in[first]->width > 1 && register_of(sum->in[first],place)) break;
    }
    if (first == 2) return NULL;
    while ((own|others)>>n & 1) ++n;
    if (n < 2 || (own|others)>>n) return NULL;
    int constants = output && n < x->width && !sum->uniform; /* the secondary program multiplies them by one */
    for (unsigned l = n; l < x->width; ++l) constants = constants && is_number(lane[l]) && cg_constant_lane(lane[l]->bits[0]) >= 0 && (product || !others || is_value(lane[l],1.0f));
    if (constants) n = x->width;
    else if (!others) return NULL;
    for (unsigned l = 0; l < n; ++l) for (unsigned k = 0; k < 2; ++k) {
        int varying = k == first;
        Item *z = lane[l];
        if (own>>l & 1) in[k][l] = lane_of(r,sum->in[k],at[l]);
        else if (others>>l & 1) in[k][l] = varying ? z : constant(r,z,product ? 1.0f : 0.0f);
        else if (product) in[k][l] = varying == !others ? z : constant(r,z,1.0f);
        else if (sum->op == ITEM_SUBTRACT) in[k][l] = k ? constant(r,z,0.0f) : z;
        else in[k][l] = varying == (others || is_value(z,2.0f) || is_value(z,0.5f)) ? z : constant(r,z,0.0f);
    }
    for (unsigned k = 0; k < 2; ++k) {
        if (!is_row(in[k],own)) return NULL;
        part[k] = shared(r,new_item(r,TERM_JOIN,n,in[k],n),1);
    }
    y = two(r,sum->op,part[0],part[1],x);
    y->joined = 1;
    y = shared(r,y,1);
    if (n == x->width) return y;
    for (unsigned l = 0; l < x->width; ++l) of[l] = l < n ? lane_of(r,y,l) : lane[l];
    return shared(r,new_item(r,TERM_JOIN,x->width,of,x->width),1);
}
/* Notes which lanes of the inputs are read. */
static void note_reads(Rewrite *r, Item *x, unsigned lanes) {
    if (!(lanes & ~(unsigned)x->read)) return;
    x->read |= (uint8_t)lanes;
    if (x->op == ITEM_LEAF) {
        if (x->leaf->kind == TERM_INPUT) r->reads[x->leaf->leaf] |= (uint8_t)lanes;
        return;
    }
    for (unsigned k = 0; k < x->count; ++k) {
        unsigned mask = 0, whole = (1u<<x->in[k]->width)-1;
        if (x->op == ITEM_SWIZZLE) for (unsigned l = 0; l < x->width; ++l) mask |= lanes>>l & 1 && x->lane[l] <= LANE_W ? 1u<<x->lane[l] : 0;
        else if (x->op == TERM_JOIN) mask = lanes>>k & 1;
        else mask = x->in[k]->width == x->width ? lanes : whole;
        note_reads(r,x->in[k],mask & whole);
    }
}
/* The place of an input of one word among those like it, or -1. */
static int single_word(const Rewrite *r, const Item *x) {
    int n = 0;
    if (x->leaf->kind != TERM_INPUT) return -1;
    for (uint32_t i = 0; i <= x->leaf->leaf; ++i) {
        int single = r->reads[i] == 1 && i < r->p->graph->inputs.count && cg_is_coordinate(r->p->graph->inputs.items[i].semantic);
        if (i == x->leaf->leaf) return single ? n : -1;
        n += single;
    }
    return -1;
}
/* Whether two lanes are one operand as they are: 2 without a swizzle, 1 with one. */
static unsigned lie_together(const Rewrite *r, Item *a, Item *b) {
    uint8_t at[2];
    const Item *x = register_of(a,at), *y = register_of(b,at+1);
    if (equal_items(a,b)) return 1;
    if (x && x == y) return at[1] == at[0]+1 ? 2-(at[0] & 1) : (at[0]^1) == at[1];
    if (a->uniform && b->uniform) return 2;
    if (!x || !y) return !x && !y && !a->uniform && !b->uniform ? 2 : 0;
    int first = single_word(r,x), second = single_word(r,y);
    if (at[0] || at[1] || first < 0 || second < 0) return 0;
    return second == first+1 ? 2u-(unsigned)(first & 1) : (first^1) == second;
}
/* Whether two lanes come from one variable. */
static int is_vector_pair(Item *const *lane) {
    uint8_t at[2];
    const Item *x = register_of(lane[0],at);
    return x && x == register_of(lane[1],at+1) && at[0] != at[1];
}
static Item *merge_coordinate(Rewrite *r, Item *x, int inner);
/* The two lanes of an operand of a coordinate. */
static Item *coordinate_operand(Rewrite *r, Item *const *lane, const Item *like, int inner) {
    if (inner && lane[0]->uniform && lane[1]->uniform && (is_number(lane[0]) || is_number(lane[1])) && !equal_items(lane[0],lane[1])) { /* single literals are put together */
        Item *y = new_item(r,TERM_JOIN,2,lane,2);
        y->base = like->base;
        y->gathered = 1;
        return y;
    }
    for (unsigned l = 0; l < 2; ++l) { /* a register provides some constants itself */
        Item *z = lane[l], *of = lane[1-l];
        if (!is_number(z) || is_number(of) || !(is_value(z,0.0f) || is_value(z,1.0f) || is_value(z,2.0f) || is_value(z,0.5f))) continue;
        Item *from = of->op == ITEM_SWIZZLE ? of->in[0] : of, *y = new_item(r,ITEM_SWIZZLE,2,&from,1);
        if (from->op != ITEM_LEAF) break;
        y->base = of->base;
        y->place = of->place;
        y->lane[1-l] = of->op == ITEM_SWIZZLE ? of->lane[0] : LANE_X;
        y->lane[l] = is_value(z,0.0f) ? LANE_0 : is_value(z,1.0f) ? LANE_1 : is_value(z,2.0f) ? LANE_2 : LANE_HALF;
        return shared(r,y,1);
    }
    Item *y = new_item(r,TERM_JOIN,2,lane,2), *z;
    y->base = like->base;
    y = shared(r,y,1);
    if ((z = with_signs(r,y)) != y) return z;
    z = merge_coordinate(r,y,1);
    return z ? z : y;
}
/* Both lanes of a coordinate are computed at once when they are the same operation, inside of it only if no operand is copied for that. */
static Item *merge_coordinate(Rewrite *r, Item *x, int inner) {
    Item *of[2], *in[2][2], *part[2], *y;
    uint8_t at[2], place = 0, other = 0;
    if (r->cg->fragment && !inner && x->width == 2 && (y = take_constants(r,x)) != NULL) return y;
    if (x->op != TERM_JOIN || x->width != 2) return NULL;
    for (unsigned l = 0; l < 2; ++l) {
        int swizzle = x->in[l]->op == ITEM_SWIZZLE && x->in[l]->lane[0] <= LANE_W;
        of[l] = swizzle ? x->in[l]->in[0] : x->in[l];
        at[l] = swizzle ? x->in[l]->lane[0] : 0;
    }
    for (unsigned l = 0; l < 2; ++l) if (of[l]->op == TERM_MUL || is_simple_sum(of[l])) for (unsigned k = 0; k < 2; ++k) { /* the other lane is a register beside the varying one */
        const Item *v = of[l]->op == ITEM_SUBTRACT && k ? NULL : register_of(lane_of(r,of[l]->in[k],at[l]),&place), *o = register_of(x->in[1-l],&other);
        Item *z = lane_of(r,of[l]->in[1-k],at[l]);
        if (!v || v != o || place != l || other != 1-l) continue;
        Item *selected = z->op == ITEM_SWIZZLE ? z->in[0] : z;
        y = new_item(r,ITEM_SWIZZLE,2,&selected,1);
        y->base = z->base;
        y->place = z->place;
        y->lane[l] = z->op == ITEM_SWIZZLE ? z->lane[0] : LANE_X;
        y->lane[1-l] = of[l]->op == TERM_MUL ? LANE_1 : LANE_0;
        part[1-k] = shared(r,y,1);
        part[k] = shared(r,new_item(r,TERM_JOIN,2,(Item *[2]){l ? x->in[0] : lane_of(r,of[0]->in[k],at[0]),l ? lane_of(r,of[1]->in[k],at[1]) : x->in[1]},2),1);
        y = two(r,of[l]->op,part[0],part[1],x);
        y->joined = 1;
        return shared(r,y,1);
    }
    if (of[0] != of[1] && of[0]->op == of[1]->op && of[0]->op >= TERM_RCP && of[0]->op <= TERM_EXP && x->in[0] == of[0] && x->in[1] == of[1]) { /* their arguments are computed together */
        y = shared(r,new_item(r,TERM_JOIN,2,(Item *[2]){of[0]->in[0],of[1]->in[0]},2),1);
        y = merge_coordinate(r,y,inner);
        if (!y) return NULL;
        for (unsigned l = 0; l < 2; ++l) in[0][l] = shared(r,with(r,of[l],(Item *[4]){lane_of(r,y,l)}),1);
        return shared(r,with(r,x,in[0]),1);
    }
    if (of[0] == of[1] || of[0]->op != of[1]->op || !(is_chain(of[0]->op) || of[0]->op == ITEM_SUBTRACT || of[0]->op == TERM_FRACTION)) return NULL;
    unsigned good = 0;
    int possible = 1;
    for (unsigned k = 0; k < 2; ++k) {
        for (unsigned l = 0; l < 2; ++l) in[k][l] = lane_of(r,of[l]->in[k],at[l]);
        unsigned n = lie_together(r,in[k][0],in[k][1]);
        good += n;
        possible = possible && n;
    }
    if (inner && is_chain(of[0]->op) && !(possible && good > 3)) { /* the operands of the second lane may stand in the other order */
        unsigned first = lie_together(r,in[0][0],in[1][1]), second = lie_together(r,in[1][0],in[0][1]);
        if (first && second && (!possible || first+second > good)) {
            Item *z = in[0][1];
            in[0][1] = in[1][1];
            in[1][1] = z;
            possible = 1;
            good = first+second;
        }
    }
    if (inner && (!possible || good < 3)) return NULL;
    if (inner && is_chain(of[0]->op) && is_vector_pair(in[0]) && !is_vector_pair(in[1])) for (unsigned l = 0; l < 2; ++l) { /* lanes of a vector come second */
        Item *z = in[0][l];
        in[0][l] = in[1][l];
        in[1][l] = z;
    }
    for (unsigned k = 0; k < 2; ++k) part[k] = coordinate_operand(r,in[k],x,inner || of[0]->op == TERM_FRACTION);
    y = two(r,of[0]->op,part[0],part[1],x);
    y->joined = 1;
    y->merged = !inner;
    y->nested = (uint8_t)inner;
    return shared(r,y,1);
}
static Item *join_rows(Rewrite *r, Item *x) {
    Item *in[4], *y = known(r,x), *z;
    int output = 0;
    if (y) return y;
    for (unsigned k = 0; k < x->count; ++k) in[k] = join_rows(r,x->in[k]);
    y = shared(r,with(r,x,in),1);
    if ((z = with_signs(r,y)) != y) return finish(r,x,z);
    for (uint32_t i = 0; i < r->roots.count; ++i) output = output || r->roots.items[i]->in[0] == x;
    if ((x->op == TERM_JOIN || (x->op == ITEM_SWIZZLE && x->width > 2 && x->lane[x->width-1] >= LANE_0)) && (z = merge_row(r,y,output)) != NULL) y = z;
    return finish(r,x,y);
}

/* To terms ----------------------------------------------------------------- */

static Use value_of(Rewrite *r, Item *x);
/* Functions have one lane, so one of a vector is one for each of them. */
static Use function_of(Rewrite *r, const Item *x, const Use *in) {
    Ref lane[4];
    for (unsigned i = 0; i < x->width; ++i) {
        uint8_t from = (uint8_t)i;
        Use one = term_pick(in,&from,1);
        lane[i] = (Ref){term_make(r->p,(TermKind)x->op,x->base,1,&one,1,x->place),0,0,0,0,0};
    }
    return term_use(r->p,lane,x->width);
}
static Use whole(Term *t) { return (Use){t,{0,(uint8_t)(t->width > 1),(uint8_t)(t->width > 2 ? 2 : 0),(uint8_t)(t->width > 3 ? 3 : 0)},0,0,0,0,0,0,NULL,0,0}; }

/* An operand of an operation of the given width. */
static Use operand(Rewrite *r, Item *x, unsigned width) {
    Use u = value_of(r,x);
    if (x->width == 1 && width > 1) for (unsigned i = 1; i < 4; ++i) u.lane[i] = i < width ? u.lane[0] : 0;
    return u;
}
static Use made(Rewrite *r, const Item *x, TermKind kind, const Use *in, unsigned count) {
    Term *t = term_test(r->p,kind,x->base,kind == TERM_DOT ? x->in[0]->width : x->width,in,count,x->place,x->part);
    t->wide = x->wide;
    t->taken = x->taken;
    if (x->merged || x->alone) t->unfused = 1;
    if (x->tested == 2 && r->cg->fragment) t->firm = 1;
    if (x->nested) t->nested = 1;
    if (x->narrow) t->narrow = 1;
    t->alike = x->alike;
    if (x->gathers) t->gathers = 1;
    if (x->minus) t->minus = 1;
    t->twin = x->twin;
    t->body = x->body;
    t->both = x->both;
    t->returned = x->returned;
    return whole(t);
}
static int has_constant_lane(const Item *x) {
    int constant = 0;
    for (unsigned l = 0; l < x->width && x->op == ITEM_SWIZZLE; ++l) constant |= x->lane[l] > LANE_W;
    return constant;
}
/* Whether anything else reads the product that x converts. */
static int is_read_again(const Item *x) {
    while (x->op == ITEM_NEGATE || x->op == ITEM_CONVERT || x->op == ITEM_SWIZZLE) {
        if (x->op == ITEM_CONVERT && x->uses > 1) return 1;
        x = x->in[0];
    }
    return x->uses > 1;
}
static Item *unsigned_item(Item *x, int *negative) {
    for (; x->op == ITEM_NEGATE || (x->op == ITEM_CONVERT && !is_packed(x)); x = x->in[0]) *negative ^= x->op == ITEM_NEGATE;
    return x;
}

/* The product of floats in the first lanes of a merged sum of halves, with zeros in the other lanes of its factors. */
static Item *open_product(Rewrite *r, const Item *x, Item *m) {
    unsigned own = 0;
    if (!x->joined || x->base != BASE_HALF || !has_constant_lane(m) || m->in[0]->op != ITEM_CONVERT || is_packed(m->in[0])) return NULL;
    Item *of = m->in[0]->in[0], *in[2];
    if (of->op != TERM_MUL || of->uses > 1) return NULL;
    for (unsigned l = 0; l < m->width; ++l) {
        if (m->lane[l] > LANE_0) return NULL;
        own |= (unsigned)(m->lane[l] <= LANE_W)<<l;
    }
    for (unsigned k = 0; k < 2; ++k) if (!(in[k] = with_constants(r,of->in[k],own,m->lane,LANE_0))) return NULL;
    Item *y = two(r,TERM_MUL,in[0],in[1],of);
    y->width = m->width;
    return shared(r,y,1);
}

/* x+floor(y) is -fraction(-x,y) and x-floor(y) is fraction(x,y). Returns 0 for other sums. */
static int rounded(Rewrite *r, Item *x, Use *out) {
    if (!is_sum(x->op) || x->apart) return 0;
    for (unsigned k = 0; k < 2; ++k) {
        int q = x->op == ITEM_SUBTRACT && k == 1, p = x->op == ITEM_SUBTRACT && k == 0;
        Item *f = unsigned_item(x->in[k],&q), *o = unsigned_item(x->in[1-k],&p);
        if (f->op != TERM_FRACTION || !is_value(f->in[0],0) || f->uniform) continue;
        if (o->op == TERM_MUL) return 0;
        Use in[2] = {operand(r,o,x->width),operand(r,f->in[1],x->width)};
        in[0].negative ^= (uint8_t)(p^q);
        /* f stands for minus the floor */
        *out = made(r,x,TERM_FRACTION,in,2);
        out->negative = (uint8_t)q;
        return 1;
    }
    return 0;
}

/* The product of a difference that became part of a longer sum takes the sign into its first operation. */
static int sinks_sign(const Rewrite *r, const Item *x, unsigned k) {
    const Item *n = x->in[k];
    if (!r->cg->fragment || n->uniform) return 0;
    return x->op == ITEM_SUBTRACT ? k && x->in[0]->op == TERM_ADD : n->op == ITEM_NEGATE && n->class == CLASS_SUM;
}

/* Whether anything else reads x or the value of which it is a part. */
static int is_shared(const Item *x) {
    while (x->uses <= 1 && (x->op == ITEM_SWIZZLE || x->op == ITEM_SPLAT || x->op == ITEM_NEGATE || x->op == ITEM_CONVERT)) x = x->in[0];
    return x->uses > 1;
}
/* Whether x has the first three lanes of a product of floats of which the last one is read as well, see leads_product. */
static int adds_product(const Rewrite *r, const Item *sum, const Item *x) {
    if (!r->cg->fragment || sum->width != 3 || sum->uniform || x->op != ITEM_SWIZZLE || x->lane[0] != LANE_X || x->lane[1] != LANE_Y || x->lane[2] != LANE_Z) return 0;
    x = x->in[0];
    return x->op == TERM_MUL && x->width == 4 && x->base == BASE_FLOAT && !x->uniform && !x->joined && !x->tested;
}
/* Whether the value of halves of which x is a conversion to floats has other readers. */
static int is_converted_again(const Item *x) {
    while (x->op == ITEM_NEGATE || x->op == ITEM_SWIZZLE) { if (x->uses > 1) return 1; x = x->in[0]; }
    return x->op == ITEM_CONVERT && (x->uses > 1 || x->in[0]->uses > 1);
}
static Use build_value(Rewrite *r, Item *x) {
    Use in[4], u;
    int flip[2] = {0,0};
    Item *a, *b;
    switch (x->op) {
    case ITEM_LEAF: return whole(x->leaf);
    case ITEM_CONVERT:
        u = value_of(r,x->in[0]);
        return is_packed(x) ? made(r,x,TERM_COPY,&u,1) : u;
    case ITEM_NUMBER: {
        Ref lane[4];
        for (unsigned i = 0; i < x->width; ++i) lane[i] = term_literal(r->p,x->base,x->bits[i]);
        return term_use(r->p,lane,x->width);
    }
    case ITEM_NEGATE:
        a = unsigned_item(x,flip);
        if (flip[0] && a->op == TERM_RCP && a->uses <= 1) {
            u = operand(r,a->in[0],a->width);
            u.negative ^= 1;
            return a->width > 1 ? function_of(r,a,&u) : made(r,a,TERM_RCP,&u,1);
        }
        u = value_of(r,a);
        u.negative ^= (uint8_t)flip[0];
        return u;
    case ITEM_ABSOLUTE:
        u = value_of(r,x->in[0]);
        u.absolute = 1;
        u.negative = 0;
        return u;
    case ITEM_SPLAT: return operand(r,x->in[0],x->width);
    case TERM_COPY: return whole(term_signs(r->p,x->width,x->flips,x->place));
    case ITEM_SWIZZLE:
        u = value_of(r,x->in[0]);
        in[0] = u;
        for (unsigned l = 0; l < x->width && u.negative; ++l) if (x->lane[l] > LANE_0) { /* constants do not take the sign of the value beside them */
            static const uint32_t constants[] = {0,0x3f800000u,0x40000000u,0x3f000000u};
            Ref lane[4];
            for (unsigned i = 0; i < x->width; ++i) lane[i] = x->lane[i] >= LANE_0 ? term_literal(r->p,x->base,constants[x->lane[i]-LANE_0]) : term_ref(r->p,&u,x->lane[i]);
            return term_use(r->p,lane,x->width);
        }
        for (unsigned i = 0; i < 4; ++i) u.lane[i] = i >= x->width ? 0 : x->lane[i] >= LANE_0 ? x->lane[i] : in[0].lane[x->lane[i]];
        u.selected = x->width > 1 && !x->flips;
        return u;
    case TERM_JOIN: {
        Ref lane[4];
        if (x->gathered) {
            for (unsigned i = 0; i < 2; ++i) in[i] = operand(r,x->in[i],1);
            u = whole(term_make(r->p,TERM_JOIN,x->base,2,in,2,x->place));
            u.of->gathered = 1;
            return u;
        }
        for (unsigned i = 0; i < x->count; ++i) { u = value_of(r,x->in[i]); lane[i] = term_ref(r->p,&u,0); }
        u = term_use(r->p,lane,x->width);
        if (x->copied_last && u.of->kind == TERM_JOIN) u.of->copied_last = 1;
        return u;
    }
    case TERM_ADD: case ITEM_SUBTRACT: {
        if (rounded(r,x,&u)) return u;
        flip[1] = x->op == ITEM_SUBTRACT;
        a = unsigned_item(x->in[0],flip);
        b = unsigned_item(x->in[1],flip+1);
        /* The second operand's product joins the sum, or else the first one's. Products of halves join a sum of floats after the others. */
        int after[2] = {a->base != x->base, b->base != x->base};
        const Term *negated = NULL;
        unsigned order = a->op == TERM_MUL && b->op == TERM_MUL && (after[0] != after[1] ? after[1] : after[1] || (b->uses > 1 && a->uses <= 1));
        for (unsigned n = 0; n < 2; ++n) {
            unsigned k = n ^ !order;
            Item *m = k ? b : a, *o = k ? a : b, *f = open_product(r,x,m);
            if (f) { m = f; after[k] = 1; }
            const uint8_t *pick = NULL;
            if (x->base == BASE_HALF && r->cg->fragment && m->op == ITEM_SWIZZLE && !has_constant_lane(m) && m->in[0]->op == ITEM_CONVERT && !is_packed(m->in[0]) && m->in[0]->in[0]->op == TERM_MUL) {
                pick = m->lane;
                m = m->in[0]->in[0];
                after[k] = 1;
            }
            if (x->base == BASE_HALF && after[k] && is_read_again(x->in[k])) continue; /* the converted product is read as it is */
            if (m->op == TERM_MUL && x->base == BASE_FLOAT && m->base == BASE_HALF && adds_product(r,x,o)) continue; /* the lanes of the product of floats are added to it */
            if (m->op == TERM_MUL && r->cg->fragment && x->base == BASE_FLOAT && m->base == BASE_HALF && is_converted_again(x->in[k]) && m->width > 1) continue; /* halves are not multiplied again */
            if (m->op != TERM_MUL || (m->tested == 2 && r->cg->fragment) || m->joined || x->merged || (x->joined && (x->base == BASE_HALF || after[k]) && has_constant_lane(o)) || !term_same_block(r->p,m->place,x->place)) continue;
            if (m->uniform != x->uniform) {
                u = value_of(r,m);
                u.of->kept = 1;
                if (k && flip[1] && (x->width == 1 || !flip[0]) && u.of->kind == TERM_MUL && m->width == x->width) negated = u.of; /* its product is computed with the other sign */
                break;
            }
            for (unsigned i = 0; i < 2; ++i) {
                in[i] = operand(r,m->in[i],pick ? m->width : x->width);
                if (pick) in[i] = term_pick(in+i,pick,x->width);
            }
            int first = x->base == BASE_HALF && after[k] && r->cg->fragment, sign = in[0].negative^in[1].negative^flip[k]; /* the product has its sign before it is converted */
            in[!first].negative = (uint8_t)sign;
            in[first].negative = 0;
            if (sign && !after[k] && sinks_sign(r,x,k)) for (unsigned i = 0; i < 2; ++i) {
                Term *q = in[i].of;
                int whole = m->in[i]->op != TERM_JOIN; /* the parts of a vector may have other readers, and constants beside them take no sign */
                for (unsigned l = 0; l < x->width; ++l) whole = whole && in[i].lane[l] <= LANE_W;
                if (q->kind != TERM_MUL || q->secondary || !whole || is_shared(m->in[i]) || in[i].absolute) continue;
                in[!first].negative = 0;
                q->in[0].negative ^= 1;
                break;
            }
            in[2] = operand(r,o,x->width);
            in[2].negative ^= (uint8_t)flip[1-k];
            u = made(r,x,TERM_MAD,in,3);
            if (u.of->kind == TERM_MAD) { u.of->product = m->place; u.of->minus = m->minus; }
            if (after[k] && u.of->kind == TERM_MAD) u.of->fused = (uint8_t)(k ? 2 : 1);
            return u;
        }
        in[0] = operand(r,a,x->width);
        in[1] = operand(r,b,x->width);
        if (negated && !in[1].negative && !in[1].absolute) {
            Use f[2] = {negated->in[0],negated->in[1]};
            f[0].negative ^= 1;
            in[1] = made(r,b,TERM_MUL,f,2);
            in[1].of->kept = 1;
            flip[1] = 0;
        }
        in[0].negative ^= (uint8_t)flip[0];
        in[1].negative ^= (uint8_t)flip[1];
        int turn = flip[1] && !flip[0] && b->op != TERM_MUL;
        if (turn) { u = in[0]; in[0] = in[1]; in[1] = u; }
        u = made(r,x,TERM_ADD,in,2);
        if (turn && u.of->kind == TERM_ADD) u.of->reversed = 1;
        return u;
    }
    default:
        for (unsigned k = 0; k < x->count; ++k) in[k] = operand(r,x->in[k],x->op == TERM_DOT || x->op == TERM_SHADOW ? x->in[k]->width : x->op == TERM_SAMPLE ? x->leaf->lanes : x->width);
        if (x->op == TERM_SAMPLE) {
            Term like = *x->leaf;
            like.place = x->place;
            Term *t = term_iterated(r->p,&like,in);
            if (t) { t->settled |= t->place == like.place; return whole(t); }
            return whole(term_sample(r->p,&like,in,x->count));
        }
        if (x->width > 1 && x->op >= TERM_SQRT && x->op <= TERM_EXP) return function_of(r,x,in);
        if (x->op == TERM_SHADOW) in[1].of->around = in[0].of;
        return made(r,x,(TermKind)x->op,in,x->count);
    }
}
static Use value_of(Rewrite *r, Item *x) {
    if (!x->value.of) x->value = build_value(r,x);
    return x->value;
}

/* Terms -------------------------------------------------------------------- */

typedef LIST(Term *) Terms;
typedef struct {
    Rewrite *r;
    Program *p;
    Cg *cg;
    Terms order, all, roots, tops;
} Fusion;

static void find_terms(Fusion *f, Term *t) {
    if (t->issued) return;
    t->issued = 1;
    t->label = -1;
    t->users.count = 0;
    t->users.items = NULL;
    *PUSH(f->cg,f->all) = t;
    for (unsigned k = 0; k < t->count; ++k) find_terms(f,t->in[k].of);
}
static void find_users(Fusion *f) {
    f->all.count = 0;
    for (uint32_t i = 0; i < f->roots.count; ++i) find_terms(f,f->roots.items[i]);
    for (uint32_t i = 0; i < f->all.count; ++i) f->all.items[i]->issued = 0;
    for (uint32_t i = 0; i < f->all.count; ++i) for (unsigned k = 0; k < f->all.items[i]->count; ++k) {
        Term *t = f->all.items[i], *x = t->in[k].of;
        unsigned j = 0;
        while (j < k && t->in[j].of != x) ++j;
        if (j == k) *PUSH(f->cg,x->users) = t;
    }
}
static int is_tree(const Term *t) { return !term_is_leaf(t) && (t->users.count != 1 || t->put_out || t->kind == TERM_SAMPLE); }

/* A fraction reads its operand twice. It is computed before other values. */
static int is_twofold(const Term *t) { return t->kind == TERM_FRACTION && t->in[0].of == t->in[1].of; }
/* As in select.c, before anything moves to the secondary program. Joins are no instructions here. */
static int is_repeated(const Use *u, unsigned width) {
    for (unsigned l = 1; l < width; ++l) if (u->lane[l] != u->lane[0]) return 0;
    return 1;
}
/* A vector with the product of two numbers, which stays one of single lanes. */
static int adds_number(const Term *t) {
    return t->kind == TERM_MAD && t->width > 2 && t->base == BASE_FLOAT && is_repeated(t->in,t->width) && is_repeated(t->in+1,t->width) && !is_repeated(t->in+2,t->width) && t->in[0].of != t->in[1].of;
}
static int label(Term *t);
static unsigned need_of_operands(const Term *t, int *lowest, int *highest) {
    int low = 0, high = 0;
    unsigned n = 0;
    for (unsigned k = 0; k < t->count; ++k) {
        Term *x = t->in[k].of;
        unsigned j = 0;
        int value;
        while (j < k && t->in[j].of != x) ++j;
        if (j < k) continue;
        if (k < 2 && term_is_uniform(x) && adds_number(t)) continue;
        if (x->kind == TERM_LITERAL) value = 0;
        else if (x->turn && !t->turn && x->kind != TERM_UNIFORM) value = 1; /* it stands ready behind the discard */
        else if (x->users.count != 1 || x->put_out) continue;
        else value = term_is_leaf(x) ? x->kind != TERM_UNIFORM : label(x);
        if (!n || value < low) low = value;
        if (!n || value > high) high = value;
        ++n;
    }
    *lowest = low;
    *highest = high;
    return n;
}
static int label(Term *t) {
    if (t->label >= 0) return t->label;
    int low, high;
    unsigned n = need_of_operands(t,&low,&high);
    return t->label = !n ? 1 : n == 1 ? high+is_twofold(t) : high+(high == low);
}
static unsigned ordered_kids(const Term *t, Term **kids) {
    unsigned n = 0;
    for (unsigned k = 0; k < t->count; ++k) {
        Term *x = t->in[k].of;
        unsigned j = 0;
        if (term_is_leaf(x) || is_tree(x)) continue;
        while (j < n && kids[j] != x) ++j;
        if (j == n) kids[n++] = x;
    }
    for (unsigned i = 1; i < n; ++i) for (unsigned j = i; j > 0 && (is_twofold(kids[j]) == is_twofold(kids[j-1]) ? label(kids[j]) > label(kids[j-1]) : is_twofold(kids[j])); --j) {
        Term *x = kids[j]; kids[j] = kids[j-1]; kids[j-1] = x;
    }
    return n;
}
static void order_tree(Fusion *f, Term *t) {
    Term *kids[4];
    unsigned n = ordered_kids(t,kids);
    if (t->issued) return;
    for (unsigned i = 0; i < n; ++i) order_tree(f,kids[i]);
    t->issued = 1;
    t->at = f->order.count;
    *PUSH(f->cg,f->order) = t;
}
/* Whether an operand stands in front of this one already. A value that is read twice is visited once. */
static int is_met(const Term *t, unsigned k) {
    for (unsigned j = 0; j < k; ++j) if (t->in[j].of == t->in[k].of) return 1;
    return 0;
}
static int is_ready(const Term *t) {
    for (unsigned k = 0; k < t->count; ++k) {
        const Term *x = t->in[k].of;
        if (term_is_leaf(x) || is_met(t,k)) continue;
        if (is_tree(x) ? !x->issued : !is_ready(x)) return 0;
    }
    return 1;
}
/* The lanes of a color come one after the other, see issue_chain in select.c. */
static int order_chain(Fusion *f) {
    Term *lanes[4], *kids[4];
    unsigned n = 0;
    if (!f->cg->fragment || f->p->results.count != 1 || f->roots.count > 4) return 0;
    for (uint32_t i = 0; i < f->roots.count; ++i) {
        Term *x = f->roots.items[i];
        if (term_is_leaf(x) || (n && lanes[n-1] == x)) continue;
        if (x->width != 1 || x->base == BASE_HALF || x->users.count || x->issued || !is_ready(x)) return 0;
        for (unsigned k = 0; k < n; ++k) if (lanes[k] == x) return 0;
        lanes[n++] = x;
    }
    if (n < 2) return 0;
    int need[4];
    need[0] = label(lanes[0]);
    for (unsigned i = 1; i < n; ++i) {
        int low, high;
        unsigned found = need_of_operands(lanes[i],&low,&high);
        if (!found || need[i-1] < low) low = need[i-1];
        if (!found || need[i-1] > high) high = need[i-1];
        need[i] = found ? high+(high == low) : high;
    }
    for (unsigned i = n; i-- > 1;) {
        unsigned count = ordered_kids(lanes[i],kids);
        for (unsigned k = 0; k < count; ++k) if (label(kids[k]) >= need[i-1]) order_tree(f,kids[k]);
    }
    for (unsigned i = 0; i < n; ++i) order_tree(f,lanes[i]);
    return 1;
}
static int note_height(Term *t) {
    int height = t->users.count ? 0 : t->height;
    if (t->tall) return t->height;
    t->tall = 1;
    for (uint32_t i = 0; i < t->users.count; ++i) if (note_height(t->users.items[i]) >= height) height = t->users.items[i]->height+1;
    if (height > t->height) t->height = height;
    return t->height;
}
/* What a discard needs is evaluated before it. */
static void take_turn(Term *t, uint32_t turn) {
    if (t->turn) return;
    t->turn = turn;
    for (unsigned k = 0; k < t->count; ++k) take_turn(t->in[k].of,turn);
}
/* Whether a value reads a uniform that other operations read as well. It is loaded for all of them, which waits for everything else. */
static int waits_for_uniform(const Term *t) {
    for (unsigned k = 0; k < t->count; ++k) {
        const Term *x = t->in[k].of;
        if (x->kind == TERM_UNIFORM ? x->width > 1 && x->users.count > 1 : !term_is_leaf(x) && !is_met(t,k) && !is_tree(x) && waits_for_uniform(x)) return 1;
    }
    return 0;
}
static int comes_before(const Fusion *f, Term *a, Term *b) {
    if (a->turn != b->turn) return a->turn-1u < b->turn-1u;
    if (label(a) != label(b)) return label(a) > label(b);
    if (f->cg->fragment && waits_for_uniform(a) != waits_for_uniform(b)) return waits_for_uniform(b);
    if (!f->cg->fragment || !a->users.count || !b->users.count) return 0;
    return a->height > b->height || (a->height == b->height && a->place < b->place);
}
static void order_terms(Fusion *f) {
    for (uint32_t i = 0; i < f->all.count; ++i) f->all.items[i]->height = -1, f->all.items[i]->put_out = 0;
    for (uint32_t i = 0; i < f->roots.count; ++i) f->roots.items[i]->put_out = 1;
    for (uint32_t i = f->roots.count, n = 0; i-- > 0;) if (!term_is_leaf(f->roots.items[i])) f->roots.items[i]->height = f->cg->fragment ? (int)n++ : 0; /* a lane is written behind those before it */
    for (uint32_t i = 0; i < f->all.count; ++i) note_height(f->all.items[i]);
    f->order.count = 0;
    for (uint32_t i = 0; i < f->all.count; ++i) f->all.items[i]->turn = 0;
    for (uint32_t i = 0, n = 0; i < f->p->results.count; ++i) for (unsigned k = 0; k < f->p->results.items[i].width; ++k, ++n) if (f->p->results.items[i].test) take_turn(f->roots.items[n],i+1);
    for (;;) {
        Term *best = NULL;
        for (uint32_t i = 0; i < f->all.count; ++i) {
            Term *t = f->all.items[i];
            if (t->issued || !is_tree(t) || !is_ready(t)) continue;
            if (!best || comes_before(f,t,best)) best = t;
        }
        if (!best) break;
        if (best->users.count || !order_chain(f)) order_tree(f,best);
    }
    for (uint32_t i = 0; i < f->all.count; ++i) f->all.items[i]->issued = f->all.items[i]->tall = 0, f->all.items[i]->turn = 0;
}

/* An operand that is the whole term, or its only lane in all places. */
/* A mad of halves reads no constants beside lanes. */
static int is_open_half(const Term *m, const Use *u, const Use *o) {
    int constant = 0;
    for (unsigned l = 0; l < m->width; ++l) constant |= o->lane[l] > LANE_W;
    return constant && (m->base == BASE_HALF || u->of->base == BASE_HALF);
}
static int takes_all(const Use *u, unsigned width) {
    for (unsigned i = 0; i < width; ++i) if (u->lane[i] != (u->of->width == 1 ? 0 : i)) return 0;
    return !u->absolute && (u->of->width == 1 || u->of->width == width);
}
static Use inner_use(const Use *u, unsigned k, unsigned width) { return term_pick(u->of->in+k,u->lane,width); }

static int is_same(const Use *a, const Use *b) { return a->of == b->of && a->lane[0] == b->lane[0] && a->negative == b->negative && a->absolute == b->absolute; }

/* (x*u)*v is x*(v*u) when v is known before the inner product. */
static void exchange_factors(Fusion *f) {
    for (uint32_t i = 0; i < f->order.count; ++i) {
        Term *m = f->order.items[i];
        if (m->kind != TERM_MUL || m->unfused || term_is_uniform(m)) continue;
        for (unsigned n = 0; n < 2; ++n) {
            unsigned k = 1-n, j = 0;
            Use o = m->in[k], u = m->in[1-k];
            if (!term_is_uniform(o.of) || u.of->kind != TERM_MUL || term_is_uniform(u.of) || u.of->users.count > 1 || (f->cg->fragment && u.of->put_out) || !takes_all(&u,m->width)) continue;
            while (j < 2 && (term_is_uniform(u.of->in[j].of) || !term_is_uniform(u.of->in[1-j].of))) ++j;
            if (j == 2 || (!term_is_leaf(o.of) && o.of->at > u.of->at)) continue;
            Use in[2] = {inner_use(&u,0,m->width),inner_use(&u,1,m->width)}, v = in[j];
            in[j] = o;
            if (!j && m->width == 1 && m->base == BASE_FLOAT && !term_is_leaf(v.of) && v.of->width > 1) { in[0] = in[1]; in[1] = o; } /* a lane of a vector that is computed elsewhere */
            if (f->cg->fragment && j && m->width == 4 && in[0].of->width == 1 && term_is_leaf(in[0].of) && (o.of->width == 1 || o.lane[3] > LANE_W) && !in[0].negative && !in[0].absolute && !o.negative && !o.absolute) { /* the later one of two numbers comes first */
                in[1] = in[0];
                in[0] = o;
            }
            if (f->cg->fragment && !j && m->width == 1 && m->base == BASE_FLOAT && term_is_leaf(v.of) && v.lane[0] != LANE_X && in[1].lane[0] == LANE_X) { /* the first lane of a variable comes first in a product */
                in[0] = in[1];
                in[1] = o;
            }
            Term *q = NULL;
            for (uint32_t t = 0; t < f->p->terms.count && !q; ++t) { /* another lane has the same product */
                Term *y = f->p->terms.items[t];
                if (y->kind != TERM_MUL || y->width != 1 || m->width != 1 || y->base != u.of->base || !term_is_uniform(y)) continue;
                if (is_same(y->in,in) && is_same(y->in+1,in+1)) q = y;
                else if (is_same(y->in,in+1) && is_same(y->in+1,in)) q = y;
            }
            if (!q) {
                q = NEW(f->cg,Term);
                *q = *u.of;
                q->width = m->width;
                q->live = (uint8_t)((1u<<m->width)-1);
                memcpy(q->in,in,sizeof in);
                q->users.count = 0;
                q->kept = q->raised = 1;
                q->narrow = (uint8_t)f->cg->fragment;
                *PUSH(f->cg,f->p->terms) = q;
            }
            ++q->users.count;
            m->in[1-k] = whole(q);
            m->in[1-k].negative = u.negative;
            m->in[k] = v;
            if (f->cg->fragment && m->width == 4 && !k && o.of->width == 1 && o.lane[3] == o.lane[0]) { /* the uniforms of a color that one number scales come first */
                m->in[0] = m->in[1];
                m->in[1] = v;
            }
            break;
        }
    }
}

/* An operand that is a product of floats behind which there are zeros or ones. Both factors have these as well. */
static int takes_open(const Use *u, unsigned width) {
    unsigned n = u->of->width;
    if (u->of->kind != TERM_MUL || u->of->users.count > 1 || u->absolute || width != 4 || n < 2 || n > 3) return 0;
    for (unsigned i = 0; i < 4; ++i) if (i < n ? u->lane[i] != i : u->lane[i] != u->lane[n]) return 0;
    return u->lane[n] == LANE_0 || (u->lane[n] == LANE_1 && !u->negative);
}
/* Factors that come behind the others when constants are added to both: one lane of a register in all places, and what a
 * function returns. */
static int is_last_factor(const Use *u, unsigned width) {
    if (u->absolute) return -1;
    if (u->of->kind == TERM_FRACTION || term_is_scalar(u->of)) return 1;
    if (u->of->kind == TERM_ADD && u->of->width == 1) for (unsigned k = 0; k < 2; ++k) if (u->of->in[k].of->kind == TERM_FRACTION) return 1;
    if (!term_is_leaf(u->of)) return 0;
    for (unsigned a = 0; a < width; ++a) for (unsigned b = a+1; b < width; ++b) if (u->lane[a] == u->lane[b]) return 1;
    return 0;
}
/* Whether m is the last operation of a color, which halves take: all lanes, or three beside a lane of a texel. */
static int is_final_sum(const Fusion *f, const Term *m) {
    if (!f->cg->fragment || m->base != BASE_FLOAT || m->width < 3) return 0;
    for (uint32_t i = 0; i < f->p->results.count; ++i) {
        const Result *q = f->p->results.items+i;
        unsigned n = 0;
        if (q->test || q->width != 4) continue;
        while (n < m->width && q->lane[n].of == m && q->lane[n].lane == n && !q->lane[n].negative && !q->lane[n].absolute) ++n;
        if (n == 4 || (n == 3 && m->width == 3 && q->lane[3].of->kind == TERM_QUERY && !q->lane[3].negative && !q->lane[3].absolute)) return 1;
    }
    return 0;
}
static int is_result(const Fusion *f, const Term *t) {
    for (uint32_t i = 0; i < f->roots.count; ++i) if (f->roots.items[i] == t) return 1;
    return 0;
}
/* The first three lanes of a product of floats of which the last one is read as well. A product of halves is added to them. */
static int leads_product(const Use *u) {
    const Term *x = u->of;
    return x->kind == TERM_MUL && x->width == 4 && x->base == BASE_FLOAT && !x->firm && !term_is_uniform(x) && !u->negative && !u->absolute && u->lane[0] == LANE_X && u->lane[1] == LANE_Y && u->lane[2] == LANE_Z;
}
/* A product beside a uniform one joins the sum now. Sums of halves and the last one of a color take the uniform one, unless
 * that repeats a lane. */
static void fuse_rest(Fusion *f) {
    for (uint32_t i = 0; i < f->all.count; ++i) {
        Term *m = f->all.items[i];
        if (m->kind != TERM_ADD || m->unfused || term_is_uniform(m)) continue;
        int half = f->cg->fragment && m->base == BASE_HALF && m->width > 2;
        for (unsigned n = 0; n < 2 && m->kind == TERM_ADD && (half || is_final_sum(f,m)); ++n) {
            Use u = m->in[n], o = m->in[1-n];
            if (u.of->kind != TERM_MUL || !term_is_uniform(u.of) || u.of->width != m->width || u.of->users.count > 1 || !takes_all(&u,m->width)) continue;
            if (!half && (o.of->kind != TERM_MUL || o.of->users.count > 1 || o.negative || !takes_all(&o,m->width))) continue;
            if (term_is_uniform(o.of) || (half && o.negative && o.of->kind == TERM_MUL)) continue;
            if (u.of->in[0].of->width == 1 && u.of->in[1].of->width == 1) continue;
            m->kind = TERM_MAD;
            m->count = 3;
            m->product = u.of->place;
            m->in[0] = inner_use(&u,0,m->width);
            m->in[1] = inner_use(&u,1,m->width);
            m->in[1].negative ^= (uint8_t)(m->in[0].negative^u.negative);
            m->in[0].negative = 0;
            m->in[2] = o;
        }
        if (m->kind != TERM_ADD) continue;
        for (unsigned n = 0; n < 2; ++n) {
            Use u = m->in[1-n], o = m->in[n];
            if (u.of->kind != TERM_MUL || u.of->firm || term_is_uniform(u.of) || !takes_all(&u,m->width) || is_open_half(m,&u,&o) || (m->base == BASE_HALF && u.of->base != BASE_HALF && u.of->users.count > 1) || !term_same_block(f->p,u.of->place,m->place)) continue;
            if (f->cg->fragment && u.of->width == 1 && m->width > 1 && (u.of->users.count > 1 || is_result(f,u.of))) continue; /* one lane is not computed again for a vector */
            if (f->cg->fragment && m->base == BASE_FLOAT && u.of->base == BASE_HALF && u.of->width > 1 && u.of->users.count > 1) continue; /* nor are halves */
            if (!f->cg->fragment && u.of->width > 2 && u.of->users.count > 1 && term_keeps_lanes(u.of)) continue; /* the other lanes are read from there */
            if (f->cg->fragment && m->base == BASE_FLOAT && m->width == 3 && u.of->base == BASE_HALF && leads_product(&o) && term_same_block(f->p,o.of->place,m->place)) continue;
            m->kind = TERM_MAD;
            m->count = 3;
            m->product = u.of->place;
            m->in[0] = inner_use(&u,0,m->width);
            m->in[1] = inner_use(&u,1,m->width);
            if (f->cg->fragment && m->base == BASE_FLOAT && m->width == 3 && term_is_uniform(o.of) && o.of->kind == TERM_MUL && m->in[0].of->width == 1 && m->in[1].of->width > 1) { /* the vector was the first factor of the product */
                Use x = m->in[0];
                m->in[0] = m->in[1];
                m->in[1] = x;
            }
            m->in[1].negative ^= (uint8_t)(m->in[0].negative^u.negative);
            m->in[0].negative = 0;
            m->in[2] = o;
            break;
        }
        for (unsigned n = 0; n < 2 && m->kind == TERM_ADD && f->cg->fragment && m->base != BASE_HALF; ++n) {
            Use u = m->in[1-n], o = m->in[n];
            if (!takes_open(&u,m->width) || u.of->firm || term_is_uniform(u.of) || !term_same_block(f->p,u.of->place,m->place)) continue;
            if (f->cg->fragment && m->base == BASE_FLOAT && u.of->base == BASE_HALF && u.of->width > 1 && u.of->users.count > 1) continue; /* nor are halves */
            m->kind = TERM_MAD;
            m->count = 3;
            m->product = u.of->place;
            for (unsigned k = 0; k < 2; ++k) {
                m->in[k] = u.of->in[k];
                for (unsigned l = u.of->width; l < 4; ++l) m->in[k].lane[l] = u.lane[l];
            }
            if (is_last_factor(m->in,u.of->width) > is_last_factor(m->in+1,u.of->width)) { Use x = m->in[0]; m->in[0] = m->in[1]; m->in[1] = x; }
            m->in[1].negative ^= (uint8_t)(m->in[0].negative^u.negative);
            m->in[0].negative = 0;
            m->in[2] = o;
            break;
        }
    }
}

/* Products of a scalar sum become a dot product when the factors on either side lie in one register. */
enum { MOST_PRODUCTS = 16 };
typedef struct { Use a, b; int good; } Product;

static int is_input(const Use *u) { return u->of->kind == TERM_INPUT; }
static int is_fetched(const Use *u) { return u->of->kind == TERM_QUERY || u->of->kind == TERM_SAMPLE; }
static int in_one_register(const Use *a, const Use *b) {
    if (is_input(b) || is_fetched(b)) return !a->negative && !b->negative && a->of == b->of;
    if (!term_is_uniform(b->of)) return 0;
    return (a->of->kind == TERM_LITERAL && b->of->kind == TERM_LITERAL) || (b->of->kind == TERM_UNIFORM && a->of == b->of);
}
static Term *new_term(Fusion *f, TermKind kind, const Term *like, const Use *in, unsigned count) {
    Term *t = NEW(f->cg,Term);
    t->kind = (uint8_t)kind;
    t->base = like->base;
    t->width = t->live = 1;
    t->count = (uint8_t)count;
    t->place = like->place;
    memcpy(t->in,in,count*sizeof *in);
    *PUSH(f->cg,f->p->terms) = t;
    return t;
}
static void find_dot(Fusion *f, Term *m, int top) {
    Product list[MOST_PRODUCTS];
    unsigned n = 0;
    Use rest = whole(m);
    if (m->kind != TERM_MAD || m->width != 1 || term_is_uniform(m)) return;
    while (rest.of->kind == TERM_MAD && !rest.negative && !rest.absolute && (rest.of == m || rest.of->users.count <= 1) && n < MOST_PRODUCTS) {
        list[n].a = rest.of->in[0];
        list[n++].b = rest.of->in[1];
        rest = rest.of->in[2];
    }
    int open = !(rest.of->kind == TERM_MUL && !rest.negative && !rest.absolute && rest.of->users.count <= 1 && n < MOST_PRODUCTS);
    if (!open) {
        list[n].a = rest.of->in[0];
        list[n++].b = rest.of->in[1];
    }
    for (unsigned i = 0; i < n/2; ++i) { Product x = list[i]; list[i] = list[n-1-i]; list[n-1-i] = x; }
    for (unsigned i = 0; i < n; ++i) list[i].good = !(term_is_uniform(list[i].a.of) && term_is_uniform(list[i].b.of)) && !list[i].a.negative && !list[i].b.negative;
    for (unsigned i = 0; i < n; ++i) {
        unsigned at[4] = {i}, count = 1, taken = 1u<<i;
        if (!list[i].good) continue;
        for (unsigned j = i+1; j < n && count < 4; ++j) {
            Product *x = list+at[count-1], *y = list+j;
            int fetched = is_fetched(&x->a) || is_fetched(&x->b);
            if (y->good && fetched && !(in_one_register(&x->a,&y->a) && in_one_register(&x->b,&y->b))) { Use u = y->a; y->a = y->b; y->b = u; }
            if (!y->good || !in_one_register(&x->a,&y->a) || !in_one_register(&x->b,&y->b)) continue;
            at[count++] = j;
            taken |= 1u<<j;
        }
        int inputs = 1;
        for (unsigned j = 0; j < count; ++j) inputs = inputs && is_input(&list[at[j]].a) && is_input(&list[at[j]].b);
        if (count < 2 || (top && !inputs)) continue;
        if (f->cg->fragment) { /* the lanes are read in their order */
            int first = is_fetched(&list[i].a) || is_input(&list[i].a), ordered = 1, fetched = is_fetched(&list[i].a) || is_fetched(&list[i].b);
            for (unsigned j = 1; j < count; ++j) for (unsigned k = j; k > 0; --k) {
                const Product *x = list+at[k-1], *y = list+at[k];
                if ((first ? x->a.lane[0] : x->b.lane[0]) <= (first ? y->a.lane[0] : y->b.lane[0])) break;
                unsigned n1 = at[k]; at[k] = at[k-1]; at[k-1] = n1;
            }
            for (unsigned j = 0; j < count && fetched; ++j) for (unsigned k = 0; k < 2; ++k) {
                const Use *u = k ? &list[at[j]].b : &list[at[j]].a, *v = j ? k ? &list[at[j-1]].b : &list[at[j-1]].a : NULL;
                if (u->of->kind == TERM_LITERAL) continue;
                ordered = ordered && (!v || v->lane[0] < u->lane[0]) && (m->base != BASE_HALF || u->lane[0] == j);
            }
            if (!ordered) continue;
        }
        Ref a[4], b[4];
        for (unsigned j = 0; j < count; ++j) { a[j] = term_ref(f->p,&list[at[j]].a,0); b[j] = term_ref(f->p,&list[at[j]].b,0); }
        Use in[3] = {term_use(f->p,a,count),term_use(f->p,b,count)};
        Term *t = new_term(f,TERM_DOT,m,in,2);
        t->lanes = (uint8_t)count;
        t->summed = 1;
        if (open) {
            in[0] = rest;
            in[1] = whole(t);
            t = new_term(f,TERM_ADD,m,in,2);
        }
        for (unsigned j = 0; j < n; ++j) if (!(taken>>j & 1)) {
            in[0] = list[j].a;
            in[1] = list[j].b;
            in[2] = whole(t);
            t = new_term(f,TERM_MAD,m,in,3);
        }
        m->kind = t->kind;
        m->count = t->count;
        m->lanes = t->lanes;
        m->summed = t->summed;
        memcpy(m->in,t->in,sizeof m->in);
        return;
    }
}

/* Single lanes ------------------------------------------------------------- */

static void pair_neighbours(Fusion *f);

static unsigned height(Term *t, uint32_t walk) {
    unsigned most = 0;
    if (!t->visit.of && t->visit.walk == walk) return t->visit.depth;
    for (unsigned k = 0; k < t->count; ++k) { unsigned n = height(t->in[k].of,walk)+1; if (n > most) most = n; }
    t->visit = (Visit){NULL,NULL,walk,most};
    return most;
}
static int can_pair_lanes(const Term *t) { return !term_is_uniform(t) && (term_is_pair(t) || t->kind == TERM_MAD || t->kind == TERM_FRACTION); }
/* Whether a value of one lane may be computed together with another one. */
static int is_single_lane(const Fusion *f, const Term *t) {
    if (t->width != 1 || !can_pair_lanes(t)) return 0;
    for (uint32_t i = 0; i < f->roots.count; ++i) if (f->roots.items[i] == t) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) if (t->users.items[i]->kind == TERM_JOIN || t->users.items[i]->kind == TERM_TEST || term_is_choice(t->users.items[i])) return 0;
    return 1;
}
typedef enum { PAIR_NONE, PAIR_COMPUTED, PAIR_TEXELS, PAIR_UNIFORMS, PAIR_LANES, PAIR_EQUAL } PairKind;

/* How two operands become the two lanes of one. */
static PairKind pair_kind(const Use *a, const Use *b) {
    const Term *x = a->of, *y = b->of;
    if (a->negative != b->negative || a->absolute != b->absolute) return PAIR_NONE;
    if (x == y) return a->lane[0] == b->lane[0] ? PAIR_EQUAL : PAIR_LANES;
    if (x->kind == TERM_LITERAL && y->kind == TERM_LITERAL && x->bits[a->lane[0]] == y->bits[b->lane[0]]) return PAIR_EQUAL;
    if (term_is_uniform(x) || term_is_uniform(y)) return term_is_uniform(x) && term_is_uniform(y) ? PAIR_UNIFORMS : PAIR_NONE;
    if (x->kind == TERM_QUERY && y->kind == TERM_QUERY && x->base == y->base) return PAIR_TEXELS;
    if (term_is_leaf(x) || term_is_leaf(y) || x->kind == TERM_SAMPLE || y->kind == TERM_SAMPLE) return PAIR_NONE;
    return x->width == 1 && y->width == 1 && x->users.count == 1 && y->users.count == 1 ? PAIR_COMPUTED : PAIR_NONE;
}
static int is_clamp(const Term *t) { return (t->kind == TERM_MIN || t->kind == TERM_MAX || t->kind == TERM_MUL) && t->base == BASE_FLOAT; }
/* A varying beside a computed number: it is copied when both are clamped. */
static int joins_input(const Use *a, const Use *b) {
    const Term *y = b->of;
    if (a->of->kind != TERM_INPUT || a->of->base != BASE_FLOAT || a->negative || a->absolute || b->negative || b->absolute) return 0;
    return !term_is_leaf(y) && y->kind != TERM_SAMPLE && !term_is_uniform(y) && y->base == BASE_FLOAT && y->width == 1 && y->users.count == 1;
}
/* The number of equal operands and one more when two operations are the same one on other lanes. With `turned`, the first two operands of the second one are exchanged. */
static unsigned match_lanes(const Term *a, const Term *b, unsigned turned) {
    unsigned count[PAIR_EQUAL+1] = {0}, texels = 0, words = 0, literals = 0;
    if (a->kind != b->kind || a->base != b->base || a->count != b->count || (turned && a->count < 2)) return 0;
    for (unsigned k = 0; k < a->count; ++k) {
        const Use *x = a->in+k, *y = b->in+(k < 2 ? k^turned : k);
        ++count[is_clamp(a) && (joins_input(x,y) || joins_input(y,x)) ? PAIR_COMPUTED : pair_kind(x,y)];
    }
    for (unsigned k = 0; k < a->count; ++k) {
        const Use *x = a->in+k, *y = b->in+(k < 2 ? k^turned : k);
        PairKind kind = pair_kind(x,y);
        if (x->of->kind == TERM_LITERAL && kind == PAIR_UNIFORMS) ++literals;
        if (kind != PAIR_LANES && kind != PAIR_TEXELS) continue;
        if (x->of->kind == TERM_QUERY && x->of->base == BASE_FLOAT) ++texels;
        else words += kind == PAIR_TEXELS || (x->of->kind == TERM_QUERY && (x->lane[0] ^ y->lane[0]) & 2); /* halves in different registers */
    }
    if (texels && texels+literals > 1) return 0;
    unsigned moved = count[PAIR_COMPUTED]+count[PAIR_TEXELS];
    if (count[PAIR_NONE] || moved > 1) return 0;
    if (moved && (count[PAIR_UNIFORMS] || a->kind == TERM_FRACTION)) return 0; /* two values are only moved together for operands that need no copy */
    if (a->kind == TERM_MAD && count[PAIR_UNIFORMS] > 1) return 0;
    return 1+count[PAIR_EQUAL]+(count[PAIR_UNIFORMS] ? 0 : words ? 1 : 2);
}
/* Both lanes of an operand. Different literals are put together in the secondary program unless the hardware provides them. */
static Use pair_operand(Fusion *f, const Term *like, const Use *a, const Use *b) {
    Ref lane[2] = {{a->of,a->lane[0],0,0,0,0},{b->of,b->lane[0],0,0,0,0}};
    int literals = 0, given[2] = {0};
    if (a->of != b->of && a->of->kind == TERM_COPY && b->of->kind == TERM_COPY && a->of->base == b->of->base) { /* converted together */
        Use x = a->of->in[0], y = b->of->in[0];
        x.lane[0] = x.lane[a->lane[0]];
        y.lane[0] = y.lane[b->lane[0]];
        if (x.of->base == y.of->base && pair_kind(&x,&y) >= PAIR_TEXELS) {
            Use in = pair_operand(f,like,&x,&y), u = whole(term_make(f->p,TERM_COPY,a->of->base,2,&in,1,a->of->place > b->of->place ? a->of->place : b->of->place));
            u.of->paired = 2;
            u.negative = a->negative;
            u.absolute = a->absolute;
            return u;
        }
    }
    for (unsigned l = 0; l < 2; ++l) if (lane[l].of->kind == TERM_LITERAL) {
        ++literals;
        given[l] = like->base != BASE_HALF && like->kind != TERM_MAD && cg_constant_lane(lane[l].of->bits[lane[l].lane]) >= 0;
    }
    Use u;
    if (literals && pair_kind(a,b) != PAIR_EQUAL && !(given[0] && given[1])) {
        unsigned first = given[0] ? 1 : 0; /* the other one stays where it is */
        Use in[2] = {first ? *b : *a,first ? *a : *b};
        for (unsigned l = 0; l < 2; ++l) in[l].negative = in[l].absolute = 0;
        u = whole(term_make(f->p,TERM_JOIN,a->of->base,2,in,2,a->of->place > b->of->place ? a->of->place : b->of->place));
        u.of->gathered = given[0] || given[1] ? 2 : 1;
        u.lane[0] = (uint8_t)first;
        u.lane[1] = (uint8_t)(1-first);
    } else u = term_use(f->p,lane,2);
    if (pair_kind(a,b) == PAIR_TEXELS) u.of->gathered = GATHER_TEXELS;
    u.negative = a->negative;
    u.absolute = a->absolute;
    return u;
}
/* A vector of the source of which each reader takes one lane. An operation on both lanes reads the second one first. */
static void note_vector(const Fusion *f, Term *t) {
    if (t->width != 2 || t->paired || !can_pair_lanes(t) || !t->users.count) return;
    for (uint32_t i = 0; i < f->roots.count; ++i) if (f->roots.items[i] == t) return;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if (y->kind == TERM_JOIN || y->kind == TERM_TEST || y->kind == TERM_DOT || y->kind == TERM_SAMPLE || term_is_choice(y)) return;
        for (unsigned k = 0; k < y->count; ++k) for (unsigned l = 1; l < y->width; ++l) if (y->in[k].of == t && y->in[k].lane[l] != y->in[k].lane[0]) return;
    }
    t->paired = 3;
    for (unsigned k = 0; k < t->count; ++k) {
        Term *x = t->in[k].of;
        if (x->kind == TERM_JOIN && x->width == 2 && x->in[0].of != x->in[1].of && x->base == BASE_HALF && pair_kind(x->in,x->in+1) == PAIR_TEXELS) x->gathered = GATHER_VECTOR;
    }
    for (uint32_t i = 0; i < t->users.count; ++i) {
        Term *y = t->users.items[i];
        if (y->width != 1 || !term_is_pair(y) || y->in[0].of != t || y->in[1].of != t || y->in[0].negative || y->in[1].negative || y->in[0].lane[0] >= y->in[1].lane[0]) continue;
        Use x = y->in[0];
        y->in[0] = y->in[1];
        y->in[1] = x;
    }
}
static int is_listed(const Fusion *f, const Term *t) { return t->station < f->order.count && f->order.items[t->station] == t; }
/* Whether t needs what is marked in the list behind the place first. Terms that a pair has brought are not listed. */
static int needs_marked(const Fusion *f, const Term *t, uint32_t first) {
    if (term_is_leaf(t)) return 0;
    if (is_listed(f,t)) return t->station >= first && t->bound_up;
    for (unsigned k = 0; k < t->count; ++k) if (needs_marked(f,t->in[k].of,first)) return 1;
    return 0;
}
/* Whether the operation at i needs the one at first, behind which all others are marked already. */
static void note_bound(Fusion *f, uint32_t i, uint32_t first) {
    Term *z = f->order.items[i];
    int bound = 0;
    z->bound_up = 0;
    for (unsigned k = 0; k < z->count && !bound; ++k) bound = needs_marked(f,z->in[k].of,first);
    z->bound_up = (uint8_t)bound;
}
/* Marks what t is computed from behind the place first. */
static void mark_needed(const Fusion *f, Term *t, uint32_t first) {
    if (term_is_leaf(t)) return;
    if (is_listed(f,t)) {
        if (t->station <= first || t->needed) return;
        t->needed = 1;
    }
    for (unsigned k = 0; k < t->count; ++k) mark_needed(f,t->in[k].of,first);
}
static int is_root(const Fusion *f, const Term *t);
/* Two clamped numbers are computed together when the second one needs at most four (limit) of the operations between them and there are at most three others,
 * and none when one operation has clamped both before. */
static int are_near(Fusion *f, const Term *x, const Term *y, unsigned limit) {
    unsigned needed = 0, others = 0;
    const Term *a = x->in[x->in[0].of->kind == TERM_LITERAL].of, *b = y->in[y->in[0].of->kind == TERM_LITERAL].of;
    unsigned most = !f->cg->fragment && a == b && a->width == 2 && a->paired && (a->kind == TERM_MIN || a->kind == TERM_MAX) && !is_root(f,x) && !is_root(f,y) ? 0 : 3; /* two lanes that were joined before */
    if (!is_listed(f,x) || !is_listed(f,y)) return 0;
    uint32_t first = x->station < y->station ? x->station : y->station, last = x->station < y->station ? y->station : x->station;
    f->order.items[first]->bound_up = 1;
    for (uint32_t i = first; i <= last; ++i) f->order.items[i]->needed = 0;
    mark_needed(f,f->order.items[last],first);
    for (uint32_t i = first+1; i <= last; ++i) {
        const Term *z = f->order.items[i];
        note_bound(f,i,first);
        if (i == last) return !z->bound_up;
        if (term_is_uniform(z) || z->kind == TERM_JOIN) continue;
        if (z->needed ? ++needed > limit : ++others > most) return 0;
    }
    return 0;
}
/* The pair t of a and b stands where the second one did, and what needs the first one follows it. */
static void list_pair(Fusion *f, Term *t, const Term *a, const Term *b) {
    if (!is_listed(f,a) || !is_listed(f,b)) return;
    uint32_t first = a->station < b->station ? a->station : b->station, last = a->station < b->station ? b->station : a->station, n = first;
    Term **moved = cg_alloc(f->cg,(last-first+1)*sizeof *moved);
    uint32_t count = 0;
    f->order.items[first]->bound_up = 1;
    for (uint32_t i = first+1; i < last; ++i) note_bound(f,i,first);
    for (uint32_t i = first+1; i < last; ++i) {
        Term *z = f->order.items[i];
        if (z->bound_up) moved[count++] = z;
        else f->order.items[n++] = z;
    }
    f->order.items[n++] = t;
    for (uint32_t i = 0; i < count; ++i) f->order.items[n++] = moved[i];
    for (; n+1 < f->order.count; ++n) f->order.items[n] = f->order.items[n+1];
    --f->order.count;
    for (uint32_t i = first; i < f->order.count; ++i) f->order.items[i]->station = i;
}
/* Clamps are taken in the order of evaluation, the others in that of the source. */
static uint32_t order_of(const Fusion *f, const Term *t) { return is_clamp(t) && is_listed(f,t) ? t->station : t->place; }
/* The operations a and b become one. With `turned`, the operands of the second one are exchanged. */
static Term *form_pair(Fusion *f, Term *a, Term *b, unsigned turned) {
    for (unsigned k = 0; k < 2 && is_clamp(a); ++k) if (joins_input(b->in+(k^turned),a->in+k)) { Term *x = a; a = b; b = x; break; } /* the varying takes the first lane */
    Term *t = NEW(f->cg,Term);
    *t = *a;
    t->width = 2;
    t->live = 3;
    t->paired = 1;
    t->kept = 1;
    for (unsigned k = 0; k < a->count; ++k) {
        t->in[k] = pair_operand(f,a,a->in+k,b->in+(k < 2 ? k^turned : k));
        if (t->in[k].of->paired) t->in[k].of->paired = 2;
    }
    const Use *u = t->in, *n = t->in+1;
    int texel = (u->of->kind == TERM_QUERY || (u->of->kind == TERM_JOIN && u->of->gathered == GATHER_TEXELS)) && u->of->base == BASE_FLOAT;
    if (t->kind == TERM_MAD && texel && n->of->kind == TERM_INPUT && (t->in[2].lane[0] == t->in[2].lane[1] || term_is_uniform(t->in[2].of)) && !u->negative && !n->negative) {
        Use x = *u;
        t->in[0] = *n;
        t->in[1] = x;
    } else if ((t->kind == TERM_MUL || t->kind == TERM_ADD) && texel && !u->negative && !u->absolute &&
        n->of->kind == TERM_LITERAL && cg_constant_lane(n->of->bits[n->lane[0]]) >= 0 && n->of->bits[n->lane[0]] == n->of->bits[n->lane[1]]) { /* the constant comes first */
        Use x = *u;
        t->in[0] = *n;
        t->in[1] = x;
    }
    *PUSH(f->cg,f->p->terms) = t;
    list_pair(f,t,a,b);
    for (uint32_t i = 0; i < f->all.count; ++i) for (unsigned k = 0; k < f->all.items[i]->count; ++k) {
        Use *u = f->all.items[i]->in+k;
        if (u->of != a && u->of != b) continue;
        for (unsigned l = 0; l < 4; ++l) if (u->lane[l] <= LANE_W) u->lane[l] = u->of == b;
        u->of = t;
    }
    find_users(f);
    return t;
}
/* Two equal operations on single lanes are one operation on two lanes, the innermost ones first. */
static void pair_lanes(Fusion *f) {
    for (uint32_t i = 0; i < f->order.count; ++i) f->order.items[i]->station = i;
    for (unsigned level = 1, more = 1; more; ++level) {
        more = 0;
        for (;;) {
            Term *a = NULL, *b = NULL; /* in the order of evaluation */
            unsigned best = 0, turned = 0;
            uint32_t first = 0, walk = ++f->p->walks;
            for (uint32_t i = 0; i < f->all.count; ++i) {
                Term *x = f->all.items[i];
                unsigned n = height(x,walk), way = 0;
                more |= n > level;
                int limit = is_clamp(x);
                if ((limit ? f->p->cg->hints.single : n != level) || !is_single_lane(f,x)) continue;
                unsigned most = 0;
                Term *with = NULL;
                if (a && order_of(f,x) >= first) continue;
                for (uint32_t k = 0; k < f->all.count; ++k) {
                    Term *y = f->all.items[k];
                    if (y == x || order_of(f,y) < order_of(f,x) || (order_of(f,y) == order_of(f,x) && k < i) || !is_single_lane(f,y) || !term_same_block(f->p,x->place,y->place)) continue;
                    n = height(y,walk);
                    if (limit ? y->kind != x->kind || !are_near(f,x,y,4) : n != level) continue;
                    for (unsigned w = 0; w < 2; ++w) {
                        n = match_lanes(x,y,w);
                        if (n > most || (n && n == most && order_of(f,y) < order_of(f,with))) { most = n; with = y; way = w; }
                    }
                }
                if (!with) continue;
                a = with->at < x->at ? with : x;
                b = with->at < x->at ? x : with;
                best = most;
                first = order_of(f,x);
                turned = way;
            }
            if (!best) break;
            form_pair(f,a,b,turned);
        }
    }
}

/* Whether an output takes the value as it is. */
static int is_root(const Fusion *f, const Term *t) {
    for (uint32_t i = 0; i < f->roots.count; ++i) if (f->roots.items[i] == t) return 1;
    return 0;
}
/* Neighbouring lanes of a vector that do the same with texels of halves or with two lanes of one value are computed together. */
static int are_neighbours(const Fusion *f, const Use *a, const Use *b, unsigned turned) {
    const Term *x = a->of, *y = b->of;
    unsigned lanes = 0, apart = 0, texels = 0;
    if (x == y || a->negative || a->absolute || b->negative || b->absolute || x->width != 1 || y->width != 1 || !can_pair_lanes(x) || x->kind == TERM_FRACTION) return 0;
    if (x->kind != y->kind || x->base != y->base || x->count != y->count || x->users.count != 1 || y->users.count != 1 || is_root(f,x) || is_root(f,y) || !term_same_block(f->p,x->place,y->place)) return 0;
    for (unsigned k = 0; k < x->count; ++k) {
        PairKind kind = pair_kind(x->in+k,y->in+(k < 2 && y->count > 1 ? k^turned : k));
        if (kind == PAIR_EQUAL) continue;
        if (kind == PAIR_UNIFORMS) { apart = 1; continue; }
        if (!term_is_leaf(x->in[k].of) || x->in[k].negative || x->in[k].absolute || ++lanes > 1) return 0;
        texels = x->in[k].of->kind == TERM_QUERY && x->in[k].of->base == BASE_HALF;
        if (kind != PAIR_LANES && !(kind == PAIR_TEXELS && x->in[k].of->base == BASE_HALF)) return 0;
    }
    return lanes == 1 && !(apart && texels);
}
static void pair_neighbours(Fusion *f) {
    for (uint32_t i = 0; i < f->all.count && !f->p->cg->hints.single; ++i) {
        Term *t = f->all.items[i];
        if (t->kind != TERM_JOIN || t->width < 3 || is_root(f,t) || term_is_uniform(t)) continue;
        for (unsigned l = 0; l+1 < t->width; ++l) {
            unsigned turned = 0;
            while (turned < 2 && !are_neighbours(f,t->in+l,t->in+l+1,turned)) ++turned;
            if (turned > 1) continue;
            Term *pair = form_pair(f,t->in[l].of,t->in[l+1].of,turned);
            pair->adjoined = 1;
            for (unsigned k = 0; k < pair->count; ++k) if (pair->in[k].of->kind == TERM_JOIN && pair->in[k].of->gathered == GATHER_TEXELS) pair->in[k].of->gathered = GATHER_VECTOR; /* the texel of the second lane is read first */
            ++l;
        }
    }
}

static int is_open_clamp(const Fusion *f, const Term *t) {
    if (t->users.count && is_root(f,t)) return 0; /* a color that is a number changes behind it */
    if ((t->kind != TERM_MIN && t->kind != TERM_MAX) || t->width != 1 || t->base != BASE_FLOAT || t->abreast || term_is_uniform(t) || !is_listed(f,t)) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) if (t->users.items[i]->kind == TERM_JOIN || t->users.items[i]->kind == TERM_TEST || term_is_choice(t->users.items[i])) return 0;
    return 1;
}
/* The operand that is clamped to zero from below, or -1. */
static int clamped_operand(const Term *t) {
    for (int k = 0; k < 2; ++k) if (t->kind == TERM_MAX && t->in[1-k].of->kind == TERM_LITERAL && !t->in[1-k].of->bits[t->in[1-k].lane[0]] && !term_is_uniform(t->in[k].of)) return k;
    return -1;
}
/* An output that is clamped to zero beside such a number: each of them stays an operation of its own, but they read one register pair, and the
 * output comes first. */
static int stands_beside(const Term *a, const Term *b) {
    int k = clamped_operand(a), j = clamped_operand(b);
    if (k < 0 || j < 0) return 0;
    const Term *x = a->in[k].of, *y = b->in[j].of;
    return x == y || ((x->kind == TERM_INPUT || (x->width == 1 && x->users.count == 1)) && (y->kind == TERM_INPUT || (y->width == 1 && y->users.count == 1)));
}
/* In a product the clamped number comes first. */
static void lead_factors(Term *t) {
    for (uint32_t i = 0; i < t->users.count; ++i) {
        Term *y = t->users.items[i];
        if (y->kind != TERM_MUL || y->width == 1 || y->in[1].of != t || y->in[0].of == t) continue;
        Use u = y->in[0];
        y->in[0] = y->in[1];
        y->in[1] = u;
    }
}
static void stand_beside(Fusion *f, Term *a, Term *b) {
    Use *u = a->in+clamped_operand(a), *v = b->in+clamped_operand(b);
    if (u->of != v->of) {
        Ref lane[2] = {{u->of,u->lane[0],0,0,0,0},{v->of,v->lane[0],0,0,0,0}};
        Use both = term_use(f->p,lane,2);
        both.of->abreast = 1;
        u->of = v->of = both.of;
        memset(u->lane,both.lane[0],4);
        memset(v->lane,both.lane[1],4);
    }
    a->abreast = b->abreast = 1;
    a->partner = b;
    find_users(f);
}
/* The clamps of a vertex program are joined in the order of evaluation that the attempt before has found. */
static void pair_clamps(Fusion *f) {
    const Hints *h = &f->cg->hints;
    Term **all = f->order.items;
    uint32_t count = f->order.count, n = 0;
    for (uint32_t i = 0; i < count; ++i) all[i]->sequence = i+1;
    if (!h->clamped) return;
    f->order.items = cg_alloc(f->cg,(count+1)*sizeof *all);
    for (unsigned k = 0; k < h->clamped; ++k) {
        if (h->clamps[k] > count) continue;
        if (!h->clamps[k]) { /* an operation on something else */
            Term *t = NEW(f->cg,Term), *x = NEW(f->cg,Term);
            x->kind = TERM_INPUT;
            t->kind = TERM_ONE;
            t->count = 1;
            t->in[0].of = x;
            f->order.items[n++] = t;
        }
        else f->order.items[n++] = all[h->clamps[k]-1];
    }
    f->order.count = n;
    for (uint32_t i = 0; i < n; ++i) f->order.items[i]->station = i;
    for (uint32_t i = 0; i < f->order.count; ++i) {
        Term *x = f->order.items[i], *with = NULL;
        unsigned most = 0, turned = 0;
        if (!is_open_clamp(f,x)) continue;
        for (uint32_t k = i+1; k < f->order.count; ++k) {
            Term *y = f->order.items[k];
            if (y->kind != x->kind || !is_open_clamp(f,y) || (is_root(f,x) && is_root(f,y)) || !are_near(f,x,y,is_root(f,y) ? 1 : 4)) continue; /* an output that needs more stays where it is */
            if (is_root(f,x) || is_root(f,y)) {
                if (!most && (is_root(f,x) ? stands_beside(x,y) : stands_beside(y,x))) { most = 1; with = y; }
                continue;
            }
            for (unsigned way = 0; way < 2; ++way) if (match_lanes(x,y,way) > most) { most = match_lanes(x,y,way); with = y; turned = way; }
        }
        if (!with) continue;
        if (is_root(f,x)) stand_beside(f,x,with);
        else if (is_root(f,with)) stand_beside(f,with,x);
        else {
            Term *t = form_pair(f,x,with,turned);
            lead_factors(t);
            for (unsigned k = 0; k < 2; ++k) {
                Term *y = t->in[k].of;
                if (y->kind == TERM_JOIN) y->abreast = 1;
                if (y->kind != TERM_LITERAL || !y->bits[t->in[k].lane[0]]) continue;
                t->in[k].of = NEW(f->cg,Term);
                *t->in[k].of = *y;
                t->in[k].of->pooled = 1; /* the bound comes from the literal pool */
            }
        }
        i = UINT32_MAX; /* from the front again */
    }
}

/* An item and the node of the source that computes it. */
typedef struct { Item *item; uint32_t place; } Placed;
typedef struct { Placed *items; uint32_t count, capacity; } PlacedItems;
static void list_item(Rewrite *r, PlacedItems *list, Item *x, uint32_t place) {
    Placed p = {x,place};
    *PUSH(r->cg,*list) = p;
    for (uint32_t i = list->count-1; i > 0 && list->items[i-1].place > place; --i) { list->items[i] = list->items[i-1]; list->items[i-1] = p; }
}
/* The operations below x that another statement than their own reads, and what conditions compare. */
static void list_operations(Rewrite *r, Item *x, uint32_t reader, PlacedItems *list) {
    enum { VISITED = 1, LISTED = 2 };
    if (x->numbered || x->op == ITEM_LEAF) return;
    int computed = x->place && (x->op < TERM_KINDS || x->op == ITEM_SUBTRACT);
    uint32_t own = computed ? r->p->graph->nodes.items[x->place].statement : reader;
    if (!computed || !(x->listed & VISITED)) {
        x->listed |= VISITED;
        for (unsigned k = 0; k < x->count; ++k) list_operations(r,x->in[k],own,list);
    }
    if (x->listed & LISTED) return;
    uint32_t condition = computed && x->op >= TERM_IF_EQ && x->op <= TERM_IF_LE ? cg_condition(r->p,x->place) : 0;
    if (condition && r->p->graph->nodes.items[condition].statement != reader) list_item(r,list,x->in[0],condition);
    if (own == reader && !condition) return;
    x->listed |= LISTED;
    if (own != reader) list_item(r,list,x,x->place);
}
/* A variable that becomes the value of another one is read there. */
static void number_copy(Rewrite *r, const Copy *c) {
    const Node *n = cg_node(r->p->graph,c->lane[0]);
    for (uint32_t i = 0; i < r->p->terms.count; ++i) {
        const Term *t = r->p->terms.items[i];
        if (t->kind != (n->op == OP_INPUT ? TERM_INPUT : TERM_UNIFORM) || t->leaf != n->value || t->row != c->lane[0].lane/t->width || !t->item || !known(r,t->item)) continue;
        Item *x = known(r,t->item), *y = new_item(r,ITEM_SWIZZLE,c->width,&x,1);
        int same = c->width == t->width;
        number_items(r,x);
        for (unsigned l = 0; l < c->width; ++l) { y->lane[l] = (uint8_t)(c->lane[l].lane%t->width); same = same && y->lane[l] == l; }
        if (!same) number_items(r,shared(r,y,0));
        return;
    }
}
/* Values are numbered in the order of the statements that compute them. */
static void number_in_order(Rewrite *r) {
    PlacedItems list = {0};
    const Graph *g = r->p->graph;
    uint32_t next = 0;
    for (uint32_t i = 0; i < r->roots.count; ++i) {
        const Result *q = r->p->results.items+r->roots.items[i]->place;
        if (q->test) list_item(r,&list,r->roots.items[i]->in[0],r->p->tests.items[q->test-1u].place);
        else list_operations(r,r->roots.items[i]->in[0],0,&list);
    }
    for (uint32_t i = 0; i < list.count; ++i) {
        for (; next < g->copies.count && g->copies.items[next].at <= list.items[i].place; ++next) number_copy(r,g->copies.items+next);
        number_items(r,list.items[i].item);
    }
}

/* Texels are numbered first, in the order of the source. Halves that operations on floats read are converted there,
 * except in the coordinate of a lookup, for which the base is that of a sampler. */
static void find_texels(Rewrite *r, Item *x, Items *list, Items *samples, unsigned base) {
    if (is_query(x) && x->op == ITEM_LEAF) {
        if (x->leaf->around) return; /* the lookup gives it */
        if (x->leaf->retyped && base == BASE_FLOAT && r->cg->fragment) return;
        uint32_t k = 0;
        while (k < list->count && list->items[k] != x) ++k;
        if (k < list->count) return;
        add_item(r,list,x);
        for (; k > 0 && list->items[k-1]->place > x->place; --k) list->items[k] = list->items[k-1];
        list->items[k] = x;
        return;
    }
    if (x->numbered || x->bases>>base & 1) return;
    x->bases |= 1u<<base;
    if (x->op == TERM_SAMPLE && base == BASE_HALF && x->base == BASE_HALF && r->cg->fragment) add_item(r,samples,x);
    if (x->op == TERM_SAMPLE) base = BASE_SAMPLER2D;
    else if (x->op < TERM_KINDS && base != BASE_SAMPLER2D) base = x->op == TERM_JOIN ? BASE_HALF : x->base;
    for (unsigned k = 0; k < x->count; ++k) find_texels(r,x->in[k],list,samples,base);
}

/* Whether part has the first three lanes of all, each one with a sign when negative is set. */
static int begins_vector(const Term *all, const Term *part, unsigned negative) {
    if (part->kind != TERM_JOIN || part->width != 3 || part->base != BASE_FLOAT) return 0;
    for (unsigned l = 0; l < 3; ++l) {
        const Use *a = all->in+l, *b = part->in+l;
        if (a->of != b->of || a->lane[0] != b->lane[0] || a->absolute || b->absolute || a->negative || b->negative != negative) return 0;
    }
    return 1;
}
/* An attribute of which some lanes have been changed is one vector for all that read it: the first three lanes are those of the vector of all four
 * lanes, and float4(v, 1) reads the vector of three lanes, where the sign of one that is subtracted belongs to the operand. */
static void share_changed(Program *p) {
    for (uint32_t i = 0; i < p->terms.count; ++i) {
        Term *all = p->terms.items[i];
        const Term *of = NULL;
        unsigned kept = 0;
        if (all->kind != TERM_JOIN || all->width != 4 || all->base != BASE_FLOAT) continue;
        for (unsigned l = 0; l < 3; ++l) if (all->in[l].of->kind == TERM_INPUT && all->in[l].lane[0] == l) { of = all->in[l].of; ++kept; }
        int whole = of && all->in[3].of == of && all->in[3].lane[0] == LANE_W, point = all->in[3].of->kind == TERM_LITERAL && all->in[3].of->bits[all->in[3].lane[0]] == 0x3f800000u;
        if (!kept || kept == 3 || (!whole && !point)) continue;
        for (uint32_t k = 0; k < p->terms.count; ++k) {
            Term *part = p->terms.items[k];
            int negative = !whole && begins_vector(all,part,1);
            if (!negative && !begins_vector(all,part,0)) continue;
            for (unsigned l = 0; l < 3; ++l) part->in[l].negative = 0;
            for (uint32_t n = 0; n < p->terms.count; ++n) for (unsigned j = 0; j < p->terms.items[n]->count && !term_is_leaf(p->terms.items[n]); ++j) {
                Use *u = p->terms.items[n]->in+j;
                if (u->of == all && point) { /* the rows of the matrix take the one from the hardware */
                    u->of = part;
                    for (unsigned l = 0; l < 4; ++l) if (u->lane[l] == LANE_W) u->lane[l] = LANE_1;
                } else if (u->of != part) continue;
                else if (whole) u->of = all;
                else if (negative && !u->absolute) u->negative ^= 1;
            }
            for (uint32_t n = 0; n < p->results.count; ++n) for (unsigned l = 0; l < p->results.items[n].width; ++l) {
                Ref *lane = p->results.items[n].lane+l;
                if (lane->of != part) continue;
                if (whole) lane->of = all;
                else if (negative && !lane->absolute) lane->negative ^= 1;
            }
        }
    }
}
void cg_rewrite(Program *p) {
    Rewrite state = {0}, *r = &state;
    r->p = p;
    r->cg = p->cg;
    if (!p->cg->fragment && !p->cg->hints.single) share_changed(p);
    for (uint32_t i = 0; i < p->results.count; ++i) {
        Result *q = p->results.items+i;
        Use u = term_use(p,q->lane,q->width);
        Item *x = load_use(r,&u,q->width,0,u.of->base);
        add_item(r,&r->roots,new_item(r,ITEM_OUTPUT,q->width,&x,1));
        r->roots.items[i]->place = i;
        r->roots.items[i]->leaf = NULL;
    }
    for (uint32_t i = 1; i < p->converted.count; ++i) for (uint32_t k = i; k > 0 && p->converted.items[k].place < p->converted.items[k-1].place; --k) {
        Converted c = p->converted.items[k];
        p->converted.items[k] = p->converted.items[k-1];
        p->converted.items[k-1] = c;
    }
    Items declared = {0};
    for (uint32_t i = 0; i < p->converted.count; ++i) add_item(r,&declared,load_use(r,&p->converted.items[i].value,p->converted.items[i].width,0,BASE_HALF));
    forget(r);
    for (uint32_t i = 0; i < r->roots.count; ++i) r->roots.items[i]->uniform = 0;
    start_pass(r);
    for (uint32_t i = 0; i < r->roots.count; ++i) r->roots.items[i]->in[0] = commute(r,r->roots.items[i]->in[0]);
    if (p->cg->fragment) {
        for (uint32_t i = 0; i < p->terms.count; ++i) if (p->terms.items[i]->item && known(r,p->terms.items[i]->item)) p->terms.items[i]->item = known(r,p->terms.items[i]->item);
        for (uint32_t i = 0; i < declared.count; ++i) declared.items[i] = commute(r,declared.items[i]);
        count_uses(r);
        start_pass(r);
        for (uint32_t i = 0; i < r->roots.count; ++i) r->roots.items[i]->in[0] = select_before(r,r->roots.items[i]->in[0]);
        for (uint32_t i = 0; i < declared.count; ++i) declared.items[i] = select_before(r,declared.items[i]);
        for (uint32_t i = 0; i < p->terms.count; ++i) if (p->terms.items[i]->item) select_before(r,p->terms.items[i]->item);
    }
    Items texels = {0}, samples = {0};
    for (uint32_t i = 0; i < r->roots.count; ++i) find_texels(r,r->roots.items[i]->in[0],&texels,&samples,BASE_HALF);
    uint32_t next = 0;
    for (uint32_t i = 0; i <= texels.count; ++i) {
        for (; next < p->converted.count && (i == texels.count || p->converted.items[next].place < texels.items[i]->place); ++next) { /* as are variables that are converted there */
            Item *x = p->cg->fragment ? declared.items[next] : commute(r,declared.items[next]);
            number_items(r,x);
            for (unsigned n = 1; n < 4 && n < x->width; ++n) {
                Item *y = new_item(r,ITEM_SWIZZLE,n,&x,1);
                for (unsigned l = 0; l < n; ++l) y->lane[l] = (uint8_t)l;
                number_items(r,shared(r,y,0));
            }
        }
        if (i == texels.count) break;
        const Term *t = texels.items[i]->leaf; /* its coordinate comes before it */
        for (uint32_t k = 0; k < samples.count; ++k) if (samples.items[k]->place < texels.items[i]->place) { /* and so do texels of computed coordinates that are read as halves, too */
            samples.items[k]->late = 0;
            number_items(r,samples.items[k]);
        }
        for (uint32_t k = 0; k < p->terms.count; ++k) {
            const Term *u = p->terms.items[k];
            if (u->kind == TERM_INPUT && u->leaf == p->queries.items[t->leaf].input && u->item && known(r,u->item)) number_items(r,known(r,u->item));
        }
        number_items(r,texels.items[i]);
        if (p->cg->fragment) { /* and its first three lanes with it */
            Item *y = new_item(r,ITEM_SWIZZLE,3,&texels.items[i],1);
            for (unsigned l = 0; l < 3; ++l) y->lane[l] = (uint8_t)l;
            number_items(r,shared(r,y,0));
        }
    }
    number_in_order(r);
    for (uint32_t i = 0; i < r->roots.count; ++i) number_items(r,r->roots.items[i]->in[0]);
    for (uint32_t i = 0; i < r->put_off.count; ++i) number_items(r,r->put_off.items[i]);
    count_uses(r);
    run(r,distribute);
    count_uses(r);
    run(r,arrange);
    forget(r);
    run(r,sink);
    forget(r);
    run(r,expand);
    count_uses(r);
    run(r,gather_uniforms);
    forget(r);
    run(r,clean);
    if (p->cg->fragment) {
        forget(r);
        r->reads = cg_alloc(p->cg,p->graph->inputs.count+1);
        for (uint32_t i = 0; i < r->roots.count; ++i) note_reads(r,r->roots.items[i],15);
        for (uint32_t i = 0; i < r->roots.count; ++i) if (p->results.items[i].test) { r->tests = 1; mark_tested(r->roots.items[i]->in[0]); }
        count_uses(r);
        run(r,join_lanes);
    } else {
        forget(r);
        run(r,join_rows);
    }
    count_uses(r);
    /* The lanes of an output are tops: their sums are not rounded or joined. */
    for (uint32_t i = 0; i < r->roots.count; ++i) {
        Items open = {0};
        add_item(r,&open,r->roots.items[i]->in[0]);
        while (open.count) {
            Item *x = open.items[--open.count];
            x->fresh = 1;
            x->apart = x->width == 1 && p->results.items[i].width > 1;
            if (x->op == TERM_JOIN || x->op == ITEM_SPLAT || x->op == ITEM_SWIZZLE || x->op == ITEM_NEGATE) for (unsigned k = 0; k < x->count; ++k) add_item(r,&open,x->in[k]);
        }
    }
    Fusion fusion = {r,p,p->cg,{0},{0},{0},{0}}, *f = &fusion;
    for (uint32_t i = 0; i < p->results.count; ++i) {
        Result *q = p->results.items+i;
        Use u = value_of(r,r->roots.items[i]->in[0]);
        if (r->roots.items[i]->in[0]->width == 1) for (unsigned k = 1; k < q->width; ++k) u.lane[k] = u.lane[0];
        for (unsigned k = 0; k < q->width; ++k) q->lane[k] = term_ref(p,&u,k);
        for (unsigned k = 0; k < q->width; ++k) *PUSH(p->cg,f->roots) = q->lane[k].of;
    }
    find_users(f);
    order_terms(f);
    exchange_factors(f);
    find_users(f);
    fuse_rest(f);
    find_users(f);
    for (uint32_t i = 0; i < f->all.count; ++i) {
        int top = 0;
        for (uint32_t k = 0; k < f->roots.count; ++k) top = top || f->roots.items[k] == f->all.items[i];
        find_dot(f,f->all.items[i],top);
    }
    if (p->cg->fragment) {
        find_users(f);
        for (uint32_t i = 0; i < f->all.count; ++i) note_vector(f,f->all.items[i]);
        order_terms(f);
        pair_lanes(f);
        pair_neighbours(f);
    } else if (!p->cg->hints.single) {
        find_users(f);
        order_terms(f);
        pair_clamps(f);
    }
}
