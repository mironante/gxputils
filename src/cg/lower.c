#include "lower.h"
#include <math.h>
#include <string.h>

/* The syntax tree becomes a graph of values. Calls are expanded in place and
 * loops with a known trip count are unrolled. Variables turn into SSA values
 * while their uses are read, after Braun et al., "Simple and Efficient
 * Construction of Static Single Assignment Form" (2013). */

enum { MAX_UNROLL = 1024, MAX_EXPANSION = 64 };

static Value expression(Lower *l, const Expr *e);
static Value invoke(Lower *l, const Expr *e, Value *args, unsigned count);
static void statement(Lower *l, const Stmt *s);
static Operand read_cell(Lower *l, uint16_t cell, uint16_t block);

static float as_float(uint32_t bits) { float f; memcpy(&f,&bits,sizeof f); return f; }
static uint32_t as_bits(float f) { uint32_t bits; memcpy(&bits,&f,sizeof bits); return bits; }
static int is_float(unsigned base) { return base >= BASE_FIXED && base <= BASE_FLOAT; }
static int is_integer(unsigned base) { return base >= BASE_BOOL && base <= BASE_UINT; }
static int is_signed(unsigned base) { return base == BASE_CHAR || base == BASE_SHORT || base == BASE_INT; }
static int is_sampler(unsigned base) { return base >= BASE_SAMPLER1D && base <= BASE_USAMPLERCUBE; }
static int is_numeric(const Type *t) { return t->base >= BASE_BOOL && t->base <= BASE_FLOAT; }
static unsigned columns(const Type *t) { return t->columns ? t->columns : 1; }
static int is_scalar(const Type *t) { return is_numeric(t) && !t->rows && !t->columns; }

/* Constants --------------------------------------------------------------- */

static Lane constant(Lower *l, unsigned base, uint32_t bits) {
    Graph *g = l->graph;
    for (uint32_t i = l->constants.count; i-- > 0;) {
        uint16_t k = l->constants.items[i];
        if (g->nodes.items[k].value == bits && g->nodes.items[k].base == base) return (Lane){k,0,0,0,0,0};
    }
    if (g->nodes.count >= NO_BLOCK) cg_fail(l->cg,l->at,"the program is too large");
    uint16_t k = (uint16_t)g->nodes.count;
    Node *n = PUSH(l->cg,g->nodes);
    n->op = OP_CONSTANT;
    n->base = (uint8_t)base;
    n->width = 1;
    n->value = bits;
    n->block = NO_BLOCK;
    *PUSH(l->cg,l->constants) = k;
    return (Lane){k,0,0,0,0,0};
}

/* The bits of a constant lane with its sign and absolute flags applied. */
static uint32_t constant_bits(const Graph *g, Lane lane) {
    const Node *n = cg_node(g,lane);
    uint32_t bits = n->value;
    if (is_float(n->base)) {
        if (lane.absolute) bits &= 0x7fffffffu;
        if (lane.negative) bits ^= 0x80000000u;
    } else if (lane.negative) bits = 0u-bits;
    return bits;
}
int lower_is_constant(const Lower *l, Lane lane, uint32_t *bits) {
    if (cg_node(l->graph,lane)->op != OP_CONSTANT) return 0;
    *bits = constant_bits(l->graph,lane);
    return 1;
}

/* One lane of an operation on constants. Returns 0 when it is not folded. */
static int fold(const Request *r, unsigned from, const uint32_t *x, uint32_t *out) {
    if (r->op == OP_CONVERT) {
        double v = is_float(from) ? as_float(x[0]) : is_signed(from) ? (double)(int32_t)x[0] : (double)x[0];
        if (is_float(r->base)) *out = as_bits((float)v);
        else if (r->base == BASE_BOOL) *out = v != 0;
        else if (!(v > -2147483649.0 && v < 4294967296.0)) return 0;
        else *out = v < 0 ? (uint32_t)(int32_t)v : (uint32_t)v;
        return 1;
    }
    if (r->op == OP_SELECT) { *out = x[0] ? x[1] : x[2]; return 1; }
    if (r->op == OP_COMPARE) {
        double a = is_float(from) ? as_float(x[0]) : is_signed(from) ? (double)(int32_t)x[0] : (double)x[0];
        double b = is_float(from) ? as_float(x[1]) : is_signed(from) ? (double)(int32_t)x[1] : (double)x[1];
        const int results[] = {a == b, a != b, a < b, a <= b, a > b, a >= b};
        *out = (uint32_t)results[r->detail];
        return 1;
    }
    if (is_float(r->base)) {
        float a = as_float(x[0]), b = r->count > 1 ? as_float(x[1]) : 0, c = r->count > 2 ? as_float(x[2]) : 0, v;
        switch (r->op) {
        case OP_ADD: v = a+b; break;
        case OP_MULTIPLY: v = a*b; break;
        case OP_MAD: v = a*b+c; break;
        case OP_MIN: v = a < b ? a : b; break;
        case OP_MAX: v = a > b ? a : b; break;
        case OP_FRACTION: v = a-floorf(a); break;
        case OP_FLOOR: v = floorf(a); break;
        case OP_SINE: v = (float)sin((double)a); break;
        case OP_COSINE: v = (float)cos((double)a); break;
        case OP_ROOT: if (!(a >= 0)) return 0; v = (float)sqrt((double)a); break;
        case OP_RECIPROCAL: if (a == 0) return 0; v = 1/a; break;
        case OP_INVERSE_ROOT: if (!(a > 0)) return 0; v = (float)(1/sqrt((double)a)); break;
        case OP_LOG2: if (!(a > 0)) return 0; v = (float)log2((double)a); break;
        case OP_EXP2: v = (float)exp2((double)a); break;
        default: return 0;
        }
        *out = as_bits(v);
        return 1;
    }
    uint32_t a = x[0], b = r->count > 1 ? x[1] : 0;
    int sign = is_signed(r->base);
    switch (r->op) {
    case OP_ADD: *out = a+b; break;
    case OP_MULTIPLY: *out = a*b; break;
    case OP_MAD: *out = a*b+x[2]; break;
    case OP_MIN: *out = (sign ? (int32_t)a < (int32_t)b : a < b) ? a : b; break;
    case OP_MAX: *out = (sign ? (int32_t)a > (int32_t)b : a > b) ? a : b; break;
    case OP_AND: *out = a & b; break;
    case OP_OR: *out = a | b; break;
    case OP_XOR: *out = a ^ b; break;
    case OP_SHIFT_LEFT: *out = b < 32 ? a << b : 0; break;
    case OP_SHIFT_RIGHT:
        if (b >= 32) return 0;
        *out = sign && a>>31 ? ~(~a >> b) : a >> b;
        break;
    case OP_DIVIDE:
    case OP_REMAINDER:
        if (!b || (sign && a == 0x80000000u && b == 0xffffffffu)) return 0;
        if (sign) *out = (uint32_t)(r->op == OP_DIVIDE ? (int32_t)a/(int32_t)b : (int32_t)a%(int32_t)b);
        else *out = r->op == OP_DIVIDE ? a/b : a%b;
        break;
    default: return 0;
    }
    return 1;
}

/* A component of a computed vector that only depends on constants. */
static int is_settled(const Lower *l, Lane lane, uint32_t *bits, unsigned depth) {
    const Node *n = cg_node(l->graph,lane);
    Request r = {0};
    uint32_t x[3] = {0};
    if (lower_is_constant(l,lane,bits)) return 1;
    if (!depth || !is_float(n->base) || (n->op != OP_ADD && n->op != OP_MULTIPLY && n->op != OP_MIN && n->op != OP_MAX)) return 0;
    r.op = (Op)n->op;
    r.base = (Base)n->base;
    r.width = 1;
    r.count = n->count;
    for (unsigned i = 0; i < n->count; ++i) if (!is_settled(l,n->in[i].lane[lane.lane],x+i,depth-1)) return 0;
    if (!fold(&r,n->base,x,bits)) return 0;
    if (lane.absolute) *bits &= 0x7fffffffu;
    if (lane.negative) *bits ^= 0x80000000u;
    return 1;
}

int cg_surrounds(const Graph *g, unsigned a, unsigned b) {
    for (; b != a; b = g->arms.items[b-1]) if (!b) return 0;
    return 1;
}
int cg_is_steady(const Graph *g, Lane l, unsigned depth) {
    const Node *n = cg_node(g,l);
    if (n->op == OP_CONSTANT || n->op == OP_UNIFORM) return 1;
    if (!depth || n->op == OP_INPUT || n->op == OP_TEXTURE || n->op == OP_PHI || n->op == OP_INDEXED) return 0;
    for (unsigned k = 0; k < n->count; ++k) for (unsigned i = 0; i < 4; ++i) {
        unsigned lanes = n->op == OP_DOT ? n->value : n->width;
        if (i < lanes && !cg_is_steady(g,n->in[k].lane[i],depth-1)) return 0;
    }
    return 1;
}
Operand lower_emit(Lower *l, const Request *r) {
    Graph *g = l->graph;
    Operand out = {0};
    int constants = r->count > 0 && r->op != OP_TEXTURE && r->op != OP_KILL && r->op != OP_INDEXED && r->op != OP_PHI;
    unsigned used = r->op == OP_DOT ? r->value : r->width;
    for (unsigned i = 0; i < r->count && constants; ++i)
        for (unsigned k = 0; k < used; ++k) constants = constants && cg_node(g,r->in[i].lane[k])->op == OP_CONSTANT;
    if (constants && r->op == OP_DOT) {
        float sum = 0;
        for (unsigned k = 0; k < used; ++k) sum += as_float(constant_bits(g,r->in[0].lane[k]))*as_float(constant_bits(g,r->in[1].lane[k]));
        out.lane[0] = constant(l,r->base,as_bits(sum));
        return out;
    }
    for (unsigned k = 0; k < r->width && constants; ++k) {
        uint32_t x[3] = {0}, bits;
        for (unsigned i = 0; i < r->count; ++i) x[i] = constant_bits(g,r->in[i].lane[k]);
        /* A comparison and a conversion depend on the type of their operand. */
        constants = fold(r,cg_node(g,r->in[0].lane[k])->base,x,&bits);
        if (constants) out.lane[k] = constant(l,r->base,bits);
    }
    if (constants) return out;
    if (r->op == OP_SELECT) { /* the choice is known */
        uint32_t bits;
        unsigned k = 0;
        for (; k < r->width && lower_is_constant(l,r->in[0].lane[k],&bits); ++k) out.lane[k] = r->in[bits ? 1 : 2].lane[k];
        if (k == r->width) return out;
    }
    if (g->nodes.count >= NO_BLOCK) cg_fail(l->cg,r->at,"the program is too large");
    uint16_t index = (uint16_t)g->nodes.count;
    Node *n = PUSH(l->cg,g->nodes);
    n->op = (uint8_t)r->op;
    n->base = (uint8_t)r->base;
    n->width = (uint8_t)r->width;
    n->count = (uint8_t)r->count;
    n->detail = r->detail;
    n->late = (uint8_t)l->late;
    n->begun = (uint16_t)l->begun;
    n->statement = l->statement;
    n->arm = l->arm;
    n->chosen = l->chosen;
    n->value = r->value;
    n->stride = r->stride;
    n->block = l->block;
    n->at = r->at ? r->at : l->at;
    if (r->count) {
        n->in = cg_alloc(l->cg,r->count*sizeof *n->in);
        memcpy(n->in,r->in,r->count*sizeof *n->in);
    }
    for (unsigned k = 0; k < r->width; ++k) out.lane[k] = (Lane){index,(uint16_t)k,0,0,0,0};
    return out;
}

/* Values ------------------------------------------------------------------ */

Value lower_new(Lower *l, const Type *type) {
    return (Value){type,cg_alloc(l->cg,(type->lanes ? type->lanes : 1)*sizeof(Lane)),0};
}

Value lower_number(Lower *l, Base base, uint32_t bits, int literal) {
    Value v = lower_new(l,cg_type(l->cg,base,0,0));
    v.lanes[0] = constant(l,base,bits);
    v.literal = literal;
    return v;
}

/* What a variable holds before the first assignment: zero, except that an output of it is not written. */
static Value unset(Lower *l, const Type *type) {
    Value v = lower_new(l,type);
    Graph *g = l->graph;
    Node *n = PUSH(l->cg,g->nodes);
    if (g->nodes.count > NO_BLOCK) cg_fail(l->cg,l->at,"the program is too large");
    n->op = OP_CONSTANT;
    n->detail = 1;
    n->base = BASE_FLOAT;
    n->width = 1;
    n->block = NO_BLOCK;
    for (uint32_t i = 0; i < type->lanes; ++i) v.lanes[i] = (Lane){(uint16_t)(g->nodes.count-1),0,0,0,0,0};
    return v;
}
static Value zero(Lower *l, const Type *type) {
    Value v = lower_new(l,type);
    if (type->base == BASE_ARRAY) {
        for (uint32_t i = 0; i < type->count; ++i) memcpy(v.lanes+i*type->element->lanes,zero(l,type->element).lanes,type->element->lanes*sizeof(Lane));
    } else if (type->base == BASE_STRUCT) {
        for (uint32_t i = 0; i < type->record->fields.count; ++i) {
            const Variable *f = type->record->fields.items+i;
            memcpy(v.lanes+f->offset,zero(l,f->type).lanes,f->type->lanes*sizeof(Lane));
        }
    } else for (uint32_t i = 0; i < type->lanes; ++i) v.lanes[i] = constant(l,type->base,0);
    return v;
}

Value lower_element(Lower *l, Value v, uint32_t index) {
    const Type *t = v.type;
    const Type *e = t->base == BASE_ARRAY ? t->element : t->rows ? cg_type(l->cg,(Base)t->base,0,t->columns) : cg_type(l->cg,(Base)t->base,0,0);
    return (Value){e,v.lanes+index*e->lanes,v.literal};
}

static void negate(Lower *l, Value v) {
    int variable = 0;
    if (v.type->base == BASE_BOOL) return; /* -true is true */
    for (uint32_t i = 0; i < v.type->lanes; ++i) variable |= cg_node(l->graph,v.lanes[i])->op != OP_CONSTANT;
    for (uint32_t i = 0; i < v.type->lanes; ++i) {
        const Node *n = cg_node(l->graph,v.lanes[i]);
        v.lanes[i].negative ^= 1;
        if (n->op == OP_CONSTANT && !(variable && is_float(n->base))) v.lanes[i] = constant(l,n->base,constant_bits(l->graph,v.lanes[i]));
    }
}

Value lower_each(Lower *l, Op op, const Type *type, const Value *args, unsigned count, uint8_t detail, const Token *at) {
    Value out = lower_new(l,type);
    unsigned width = columns(type);
    for (unsigned row = 0; row < type->lanes; row += width) {
        Request r = {op,(Base)type->base,width,count,detail,0,0,{{{{0,0,0,0,0,0}}}},at};
        for (unsigned i = 0; i < count; ++i)
            for (unsigned k = 0; k < width; ++k) r.in[i].lane[k] = args[i].lanes[args[i].type->lanes == 1 ? 0 : row+k];
        Operand v = lower_emit(l,&r);
        memcpy(out.lanes+row,v.lane,width*sizeof(Lane));
    }
    return out;
}

/* Changes the base type only. The shape of v stays. */
static Value rebase(Lower *l, Value v, unsigned base, const Token *at) {
    const Type *t = cg_type(l->cg,(Base)base,v.type->rows,v.type->columns);
    if (v.type->base == base) return (Value){v.type,v.lanes,v.literal};
    if (base == BASE_BOOL) {
        Value args[2] = {v,zero(l,cg_type(l->cg,(Base)v.type->base,0,0))};
        return lower_each(l,OP_COMPARE,t,args,2,REL_NE,at);
    }
    /* A selection of constants selects converted ones. */
    Value args[3] = {lower_new(l,cg_type(l->cg,BASE_BOOL,v.type->rows,v.type->columns)),lower_new(l,v.type),lower_new(l,v.type)};
    uint32_t i = 0;
    for (; i < v.type->lanes; ++i) {
        const Node *n = cg_node(l->graph,v.lanes[i]);
        if (n->op != OP_SELECT) break;
        for (unsigned k = 0; k < 3; ++k) args[k].lanes[i] = n->in[k].lane[v.lanes[i].lane];
        if (cg_node(l->graph,args[1].lanes[i])->op != OP_CONSTANT || cg_node(l->graph,args[2].lanes[i])->op != OP_CONSTANT) break;
    }
    if (i == v.type->lanes) {
        for (unsigned k = 1; k < 3; ++k) args[k] = lower_each(l,OP_CONVERT,t,args+k,1,0,at);
        return lower_each(l,OP_SELECT,t,args,3,0,at);
    }
    return lower_each(l,OP_CONVERT,t,&v,1,0,at);
}

/* What it takes to pass a value of one type as another: nothing, a wider or a
 * narrower base type, spreading a scalar, dropping components. */
enum { FITS, WIDENS, NARROWS, SPREADS, DROPS, NEVER };

static unsigned conversion(const Type *from, const Type *to) {
    if (from == to) return FITS;
    if (from->base == BASE_ARRAY && to->base == BASE_ARRAY && from->count == to->count) return conversion(from->element,to->element) == FITS ? FITS : NEVER;
    if (!is_numeric(from) || !is_numeric(to)) return NEVER;
    if (from->rows == to->rows && from->columns == to->columns) return from->base < to->base ? WIDENS : NARROWS;
    if (is_scalar(from)) return SPREADS;
    if (is_scalar(to)) return DROPS;
    if ((from->rows != 0) == (to->rows != 0)) return to->rows <= from->rows && to->columns <= from->columns ? DROPS : NEVER;
    return from->lanes == to->lanes ? DROPS : NEVER;
}

static int same_fields(const Type *a, const Type *b) {
    if (a->base != BASE_STRUCT || b->base != BASE_STRUCT || a->record->fields.count != b->record->fields.count) return 0;
    for (uint32_t i = 0; i < a->record->fields.count; ++i)
        if (conversion(a->record->fields.items[i].type,b->record->fields.items[i].type) != FITS) return 0;
    return 1;
}

Value lower_convert(Lower *l, Value v, const Type *type, const Token *at) {
    const Type *t = v.type;
    if (t == type) return v;
    if (same_fields(t,type)) return (Value){type,v.lanes,0};
    unsigned how = conversion(t,type);
    if (how == FITS) return (Value){type,v.lanes,0};
    if (how == NEVER) cg_fail(l->cg,at,is_numeric(t) && is_numeric(type) ? "cannot convert to a larger type" : "cannot convert between these types");
    Value shaped = lower_new(l,cg_type(l->cg,(Base)t->base,type->rows,type->columns));
    shaped.literal = 0;
    unsigned rows = type->rows ? type->rows : 1, from = columns(t), to = columns(type);
    if (is_scalar(t)) {
        for (uint32_t i = 0; i < type->lanes; ++i) {
            shaped.lanes[i] = v.lanes[0];
            shaped.lanes[i].selected = 0;
        }
    } else if (t->lanes == type->lanes) memcpy(shaped.lanes,v.lanes,t->lanes*sizeof(Lane));
    else for (unsigned r = 0; r < rows; ++r) for (unsigned c = 0; c < to; ++c) shaped.lanes[r*to+c] = v.lanes[r*from+c];
    /* Convert a scalar once, before it is spread. */
    if (t->lanes == 1 && type->lanes > 1 && t->base != type->base) {
        Lane one = rebase(l,(Value){cg_type(l->cg,(Base)t->base,0,0),v.lanes,v.literal},type->base,at).lanes[0];
        shaped.type = type;
        for (uint32_t i = 0; i < type->lanes; ++i) shaped.lanes[i] = one;
        return shaped;
    }
    shaped = rebase(l,shaped,type->base,at);
    shaped.type = type;
    return shaped;
}

/* A literal adapts to the other side, only a real one keeps its type beside an integer. */
static unsigned common_base(const Value *a, const Value *b) {
    unsigned x = a->type->base, y = b->type->base;
    if (a->literal != b->literal) {
        unsigned adapting = a->literal ? x : y, other = a->literal ? y : x;
        return adapting == BASE_FLOAT && other > BASE_BOOL && is_integer(other) ? BASE_FLOAT : other;
    }
    return x > y ? x : y;
}

const Type *lower_common(Lower *l, const Value *a, const Value *b, const Token *at) {
    const Type *x = a->type, *y = b->type;
    if (!is_numeric(x) || !is_numeric(y)) cg_fail(l->cg,at,"the operator needs numeric operands");
    Base base = (Base)common_base(a,b);
    if (is_scalar(x)) return cg_type(l->cg,base,y->rows,y->columns);
    if (is_scalar(y)) return cg_type(l->cg,base,x->rows,x->columns);
    if (x->rows != y->rows || (x->rows && x->columns != y->columns)) cg_fail(l->cg,at,"the operands have different shapes");
    return cg_type(l->cg,base,x->rows,x->columns < y->columns ? x->columns : y->columns);
}

Value lower_binary(Lower *l, uint32_t op, Value a, Value b, const Token *at) {
    int literal = a.literal && b.literal;
    if (op == P2('&','&') || op == P2('|','|')) {
        const Type *t = lower_common(l,&a,&b,at);
        t = cg_type(l->cg,BASE_BOOL,t->rows,t->columns);
        Value args[2] = {lower_convert(l,a,t,at),lower_convert(l,b,t,at)};
        return lower_each(l,op == P2('&','&') ? OP_AND : OP_OR,t,args,2,0,at);
    }
    const Type *t = lower_common(l,&a,&b,at);
    static const struct { uint32_t op; Relation relation; } relations[] = {
        {P2('=','='),REL_EQ},{P2('!','='),REL_NE},{P1('<'),REL_LT},{P2('<','='),REL_LE},{P1('>'),REL_GT},{P2('>','='),REL_GE}
    };
    for (unsigned i = 0; i < COUNT(relations); ++i) if (relations[i].op == op) {
        Value args[2] = {lower_convert(l,a,t,at),lower_convert(l,b,t,at)};
        return lower_each(l,OP_COMPARE,cg_type(l->cg,BASE_BOOL,t->rows,t->columns),args,2,(uint8_t)relations[i].relation,at);
    }
    Value args[2] = {lower_convert(l,a,t,at),lower_convert(l,b,t,at)};
    Op code;
    switch (op) {
    case P1('+'): code = OP_ADD; break;
    case P1('-'): {
        Value copy = lower_new(l,t);
        memcpy(copy.lanes,args[1].lanes,t->lanes*sizeof(Lane));
        unsigned zeros = 0, known = 0;
        for (uint32_t i = 0; i < t->lanes && is_float(t->base); ++i) if (cg_node(l->graph,copy.lanes[i])->op == OP_CONSTANT) {
            ++known;
            zeros |= (unsigned)!constant_bits(l->graph,copy.lanes[i])<<i;
        }
        negate(l,copy);
        for (uint32_t i = 0; i < t->lanes && known == t->lanes; ++i) if (zeros>>i & 1) copy.lanes[i] = constant(l,t->base,0); /* a zero that is subtracted has no sign */
        args[1] = copy;
        code = OP_ADD;
        break;
    }
    case P1('*'): code = OP_MULTIPLY; break;
    case P1('/'):
        if (is_float(t->base)) {
            args[1] = lower_each(l,OP_RECIPROCAL,t,args+1,1,0,at);
            code = OP_MULTIPLY;
        } else code = OP_DIVIDE;
        break;
    case P1('%'):
        if (is_float(t->base)) {
            Expr call = {0};
            call.at = at;
            call.name = cg_name(l->cg,"fmod",4);
            call.library = 1;
            Value v = invoke(l,&call,args,2);
            v.literal = literal;
            return v;
        }
        code = OP_REMAINDER;
        break;
    case P1('&'): code = OP_AND; break;
    case P1('|'): code = OP_OR; break;
    case P1('^'): code = OP_XOR; break;
    case P2('<','<'): code = OP_SHIFT_LEFT; break;
    case P2('>','>'): code = OP_SHIFT_RIGHT; break;
    default: cg_fail(l->cg,at,"unsupported operator");
    }
    if (code >= OP_AND && code <= OP_REMAINDER && (is_float(t->base) || t->base == BASE_BOOL)) cg_fail(l->cg,at,"the operator needs integers");
    Value v = lower_each(l,code,t,args,2,0,at);
    v.literal = literal;
    return v;
}

/* Control flow and variables ---------------------------------------------- */

static uint16_t new_block(Lower *l) {
    if (l->graph->blocks.count >= NO_BLOCK) cg_fail(l->cg,l->at,"the program is too large");
    Block *b = PUSH(l->cg,l->graph->blocks);
    b->to[0] = b->to[1] = NO_BLOCK;
    return (uint16_t)(l->graph->blocks.count-1);
}

static void link_blocks(Lower *l, uint16_t from, uint16_t to, unsigned exit) {
    l->graph->blocks.items[from].to[exit] = to;
    *PUSH(l->cg,l->graph->blocks.items[to].from) = from;
}

static void jump(Lower *l, uint16_t to) {
    if (l->block != NO_BLOCK) link_blocks(l,l->block,to,0);
    l->block = NO_BLOCK;
}

static void branch(Lower *l, Lane condition, uint16_t yes, uint16_t no) {
    if (l->block == NO_BLOCK) return;
    l->graph->blocks.items[l->block].condition = condition;
    link_blocks(l,l->block,yes,0);
    link_blocks(l,l->block,no,1);
    l->block = NO_BLOCK;
}

static void write_definition(Lower *l, uint16_t cell, uint16_t block, Operand v) {
    Cell *c = l->cells.items+cell;
    for (Definition *d = c->definitions; d; d = d->next) if (d->block == block) { d->value = v; return; }
    Definition *d = NEW(l->cg,Definition);
    d->block = block;
    d->value = v;
    d->next = c->definitions;
    c->definitions = d;
}

static Operand phi(Lower *l, uint16_t cell, uint16_t block, unsigned count) {
    const Cell *c = l->cells.items+cell;
    Request r = {OP_PHI,(Base)c->base,c->width,0,0,0,0,{{{{0,0,0,0,0,0}}}},l->at};
    uint16_t current = l->block;
    l->block = block;
    Operand v = lower_emit(l,&r);
    l->block = current;
    Node *n = l->graph->nodes.items+v.lane[0].node;
    if (count) n->in = cg_alloc(l->cg,count*sizeof *n->in);
    n->count = (uint8_t)count;
    return v;
}

/* Reads the variable at the end of every predecessor. */
static void complete(Lower *l, uint16_t cell, uint16_t block, uint16_t node) {
    unsigned count = l->graph->blocks.items[block].from.count;
    if (count > 255) cg_fail(l->cg,l->at,"too many paths join");
    if (!l->graph->nodes.items[node].in) l->graph->nodes.items[node].in = cg_alloc(l->cg,count*sizeof(Operand));
    l->graph->nodes.items[node].count = (uint8_t)count;
    for (unsigned i = 0; i < count; ++i) {
        Operand v = read_cell(l,cell,l->graph->blocks.items[block].from.items[i]);
        l->graph->nodes.items[node].in[i] = v;
    }
}

static Operand read_cell(Lower *l, uint16_t cell, uint16_t block) {
    /* Follow single predecessors without recursion. */
    uint16_t first = block;
    Operand v;
    for (;;) {
        const Block *b = l->graph->blocks.items+block;
        const Definition *d = l->cells.items[cell].definitions;
        while (d && d->block != block) d = d->next;
        if (d) { v = d->value; break; }
        if (!b->sealed) {
            v = phi(l,cell,block,0);
            *PUSH(l->cg,l->pending) = (Pending){block,cell,(uint16_t)v.lane[0].node};
            write_definition(l,cell,block,v);
            break;
        }
        if (b->from.count == 1) { block = b->from.items[0]; continue; }
        if (!b->from.count) {
            /* Never written. */
            for (unsigned k = 0; k < 4; ++k) v.lane[k] = constant(l,l->cells.items[cell].base,0);
            break;
        }
        v = phi(l,cell,block,b->from.count);
        write_definition(l,cell,block,v);
        if (++l->depth > 1000) cg_fail(l->cg,l->at,"control flow is nested too deeply");
        complete(l,cell,block,(uint16_t)v.lane[0].node);
        --l->depth;
        break;
    }
    if (first != block) write_definition(l,cell,first,v);
    return v;
}

static void seal(Lower *l, uint16_t block) {
    for (uint32_t i = 0; i < l->pending.count; ++i) {
        Pending p = l->pending.items[i];
        if (p.block == block) complete(l,p.cell,block,p.node);
    }
    uint32_t kept = 0;
    for (uint32_t i = 0; i < l->pending.count; ++i) if (l->pending.items[i].block != block) l->pending.items[kept++] = l->pending.items[i];
    l->pending.count = kept;
    l->graph->blocks.items[block].sealed = 1;
}

/* Continues in a block whose predecessors are all known. A block reached only
 * by one jump is joined to the end of the block it comes from. */
static void enter(Lower *l, uint16_t block) {
    Block *b = l->graph->blocks.items+block;
    seal(l,block);
    if (!b->from.count) { l->block = NO_BLOCK; return; }
    Block *before = l->graph->blocks.items+b->from.items[0];
    if (b->from.count == 1 && before->to[1] == NO_BLOCK) {
        l->block = b->from.items[0];
        before->to[0] = NO_BLOCK;
        b->from.count = 0;
    } else l->block = block;
}

/* Assigns cells to the vectors inside a type. The map names cell and lane. */
static void allocate_cells(Lower *l, const Type *t, uint32_t *map) {
    if (t->base == BASE_ARRAY) {
        for (uint32_t i = 0; i < t->count; ++i) allocate_cells(l,t->element,map+i*t->element->lanes);
    } else if (t->base == BASE_STRUCT) {
        for (uint32_t i = 0; i < t->record->fields.count; ++i) allocate_cells(l,t->record->fields.items[i].type,map+t->record->fields.items[i].offset);
    } else for (uint32_t i = 0; i < t->lanes; i += columns(t)) {
        if (l->cells.count >= NO_BLOCK) cg_fail(l->cg,l->at,"the program has too many variables");
        for (unsigned k = 0; k < columns(t); ++k) map[i+k] = l->cells.count<<2 | k;
        Cell *c = PUSH(l->cg,l->cells);
        c->base = t->base;
        c->width = (uint8_t)columns(t);
    }
}

static void create(Lower *l, Variable *v) {
    v->state = cg_alloc(l->cg,(v->type->lanes ? v->type->lanes : 1)*sizeof(uint32_t));
    allocate_cells(l,v->type,v->state);
}

/* Writes lanes[i] of the variable. The list may name lanes in any order. */
static void store(Lower *l, Variable *v, const uint32_t *lanes, uint32_t count, const Lane *from) {
    if (l->block == NO_BLOCK) return;
    v->assigned = ++l->stores;
    const uint32_t *map = v->state;
    for (uint32_t i = 0; i < count;) {
        uint16_t cell = (uint16_t)(map[lanes ? lanes[i] : i]>>2);
        unsigned width = l->cells.items[cell].width, given = 0;
        uint32_t end = i;
        while (end < count && map[lanes ? lanes[end] : end]>>2 == cell) given |= 1u << (map[lanes ? lanes[end] : end]&3), ++end;
        Operand value = {0};
        if (given != (1u<<width)-1) value = read_cell(l,cell,l->block);
        for (; i < end; ++i) value.lane[map[lanes ? lanes[i] : i]&3] = from[i];
        write_definition(l,cell,l->block,value);
    }
}

/* Values of a selection and bodies of statements load uniforms on their own, unless the code around them did so before. */
static uint16_t enter_arm(Lower *l) {
    uint16_t outer = l->arm;
    *PUSH(l->cg,l->arms) = outer;
    l->arm = (uint16_t)l->arms.count;
    return outer;
}
static void note_load(Lower *l, const Variable *v) {
    for (uint32_t i = 0; i < l->graph->uniforms.count; ++i) {
        Uniform *u = l->graph->uniforms.items+i;
        if (u->variable != v) continue;
        for (unsigned arm = l->arm;; arm = l->arms.items[arm-1]) {
            for (uint32_t k = 0; k < u->loads.count; ++k) if (u->loads.items[k] == arm) return;
            if (!arm) break;
        }
        *PUSH(l->cg,u->loads) = l->arm;
        return;
    }
}

static Value load(Lower *l, const Variable *v) {
    Value out = lower_new(l,v->type);
    const uint32_t *map = v->state;
    if (!map) cg_fail(l->cg,l->at,"the variable has no value here");
    if (l->block == NO_BLOCK) return zero(l,v->type);
    for (uint32_t i = 0; i < v->type->lanes;) {
        uint16_t cell = (uint16_t)(map[i]>>2);
        Operand value = read_cell(l,cell,l->block);
        for (; i < v->type->lanes && map[i]>>2 == cell; ++i) out.lanes[i] = value.lane[map[i]&3];
    }
    return out;
}

/* Whether a value is all that one node gives, or a row of a matrix. */
static int is_whole(const Lower *l, Value v) {
    unsigned first = v.lanes[0].lane;
    if (first%columns(v.type) || (v.type->lanes < 4 && cg_node(l->graph,v.lanes[0])->width > v.type->lanes)) return 0;
    for (uint32_t i = 1; i < v.type->lanes; ++i) if (v.lanes[i].node != v.lanes[0].node || v.lanes[i].lane != first+i) return 0;
    return 1;
}

/* Places an assignment can write to. */
typedef struct {
    Variable *variable;
    const Type *type;
    uint32_t *lanes;
    const uint32_t *vector; /* the lanes of the vector from which a selector takes them, or NULL */
    const Type *whole;      /* its type */
    /* A dynamic index selects one of count groups of type->lanes lanes. */
    uint32_t count;
    Lane index;
    int constant;
} Place;

/* Selected components, or 0 when the name is not a selector. */
static unsigned swizzle(const Name *name, unsigned width, uint8_t *lanes) {
    static const char sets[] = "xyzwrgba";
    if (name->length > 4) return 0;
    for (uint32_t i = 0; i < name->length; ++i) {
        const char *at = strchr(sets,name->text[i]);
        if (!at) return 0;
        lanes[i] = (uint8_t)((at-sets)&3);
        if (lanes[i] >= width) return 0;
    }
    return name->length;
}

/* _m00_m11 counts from zero, _11_22 from one. */
static unsigned matrix_selector(const Name *name, const Type *t, uint8_t *lanes) {
    unsigned step = name->length > 1 && name->text[1] == 'm' ? 4 : 3, n = name->length/step;
    if (name->length%step || n > 4) return 0;
    for (unsigned i = 0; i < n; ++i) {
        const char *s = name->text+i*step;
        if (s[0] != '_' || (step == 4 && s[1] != 'm')) return 0;
        unsigned row = (unsigned)(s[step-2]-'0')-(step == 3), column = (unsigned)(s[step-1]-'0')-(step == 3);
        if (row >= t->rows || column >= t->columns) return 0;
        lanes[i] = (uint8_t)(row*t->columns+column);
    }
    return n;
}

static const Variable *field(const Type *t, const Name *name) {
    for (uint32_t i = 0; i < t->record->fields.count; ++i) if (t->record->fields.items[i].name == name) return t->record->fields.items+i;
    return NULL;
}

/* The type and first lane of a member. Selectors return their lanes in order. */
static const Type *member(Lower *l, const Expr *e, const Type *t, uint8_t *lanes, unsigned *count, uint32_t *offset) {
    *offset = 0;
    *count = 0;
    if (t->base == BASE_STRUCT) {
        const Variable *f = field(t,e->name);
        if (!f) cg_fail(l->cg,e->at,"unknown member");
        *offset = f->offset;
        return f->type;
    }
    if (is_numeric(t)) *count = t->rows ? matrix_selector(e->name,t,lanes) : swizzle(e->name,columns(t),lanes);
    if (!*count) cg_fail(l->cg,e->at,"invalid component selector");
    return cg_type(l->cg,(Base)t->base,0,*count == 1 ? 0 : *count);
}

static uint32_t index_count(Lower *l, const Type *t, const Token *at) {
    if (t->base == BASE_ARRAY) return t->count;
    if (!is_numeric(t)) cg_fail(l->cg,at,"this value cannot be indexed");
    return t->rows ? t->rows : columns(t); /* a row of a one column matrix is a scalar */
}

static Value index_value(Lower *l, const Expr *e) {
    Value v = expression(l,e);
    if (!is_numeric(v.type) || v.type->lanes != 1) cg_fail(l->cg,e->at,"an index must be a scalar");
    return rebase(l,v,BASE_INT,e->at);
}

static Place part(Lower *l, const Expr *e) {
    if (e->kind == EXPR_NAME) {
        const Type *t = e->variable->type;
        Place p = {e->variable,t,cg_alloc(l->cg,(t->lanes ? t->lanes : 1)*sizeof(uint32_t)),NULL,NULL,0,{0,0,0,0,0,0},0};
        if (!p.variable->state) cg_fail(l->cg,e->at,"this value cannot be assigned");
        for (uint32_t i = 0; i < t->lanes; ++i) p.lanes[i] = i;
        p.constant = (e->variable->flags & IS_CONST) != 0;
        return p;
    }
    if (e->kind == EXPR_MEMBER) {
        Place p = part(l,e->a);
        uint8_t lanes[4];
        unsigned count;
        uint32_t offset;
        const Type *whole = p.type;
        p.type = member(l,e,p.type,lanes,&count,&offset);
        if (p.count) cg_fail(l->cg,e->at,"a member behind a computed index cannot be assigned");
        if (count) {
            uint32_t chosen[4], *vector = cg_alloc(l->cg,whole->lanes*sizeof *vector);
            memcpy(vector,p.lanes,whole->lanes*sizeof *vector);
            p.vector = vector;
            p.whole = whole;
            for (unsigned i = 0; i < count; ++i) {
                for (unsigned j = 0; j < i; ++j) if (lanes[i] == lanes[j]) cg_fail(l->cg,e->at,"a write mask repeats a component");
                chosen[i] = p.lanes[lanes[i]];
            }
            memcpy(p.lanes,chosen,count*sizeof *chosen);
        } else {
            p.lanes += offset;
            p.constant = 0; /* the SDK lets the members of constant structures change */
        }
        return p;
    }
    if (e->kind == EXPR_INDEX) {
        Place p = part(l,e->a);
        uint32_t count = index_count(l,p.type,e->at), bits;
        Value i = index_value(l,e->b);
        Value whole = {p.type,NULL,0};
        if (p.count) cg_fail(l->cg,e->at,"only one index of an assignment may be computed");
        p.type = lower_element(l,whole,0).type;
        if (lower_is_constant(l,i.lanes[0],&bits)) {
            if (bits >= count) cg_fail(l->cg,e->at,"the index is out of range");
            p.lanes += bits*p.type->lanes;
        } else {
            p.count = count;
            p.index = i.lanes[0];
        }
        return p;
    }
    cg_fail(l->cg,e->at,"this expression cannot be assigned");
}
static Place place(Lower *l, const Expr *e) {
    Place p = part(l,e);
    if (p.constant) cg_fail(l->cg,e->at,"a constant cannot be assigned");
    return p;
}

/* index == i ? a : b for every lane. */
static Value choose(Lower *l, Lane index, uint32_t i, Value a, Value b, const Token *at) {
    const Type *integer = cg_type(l->cg,(Base)cg_node(l->graph,index)->base,0,0);
    Value pair[2] = {{integer,&index,0},lower_number(l,(Base)integer->base,i,0)};
    Value args[3] = {lower_each(l,OP_COMPARE,cg_type(l->cg,BASE_BOOL,0,0),pair,2,REL_EQ,at),a,b};
    uint32_t k = 0;
    while (k < a.type->lanes && cg_same(a.lanes[k],b.lanes[k])) ++k;
    if (k == a.type->lanes) return a;
    if (!is_numeric(a.type)) cg_fail(l->cg,at,"a computed index needs numeric elements");
    return lower_each(l,OP_SELECT,a.type,args,3,0,at);
}

/* The value of a variable is an input or uniform as it is. */
static void note_copy(Lower *l, const Value *v) {
    Copy c = {l->graph->nodes.count,v->type->lanes,{{0}}};
    if (!c.width || c.width > 4) return;
    for (uint32_t i = 0; i < c.width; ++i) {
        unsigned op = cg_node(l->graph,v->lanes[i])->op;
        c.lane[i] = v->lanes[i];
        if ((op != OP_INPUT && op != OP_UNIFORM) || c.lane[i].node != c.lane[0].node || c.lane[i].lane/4 != c.lane[0].lane/4 || c.lane[i].negative || c.lane[i].absolute) return;
    }
    *PUSH(l->cg,l->graph->copies) = c;
}
static void assign(Lower *l, const Place *p, Value v, const Token *at) {
    v = lower_convert(l,v,p->type,at);
    note_copy(l,&v);
    if (!p->count) { store(l,p->variable,p->lanes,p->type->lanes,v.lanes); return; }
    for (uint32_t i = 0; i < p->count; ++i) {
        Value all = load(l,p->variable), old = lower_new(l,p->type);
        for (uint32_t k = 0; k < p->type->lanes; ++k) old.lanes[k] = all.lanes[p->lanes[i*p->type->lanes+k]];
        store(l,p->variable,p->lanes+i*p->type->lanes,p->type->lanes,choose(l,p->index,i,v,old,at).lanes);
    }
}

static Value read_place(Lower *l, const Place *p) {
    Value all = load(l,p->variable), v = lower_new(l,p->type);
    if (p->count) cg_fail(l->cg,l->at,"a computed index cannot be updated in place");
    for (uint32_t i = 0; i < p->type->lanes; ++i) v.lanes[i] = all.lanes[p->lanes[i]];
    if (p->vector) {
        Value whole = lower_new(l,p->whole);
        for (uint32_t i = 0; i < p->whole->lanes; ++i) whole.lanes[i] = all.lanes[p->vector[i]];
        for (uint32_t i = 0; i < p->type->lanes; ++i) v.lanes[i].torn |= !is_whole(l,whole);
    }
    return v;
}

/* Initializers ------------------------------------------------------------ */

/* Components of a braced list or constructor in reading order. */
typedef struct { LIST(Lane) lanes; } Flat;

static void flatten(Lower *l, const Expr *e, Flat *out, const Type *leaf) {
    if (e->kind == EXPR_LIST) {
        for (const Expr *x = e->a; x; x = x->next) flatten(l,x,out,leaf);
        return;
    }
    Value v = expression(l,e);
    if (leaf && is_numeric(v.type)) v = rebase(l,v,leaf->base,e->at);
    for (uint32_t i = 0; i < v.type->lanes; ++i) *PUSH(l->cg,out->lanes) = v.lanes[i];
}

static Value initializer(Lower *l, const Expr *e, const Type *t) {
    if (e->kind != EXPR_LIST) return lower_convert(l,expression(l,e),t,e->at);
    Value out = lower_new(l,t);
    if (t->base == BASE_ARRAY || t->base == BASE_STRUCT) {
        const Expr *x = e->a;
        uint32_t n = t->base == BASE_ARRAY ? t->count : t->record->fields.count, given = 0;
        for (const Expr *k = x; k; k = k->next) ++given;
        if (given == n) {
            for (uint32_t i = 0; i < n; ++i, x = x->next) {
                const Type *part = t->base == BASE_ARRAY ? t->element : t->record->fields.items[i].type;
                Value v = initializer(l,x,part);
                memcpy(out.lanes+(t->base == BASE_ARRAY ? i*part->lanes : t->record->fields.items[i].offset),v.lanes,part->lanes*sizeof(Lane));
            }
            return out;
        }
        if (t->base == BASE_STRUCT) cg_fail(l->cg,e->at,"the initializer does not match the structure");
    }
    const Type *leaf = t;
    while (leaf->base == BASE_ARRAY) leaf = leaf->element;
    Flat flat = {{NULL,0}};
    flatten(l,e,&flat,is_numeric(leaf) ? leaf : NULL);
    if (flat.lanes.count != t->lanes) cg_fail(l->cg,e->at,"the initializer has the wrong number of components");
    if (t->lanes) memcpy(out.lanes,flat.lanes.items,t->lanes*sizeof(Lane));
    return out;
}

/* Remembers a vector that is converted as a whole. lanes are its lanes when they are converted one by one. */
static Value note_row(Lower *l, Value v, const Lane *lanes) {
    Joined row = {v.lanes->node,(uint8_t)v.type->lanes,{{0,0,0,0,0,0}}};
    int apart = 0;
    for (unsigned i = 0; i < v.type->lanes; ++i) {
        if (v.lanes[i].node != row.node || v.lanes[i].lane != i) return v;
        apart |= cg_node(l->graph,v.lanes[i])->in->lane[i].node != cg_node(l->graph,*v.lanes)->in->lane[0].node;
        if (lanes) row.lane[i] = lanes[i];
    }
    if (apart) *PUSH(l->cg,l->graph->rows) = row;
    return v;
}
/* Whether every lane of a vector of floats is the conversion of a half, of which there are several. */
static int is_row_of_halves(const Lower *l, const Type *t, const Lane *lanes) {
    int apart = 0;
    if (!l->cg->fragment || t->base != BASE_FLOAT || t->lanes < 2 || t->lanes > 4 || columns(t) != t->lanes) return 0;
    for (unsigned i = 0; i < t->lanes; ++i) {
        const Node *n = cg_node(l->graph,lanes[i]);
        if (n->op != OP_CONVERT || lanes[i].negative || lanes[i].absolute || cg_node(l->graph,n->in->lane[lanes[i].lane])->base != BASE_HALF) return 0;
        apart |= lanes[i].node != lanes->node;
        for (unsigned k = 0; k < i; ++k) if (cg_same(lanes[i],lanes[k])) return 0;
    }
    return apart;
}
static Value construct(Lower *l, const Expr *e) {
    const Type *t = e->type;
    if (t->base == BASE_STRUCT) {
        Expr list = *e;
        list.kind = EXPR_LIST;
        return initializer(l,&list,t);
    }
    if (!is_numeric(t) || !e->a) cg_fail(l->cg,e->at,"invalid constructor");
    if (!e->a->next) return lower_convert(l,expression(l,e->a),t,e->at);
    Flat flat = {{NULL,0}};
    Value part[4];
    unsigned held = 0;
    int halves = t->base == BASE_FLOAT && l->cg->fragment && t->lanes <= 4; /* they are converted together */
    for (const Expr *x = e->a; x; x = x->next) {
        if (!halves || x->kind == EXPR_LIST || held == 4) { halves = 0; flatten(l,x,&flat,t); continue; }
        part[held] = expression(l,x);
        halves = is_numeric(part[held].type) && part[held].type->base == BASE_HALF && !part[held].literal;
        ++held;
        for (unsigned i = 0; i < held && !halves; ++i) {
            Value v = is_numeric(part[i].type) ? rebase(l,part[i],t->base,x->at) : part[i];
            for (uint32_t k = 0; k < v.type->lanes; ++k) *PUSH(l->cg,flat.lanes) = v.lanes[k];
        }
        if (!halves) held = 0;
    }
    if (halves) {
        for (unsigned i = 0; i < held; ++i) for (uint32_t k = 0; k < part[i].type->lanes; ++k) *PUSH(l->cg,flat.lanes) = part[i].lanes[k];
        if (flat.lanes.count != t->lanes) cg_fail(l->cg,e->at,"the constructor has the wrong number of components");
        Value v = {cg_type(l->cg,BASE_HALF,t->rows,t->columns),flat.lanes.items,0};
        return note_row(l,lower_each(l,OP_CONVERT,t,&v,1,1,e->at),NULL);
    }
    if (flat.lanes.count != t->lanes) cg_fail(l->cg,e->at,"the constructor has the wrong number of components");
    if (is_row_of_halves(l,t,flat.lanes.items)) { /* unless something reads them one by one, see settle_rows */
        Value v = lower_new(l,cg_type(l->cg,BASE_HALF,t->rows,t->columns));
        for (unsigned i = 0; i < t->lanes; ++i) v.lanes[i] = cg_node(l->graph,flat.lanes.items[i])->in->lane[flat.lanes.items[i].lane];
        return note_row(l,lower_each(l,OP_CONVERT,t,&v,1,1,e->at),flat.lanes.items);
    }
    return (Value){t,flat.lanes.items,0};
}

/* Calls ------------------------------------------------------------------- */

void overload_start(Overload *o, const Value *args, unsigned count) {
    memset(o,0,sizeof *o);
    o->args = args;
    o->count = count;
    o->adapted = -1;
    /* An untyped first argument takes the type of the others, unless they disagree or are untyped as well. */
    if (count < 2 || !args[0].literal || !is_scalar(args[0].type)) return;
    for (unsigned i = 1; i < count; ++i) {
        int base = args[i].type->base;
        if (args[i].literal) { o->adapted = -1; return; }
        if (!is_numeric(args[i].type) || (is_integer((unsigned)base) && base != BASE_BOOL)) continue;
        if (o->adapted >= 0 && o->adapted != base) { o->adapted = -1; return; }
        o->adapted = base;
    }
}

void overload_offer(Lower *l, Overload *o, const Type *const *parameters, uint32_t id) {
    int order = o->ties ? 0 : -1;
    uint8_t cost[MAX_ARGUMENTS];
    for (unsigned i = 0; i < o->count; ++i) {
        cost[i] = (uint8_t)conversion(o->args[i].type,parameters[i]);
        if (!order && cost[i] != o->cost[i]) order = cost[i] < o->cost[i] ? -1 : 1;
    }
    if (!order) ++o->ties;
    if (order < 0) {
        memcpy(o->cost,cost,o->count);
        o->ties = 1;
        o->best = id;
    }
    if (o->adapted < 0 || parameters[0] != cg_type(l->cg,(Base)o->adapted,0,0)) return;
    for (unsigned i = 1; i < o->count; ++i) {
        const Type *t = o->args[i].type, *p = parameters[i];
        if (t == p) continue;
        if (!is_numeric(t) || !is_integer(t->base) || t->base == BASE_BOOL || p != cg_type(l->cg,(Base)p->base,t->rows,t->columns)) return;
    }
    ++o->exact;
    o->exact_id = id;
}

uint32_t overload_finish(Lower *l, const Overload *o, const Token *at) {
    if (o->exact == 1) return o->exact_id;
    for (unsigned i = 0; i < o->count; ++i) if (o->cost[i] == NEVER) cg_fail(l->cg,at,"no matching function for this call");
    if (!o->ties) cg_fail(l->cg,at,"no matching function for this call");
    if (o->ties > 1) cg_fail(l->cg,at,"the call is ambiguous");
    return o->best;
}

static Function *overload(Lower *l, Function *list, const Name *name, const Value *args, unsigned count, const Token *at) {
    Overload o;
    overload_start(&o,args,count);
    uint32_t id = 0;
    for (Function *f = list; f; f = f->next, ++id) {
        const Type *types[MAX_ARGUMENTS];
        unsigned n = 0;
        const Variable *p = f->parameters;
        if (f->name != name) continue;
        for (; p && n < count; p = p->next) types[n++] = p->type;
        if (n < count || (p && !p->init)) continue;
        overload_offer(l,&o,types,id);
    }
    id = overload_finish(l,&o,at);
    for (; id; --id) list = list->next;
    if (!list->body) cg_fail(l->cg,at,"the function has no body");
    return list;
}

/* Whether an expression names a variable or a part of one. */
static int is_place(const Expr *e) {
    while (e && (e->kind == EXPR_MEMBER || e->kind == EXPR_INDEX)) e = e->a;
    return e && e->kind == EXPR_NAME;
}

/* Expands the body of f in place. */
static Value inline_call(Lower *l, Function *f, const Expr *e, Value *args, unsigned count) {
    if (f->busy) cg_fail(l->cg,e->at,"recursion is not supported");
    if (++l->depth > MAX_EXPANSION) cg_fail(l->cg,e->at,"calls are nested too deeply");
    Place *places = cg_alloc(l->cg,(count+1)*sizeof *places);
    const Expr *x = e->b ? e->b : e->a;
    unsigned i = 0;
    for (Variable *p = f->parameters; p; p = p->next, ++i) {
        const Token *at = x ? x->at : e->at;
        if (x && i < count && p->flags & IS_OUT) {
            if (is_place(x)) places[i] = place(l,x);
            else if (!e->b || i) cg_fail(l->cg,at,"an output argument must be a variable");
        }
        Value v = i >= count ? lower_convert(l,expression(l,p->init),p->type,e->at) :
                  p->flags & IS_OUT && !(p->flags & IS_IN) ? zero(l,p->type) : lower_convert(l,args[i],p->type,at);
        create(l,p);
        store(l,p,NULL,p->type->lanes,v.lanes);
        if (x && i < count) x = x == e->b ? e->a : x->next;
    }
    Variable *result = NULL;
    if (f->result->base != BASE_VOID) {
        result = NEW(l->cg,Variable);
        result->type = f->result;
        create(l,result);
    }
    Variable *outer_result = l->result;
    uint16_t outer_finish = l->finish;
    Target *outer_target = l->target;
    l->result = result;
    l->finish = NO_BLOCK;
    l->target = NULL;
    f->busy = 1;
    statement(l,f->body);
    f->busy = 0;
    if (l->finish != NO_BLOCK) {
        uint16_t finish = l->finish;
        jump(l,finish);
        enter(l,finish);
    }
    l->result = outer_result;
    l->finish = outer_finish;
    l->target = outer_target;
    --l->depth;
    i = 0;
    for (Variable *p = f->parameters; p && i < count; p = p->next, ++i)
        if (p->flags & IS_OUT && places[i].variable) assign(l,places+i,load(l,p),e->at);
    return result ? load(l,result) : (Value){f->result,NULL,0};
}

/* Calls e->name with arguments that are evaluated already. */
static Value invoke(Lower *l, const Expr *e, Value *args, unsigned count) {
    Function *f;
    if (e->b) {
        if (args[0].type->base != BASE_STRUCT) cg_fail(l->cg,e->at,"only structures have methods");
        f = overload(l,args[0].type->record->methods,e->name,args,count,e->at);
    } else if (e->name->functions && !e->library) f = overload(l,e->name->functions,e->name,args,count,e->at);
    else {
        Value out;
        int found = lower_intrinsic(l,e,args,count,&out,&f);
        if (!found) cg_fail(l->cg,e->at,"unknown function");
        if (found == 1) return out;
    }
    return inline_call(l,f,e,args,count);
}

static Value call(Lower *l, const Expr *e) {
    unsigned count = e->b != NULL;
    for (const Expr *x = e->a; x; x = x->next) ++count;
    if (count > MAX_ARGUMENTS) cg_fail(l->cg,e->at,"too many arguments");
    Value *args = cg_alloc(l->cg,(count+1)*sizeof *args);
    unsigned i = 0;
    if (e->b) args[i++] = expression(l,e->b);
    for (const Expr *x = e->a; x; x = x->next) args[i++] = expression(l,x);
    return invoke(l,e,args,count);
}

/* Expressions ------------------------------------------------------------- */

static Value indexed(Lower *l, const Expr *e) {
    Value v = expression(l,e->a), i = index_value(l,e->b);
    uint32_t count = index_count(l,v.type,e->at), bits;
    if (lower_is_constant(l,i.lanes[0],&bits)) {
        if (bits >= count) cg_fail(l->cg,e->at,"the index is out of range");
        return lower_element(l,v,bits);
    }
    Value first = lower_element(l,v,0);
    const Node *n = cg_node(l->graph,v.lanes[0]);
    int whole = n->op == OP_UNIFORM && (v.type->base == BASE_ARRAY || v.type->rows);
    for (uint32_t k = 0; k < v.type->lanes && whole; ++k)
        whole = v.lanes[k].node == v.lanes[0].node && v.lanes[k].lane == v.lanes[0].lane+k && !v.lanes[k].negative && !v.lanes[k].absolute;
    if (whole && is_numeric(first.type)) {
        Value out = lower_new(l,first.type);
        for (uint32_t row = 0; row < first.type->lanes; row += columns(first.type)) {
            Request r = {OP_INDEXED,(Base)first.type->base,columns(first.type),1,0,n->value,first.type->lanes,{{{{0,0,0,0,0,0}}}},e->at};
            r.in[0].lane[0] = i.lanes[0];
            Operand value = lower_emit(l,&r);
            /* The lane counts from the first element, as for OP_UNIFORM. */
            l->graph->nodes.items[value.lane[0].node].detail = 0;
            l->graph->nodes.items[value.lane[0].node].offset = v.lanes[0].lane+row;
            memcpy(out.lanes+row,value.lane,columns(first.type)*sizeof(Lane));
        }
        return out;
    }
    Value out = lower_element(l,v,count-1);
    for (uint32_t k = count-1; k-- > 0;) out = choose(l,i.lanes[0],k,lower_element(l,v,k),out,e->at);
    return out;
}

/* (S)0 sets every component. */
static Value fill(Lower *l, Value v, const Type *type, const Token *at) {
    if (is_numeric(type)) return lower_convert(l,v,type,at);
    Value out = lower_new(l,type);
    unsigned n = type->base == BASE_STRUCT ? type->record->fields.count : type->base == BASE_ARRAY ? type->count : 0;
    if (!n) cg_fail(l->cg,at,"cannot convert between these types");
    for (unsigned i = 0; i < n; ++i) {
        const Type *part = type->base == BASE_STRUCT ? type->record->fields.items[i].type : type->element;
        uint32_t offset = type->base == BASE_STRUCT ? type->record->fields.items[i].offset : i*part->lanes;
        memcpy(out.lanes+offset,fill(l,v,part,at).lanes,part->lanes*sizeof(Lane));
    }
    return out;
}

static Value number(Lower *l, const Expr *e) {
    return lower_number(l,(Base)e->base,e->bits,e->op != 0);
}

static Value step(Lower *l, const Expr *e, int after) {
    Place p = place(l,e->a);
    Value old = read_place(l,&p), one = lower_number(l,BASE_INT,1,1);
    Value changed = lower_binary(l,e->op == P2('+','+') ? P1('+') : P1('-'),old,one,e->at);
    assign(l,&p,changed,e->at);
    return after ? lower_convert(l,changed,p.type,e->at) : old;
}

static Value unary(Lower *l, const Expr *e) {
    if (e->op == P2('+','+') || e->op == P2('-','-')) return step(l,e,1);
    Value v = expression(l,e->a);
    if (!is_numeric(v.type)) cg_fail(l->cg,e->at,"the operator needs a numeric operand");
    if (e->op == P1('+')) return v;
    if (e->op == P1('-')) {
        Value out = lower_new(l,v.type);
        memcpy(out.lanes,v.lanes,v.type->lanes*sizeof(Lane));
        out.literal = v.literal;
        negate(l,out);
        return out;
    }
    if (e->op == P1('~')) {
        if (!is_integer(v.type->base) || v.type->base == BASE_BOOL) cg_fail(l->cg,e->at,"the operator needs an integer");
        return lower_binary(l,P1('^'),v,lower_number(l,(Base)v.type->base,UINT32_MAX,0),e->at);
    }
    const Type *t = cg_type(l->cg,BASE_BOOL,v.type->rows,v.type->columns);
    Value args[2] = {lower_convert(l,v,t,e->at),lower_number(l,BASE_BOOL,1,0)};
    return lower_each(l,OP_XOR,t,args,2,0,e->at);
}

static int is_equal_lane(const Lower *l, Lane a, Lane b) {
    uint32_t x, y;
    if (cg_same(a,b)) return 1;
    const Node *m = cg_node(l->graph,a), *n = cg_node(l->graph,b);
    if (a.lane == b.lane && a.negative == b.negative && a.absolute == b.absolute && m->op == n->op && m->base == n->base && m->count == n->count &&
        m->value == n->value && m->detail == n->detail && (m->op == OP_CONVERT || m->op == OP_TEXTURE)) { /* two lookups of the same texel */
        unsigned same = 1;
        for (unsigned k = 0; k < m->count; ++k) for (unsigned i = 0; i < 4; ++i) {
            if (m->op == OP_CONVERT && i != a.lane) continue;
            same = same && is_equal_lane(l,m->in[k].lane[i],n->in[k].lane[i]);
        }
        if (same) return 1;
    }
    return lower_is_constant(l,a,&x) && lower_is_constant(l,b,&y) && x == y;
}
static Value select(Lower *l, const Expr *e) {
    Value condition = expression(l,e->a);
    if (!is_numeric(condition.type) || condition.type->rows) cg_fail(l->cg,e->a->at,"the condition must be a boolean");
    condition = rebase(l,condition,BASE_BOOL,e->a->at);
    uint32_t known;
    int parts = is_scalar(condition.type) && !lower_is_constant(l,condition.lanes[0],&known);
    uint8_t chosen = l->chosen;
    if (parts && chosen < 2) l->chosen = cg_is_steady(l->graph,condition.lanes[0],16) ? 1 : 2;
    uint16_t outer = parts ? enter_arm(l) : l->arm;
    Value a = expression(l,e->b);
    l->arm = outer;
    if (parts) enter_arm(l);
    Value b = expression(l,e->c);
    l->arm = outer;
    l->chosen = chosen;
    if (!is_numeric(a.type) || !is_numeric(b.type)) cg_fail(l->cg,e->at,"these values cannot be selected");
    const Type *t;
    if (is_scalar(condition.type)) t = lower_common(l,&a,&b,e->at);
    else {
        /* The condition gives the size, and a literal spread over it has a type. */
        Value x = a, y = b;
        x.literal = y.literal = 0;
        t = cg_type(l->cg,(Base)common_base(&x,&y),0,condition.type->columns);
    }
    Value args[3] = {condition,lower_convert(l,a,t,e->at),lower_convert(l,b,t,e->at)};
    unsigned equal = 0, count = t->lanes;
    while (equal < count && is_equal_lane(l,args[1].lanes[equal],args[2].lanes[equal])) ++equal;
    if (equal == count) return args[1];
    return lower_each(l,OP_SELECT,t,args,3,0,e->at);
}

static Value expression(Lower *l, const Expr *e) {
    l->at = e->at;
    switch (e->kind) {
    case EXPR_NUMBER: return number(l,e);
    case EXPR_BOOL: return lower_number(l,BASE_BOOL,e->bits,0);
    case EXPR_NAME: note_load(l,e->variable); return load(l,e->variable);
    case EXPR_MEMBER: {
        Value v = expression(l,e->a);
        uint8_t lanes[4];
        unsigned count;
        uint32_t offset;
        const Type *t = member(l,e,v.type,lanes,&count,&offset);
        if (!count) return (Value){t,v.lanes+offset,0};
        Value out = lower_new(l,t);
        int whole = is_whole(l,v);
        out.literal = v.literal;
        for (unsigned i = 0; i < count; ++i) {
            const Node *of = cg_node(l->graph,v.lanes[lanes[i]]);
            Lane texel = v.lanes[lanes[i]];
            if (of->op == OP_CONVERT) texel = of->in[0].lane[texel.lane];
            if (cg_node(l->graph,texel)->op == OP_TEXTURE && count == 1 && e->a->kind == EXPR_NAME) *PUSH(l->cg,l->graph->picks) = texel;
            if (cg_node(l->graph,texel)->op == OP_TEXTURE && count == 1 && e->a->kind != EXPR_NAME) *PUSH(l->cg,l->graph->singles) = texel;
            if (of->op == OP_INPUT || of->op == OP_UNIFORM) *PUSH(l->cg,l->graph->looks) = (Look){l->graph->nodes.count,l->block,v.lanes[lanes[i]]};
            out.lanes[i] = v.lanes[lanes[i]];
            out.lanes[i].selected = count > 1 && columns(v.type) > 1;
            out.lanes[i].torn |= !whole;
        }
        uint32_t bits[4];
        unsigned settled = 0;
        while (settled < count && is_settled(l,out.lanes[settled],bits+settled,8)) ++settled;
        if (settled == count) for (unsigned i = 0; i < count; ++i) if (cg_node(l->graph,out.lanes[i])->op != OP_CONSTANT) out.lanes[i] = constant(l,cg_node(l->graph,out.lanes[i])->base,bits[i]);
        return out;
    }
    case EXPR_INDEX: return indexed(l,e);
    case EXPR_CALL: return call(l,e);
    case EXPR_CONSTRUCT: return construct(l,e);
    case EXPR_CAST: {
        Value v = expression(l,e->a);
        v = e->type->base == BASE_STRUCT && is_scalar(v.type) ? fill(l,v,e->type,e->at) : lower_convert(l,v,e->type,e->at);
        v.literal = 0;
        return v;
    }
    case EXPR_UNARY: return unary(l,e);
    case EXPR_POSTFIX: return step(l,e,0);
    case EXPR_BINARY: {
        Value a = expression(l,e->a);
        uint32_t begun = l->graph->nodes.count;
        Value b = expression(l,e->b);
        l->begun = begun;
        a = lower_binary(l,e->op,a,b,e->at);
        l->begun = 0;
        return a;
    }
    case EXPR_ASSIGN: {
        Value v = expression(l,e->b);
        Place p = place(l,e->a);
        if (e->op) v = lower_binary(l,e->op,read_place(l,&p),v,e->at);
        v = lower_convert(l,v,p.type,e->at);
        assign(l,&p,v,e->at);
        return v;
    }
    case EXPR_SELECT: return select(l,e);
    case EXPR_COMMA:
        expression(l,e->a);
        return expression(l,e->b);
    default: cg_fail(l->cg,e->at,"a list is only allowed as an initializer");
    }
}

/* Statements -------------------------------------------------------------- */

static Lane truth(Lower *l, const Expr *e) {
    Value v = expression(l,e);
    if (!is_numeric(v.type) || v.type->lanes != 1) cg_fail(l->cg,e->at,"the condition must be a scalar");
    return rebase(l,v,BASE_BOOL,e->at).lanes[0];
}

static uint16_t *lazy(Lower *l, uint16_t *block) {
    if (*block == NO_BLOCK) *block = new_block(l);
    return block;
}

static void declare(Lower *l, Variable *v) {
    for (; v; v = v->next) {
        if (v->flags & IS_UNIFORM) cg_fail(l->cg,v->at,"a local variable cannot be uniform");
        Value value = v->init ? initializer(l,v->init,v->type) : (Value){v->type,NULL,0};
        create(l,v);
        if (v->init) note_copy(l,&value);
        if (v->init) store(l,v,NULL,v->type->lanes,value.lanes);
        else if (v->type->lanes) store(l,v,NULL,v->type->lanes,unset(l,v->type).lanes);
    }
}

/* One pass through the body of a loop up to its next test. */
static void iterate(Lower *l, const Stmt *s, Target *t) {
    t->repeat = NO_BLOCK;
    statement(l,s->body);
    if (t->repeat != NO_BLOCK) {
        jump(l,t->repeat);
        enter(l,t->repeat);
    }
    if (s->step && l->block != NO_BLOCK) expression(l,s->step);
}

static void loop(Lower *l, const Stmt *s) {
    Target target = {NO_BLOCK,NO_BLOCK,l->target};
    l->target = &target;
    if (s->init) statement(l,s->init);
    int tested = s->kind == STMT_DO;
    for (unsigned n = 0; l->block != NO_BLOCK; ++n) {
        uint32_t bits = 1;
        Lane condition = {0,0,0,0,0,0};
        if (n > MAX_UNROLL) cg_fail(l->cg,s->at,"the loop does not end");
        if (!tested && s->condition) {
            uint32_t before = l->graph->nodes.count;
            uint16_t header = NO_BLOCK;
            condition = truth(l,s->condition);
            if (!lower_is_constant(l,condition,&bits)) {
                /* The number of passes is not known. Test again inside a real loop. */
                (void)before;
                header = new_block(l);
                jump(l,header);
                l->block = header;
                condition = truth(l,s->condition);
                uint16_t body = new_block(l);
                branch(l,condition,body,*lazy(l,&target.leave));
                seal(l,body);
                l->block = body;
                iterate(l,s,&target);
                jump(l,header);
                seal(l,header);
                break;
            }
        }
        if (!bits) break;
        tested = 0;
        iterate(l,s,&target);
    }
    if (target.leave != NO_BLOCK) {
        jump(l,target.leave);
        enter(l,target.leave);
    }
    l->target = target.outer;
}

static void conditional(Lower *l, const Stmt *s) {
    uint32_t bits;
    Lane condition = truth(l,s->condition);
    if (lower_is_constant(l,condition,&bits)) {
        if (bits) statement(l,s->body);
        else if (s->otherwise) statement(l,s->otherwise);
        return;
    }
    const Stmt *body = s->body;
    while (body && body->kind == STMT_BLOCK && body->body && !body->body->next) body = body->body;
    if (body && body->kind == STMT_DISCARD && !body->condition && l->cg->fragment) { /* needs no blocks */
        Request r = {OP_KILL,BASE_VOID,0,1,0,0,0,{{{{0,0,0,0,0,0}}}},s->at};
        r.in[0].lane[0] = condition;
        lower_emit(l,&r);
        if (s->otherwise) statement(l,s->otherwise);
        return;
    }
    uint16_t yes = new_block(l), no = s->otherwise ? new_block(l) : NO_BLOCK, join = new_block(l);
    branch(l,condition,yes,s->otherwise ? no : join);
    seal(l,yes);
    l->block = yes;
    uint16_t outer = enter_arm(l);
    statement(l,s->body);
    int leaves = l->block == NO_BLOCK;
    l->arm = outer;
    jump(l,join);
    if (s->otherwise) {
        seal(l,no);
        l->block = no;
        enter_arm(l);
        statement(l,s->otherwise);
        l->arm = outer;
        jump(l,join);
    }
    enter(l,join);
    if (leaves && !s->otherwise) enter_arm(l); /* what follows is the other part */
}

static void statement(Lower *l, const Stmt *s) {
    uint32_t outer = l->statement;
    if (l->block == NO_BLOCK) return;
    l->at = s->at;
    l->statement = ++l->statements;
    switch (s->kind) {
    case STMT_EMPTY: break;
    case STMT_EXPRESSION: expression(l,s->condition); break;
    case STMT_DECLARE: declare(l,s->variables); break;
    case STMT_BLOCK: for (const Stmt *x = s->body; x; x = x->next) statement(l,x); break;
    case STMT_IF: conditional(l,s); break;
    case STMT_FOR:
    case STMT_DO: loop(l,s); break;
    case STMT_RETURN:
        if (s->condition) {
            if (!l->result) cg_fail(l->cg,s->at,"a void function returns a value");
            Value v = lower_convert(l,expression(l,s->condition),l->result->type,s->at);
            store(l,l->result,NULL,l->result->type->lanes,v.lanes);
        } else if (l->result) cg_fail(l->cg,s->at,"the function needs a return value");
        jump(l,*lazy(l,&l->finish));
        break;
    case STMT_BREAK:
    case STMT_CONTINUE:
        if (!l->target) cg_fail(l->cg,s->at,"break and continue need a loop");
        jump(l,*lazy(l,s->kind == STMT_BREAK ? &l->target->leave : &l->target->repeat));
        break;
    case STMT_DISCARD: {
        if (!l->cg->fragment) cg_fail(l->cg,s->at,"discard needs a fragment program");
        Request r = {OP_KILL,BASE_VOID,0,1,0,0,0,{{{{0,0,0,0,0,0}}}},s->at};
        r.in[0].lane[0] = s->condition ? truth(l,s->condition) : constant(l,BASE_BOOL,1);
        lower_emit(l,&r);
        break;
    }
    default: cg_fail(l->cg,s->at,"unsupported statement");
    }
    l->statement = outer;
}

/* Program interface ------------------------------------------------------- */

typedef void (*Visit)(Lower *l, const Type *t, Name *name, Name *semantic, const Token *at, Lane *lanes, uint32_t *written);

static Name *dotted(Lower *l, const Name *a, const char *separator, const Name *b) {
    size_t n = strlen(separator);
    char *text = cg_alloc(l->cg,a->length+n+b->length);
    memcpy(text,a->text,a->length);
    memcpy(text+a->length,separator,n);
    memcpy(text+a->length+n,b->text,b->length);
    return cg_name(l->cg,text,a->length+n+b->length);
}

/* Calls visit for every scalar and vector inside a varying. */
static void each_leaf(Lower *l, const Type *t, Name *name, Name *semantic, const Token *at, Lane *lanes, uint32_t *written, Visit visit) {
    if (t->base == BASE_STRUCT) {
        for (uint32_t i = 0; i < t->record->fields.count; ++i) {
            const Variable *f = t->record->fields.items+i;
            each_leaf(l,f->type,name ? dotted(l,name,".",f->name) : f->name,f->semantic,f->at,lanes+f->offset,written ? written+f->offset : NULL,visit);
        }
    } else if (is_numeric(t) && !t->rows) visit(l,t,name,semantic,at,lanes,written);
    else cg_fail(l->cg,at,"unsupported type for a varying");
}

static void add_input(Lower *l, const Type *t, Name *name, Name *semantic, const Token *at, Lane *lanes, uint32_t *written) {
    (void)written;
    Request r = {OP_INPUT,(Base)t->base,columns(t),0,0,l->graph->inputs.count,0,{{{{0,0,0,0,0,0}}}},at};
    *PUSH(l->cg,l->graph->inputs) = (Interface){name,semantic,t,at,l->flags};
    Operand v = lower_emit(l,&r);
    memcpy(lanes,v.lane,columns(t)*sizeof(Lane));
}

static void add_output(Lower *l, const Type *t, Name *name, Name *semantic, const Token *at, Lane *lanes, uint32_t *written) {
    (void)written;
    if (!semantic) cg_fail(l->cg,at,"an output needs a semantic");
    Output *o = PUSH(l->cg,l->graph->outputs);
    o->io = (Interface){name,semantic,t,at,l->flags};
    o->assigned = l->output->assigned;
    memcpy(o->value.lane,lanes,columns(t)*sizeof(Lane));
}

static void add_uniform(Lower *l, Variable *v) {
    uint16_t node = (uint16_t)l->graph->nodes.count;
    Request r = {OP_UNIFORM,(Base)v->type->base,0,0,0,l->graph->uniforms.count,0,{{{{0,0,0,0,0,0}}}},v->at};
    if (v->type->lanes > LANE_LIMIT) cg_fail(l->cg,v->at,"the uniform is too large");
    lower_emit(l,&r);
    *PUSH(l->cg,l->graph->uniforms) = (Uniform){v,v->name,v->type,{0}};
    Lane *lanes = cg_alloc(l->cg,(v->type->lanes ? v->type->lanes : 1)*sizeof *lanes);
    for (uint32_t i = 0; i < v->type->lanes; ++i) lanes[i] = (Lane){node,(uint16_t)i,0,0,0,0};
    create(l,v);
    store(l,v,NULL,v->type->lanes,lanes);
}

/* A phi lane that merges one value, apart from itself, is that value. */
static int trivial(const Graph *g, uint16_t node, unsigned lane, Lane *value) {
    const Node *n = g->nodes.items+node;
    int found = 0;
    for (unsigned i = 0; i < n->count; ++i) {
        Lane x = n->in[i].lane[lane];
        if (x.node == node && x.lane == lane && !x.negative && !x.absolute) continue;
        if (found && !cg_same(x,*value)) return 0;
        *value = x;
        found = 1;
    }
    return found;
}

static unsigned count_returns(const Stmt *s) {
    unsigned n = 0;
    for (; s; s = s->next) n += (s->kind == STMT_RETURN)+count_returns(s->init)+count_returns(s->body)+count_returns(s->otherwise);
    return n;
}
/* A variable keeps its lanes together when a statement changes some of them. */
static int is_same_variable(const Graph *g, uint16_t node) {
    Lane value;
    for (unsigned l = 0; l < g->nodes.items[node].width; ++l) if (!trivial(g,node,l,&value)) return 0;
    return 1;
}
static Lane replace(const Graph *g, Lane x) {
    Lane value;
    for (unsigned n = 0; n < 1000 && cg_node(g,x)->op == OP_PHI && is_same_variable(g,(uint16_t)x.node) && trivial(g,(uint16_t)x.node,x.lane,&value); ++n) {
        if (x.absolute) { value.absolute = 1; value.negative = 0; }
        value.negative ^= x.negative;
        value.selected = x.selected;
        value.torn = x.torn;
        x = value;
    }
    return x;
}

static void remove_trivial_phis(Graph *g) {
    for (int changed = 1; changed;) {
        changed = 0;
        for (uint32_t i = 0; i < g->nodes.count; ++i) {
            Node *n = g->nodes.items+i;
            for (unsigned k = 0; k < n->count; ++k) for (unsigned j = 0; j < 4; ++j) {
                Lane x = replace(g,n->in[k].lane[j]);
                if (cg_same(x,n->in[k].lane[j])) continue;
                n->in[k].lane[j] = x;
                changed = 1;
            }
        }
    }
    for (uint32_t i = 0; i < g->outputs.count; ++i) for (unsigned j = 0; j < 4; ++j) g->outputs.items[i].value.lane[j] = replace(g,g->outputs.items[i].value.lane[j]);
    for (uint32_t i = 0; i < g->blocks.count; ++i) g->blocks.items[i].condition = replace(g,g->blocks.items[i].condition);
}

/* Whether all readers of a converted vector take it whole or one lane of it for all of theirs. */
static int stays_whole(const Graph *g, const Joined *r) {
    int read = 0;
    for (uint32_t i = 0; i < g->nodes.count; ++i) {
        const Node *n = g->nodes.items+i;
        for (unsigned k = 0; k < n->count; ++k) {
            const Lane *in = n->in[k].lane;
            unsigned width = n->op == OP_DOT ? n->value : n->op == OP_TEXTURE ? n->stride : n->width, same = 1, whole = width == r->count, any = 0;
            for (unsigned l = 0; l < width && l < 4; ++l) {
                any |= in[l].node == r->node;
                same = same && cg_same(in[l],*in);
                whole = whole && in[l].node == r->node && in[l].lane == l;
                for (unsigned m = 0; m < r->count; ++m) if (r->lane[m].node && i != r->node && in[l].node == r->lane[m].node && in[l].lane == r->lane[m].lane) return 0; /* a lane has other readers */
            }
            if (!any) continue;
            if (n->op == OP_PHI || n->op == OP_CONVERT || n->op == OP_TEXTURE || width < 2 || !(whole || same)) return 0;
            read = 1;
        }
    }
    for (uint32_t i = 0; i < g->outputs.count; ++i) for (unsigned l = 0; l < 4; ++l) {
        Lane x = g->outputs.items[i].value.lane[l];
        if (x.node == r->node) return 0;
        for (unsigned m = 0; m < r->count; ++m) if (r->lane[m].node && x.node == r->lane[m].node && x.lane == r->lane[m].lane) return 0;
    }
    for (uint32_t i = 0; i < g->rows.count; ++i) for (unsigned l = 0; l < g->rows.items[i].count && g->rows.items+i != r; ++l)
        for (unsigned m = 0; m < r->count; ++m) if (r->lane[m].node && cg_same(g->rows.items[i].lane[l],r->lane[m])) return 0;
    return read;
}
static Lane lane_of_row(const Joined *r, Lane x) {
    Lane y = r->lane[x.lane];
    y.negative = x.negative;
    y.absolute = x.absolute;
    y.selected = x.selected;
    y.torn = x.torn;
    return y;
}
/* A vector of halves that is read in parts is converted in parts. */
static void settle_rows(Graph *g) {
    for (uint32_t i = g->rows.count; i-- > 0;) {
        const Joined *r = g->rows.items+i;
        if (stays_whole(g,r)) continue;
        if (!r->lane->node) { g->nodes.items[r->node].detail = 2; continue; }
        for (uint32_t k = 0; k < g->nodes.count; ++k) {
            Node *n = g->nodes.items+k;
            for (unsigned m = 0; m < n->count; ++m) for (unsigned l = 0; l < 4; ++l) if (n->in[m].lane[l].node == r->node) n->in[m].lane[l] = lane_of_row(r,n->in[m].lane[l]);
        }
        for (uint32_t k = 0; k < g->outputs.count; ++k) for (unsigned l = 0; l < 4; ++l) if (g->outputs.items[k].value.lane[l].node == r->node) g->outputs.items[k].value.lane[l] = lane_of_row(r,g->outputs.items[k].value.lane[l]);
        for (uint32_t k = 0; k < g->blocks.count; ++k) if (g->blocks.items[k].condition.node == r->node) g->blocks.items[k].condition = lane_of_row(r,g->blocks.items[k].condition);
    }
}
void cg_lower(Cg *cg, Graph *graph, const char *entry) {
    Lower state = {0}, *l = &state;
    l->cg = cg;
    l->graph = graph;
    l->finish = graph->finish = NO_BLOCK;
    Function *f = cg_name(cg,entry,strlen(entry))->functions;
    if (!f || !f->body) cg_fail(cg,NULL,"the entry function is missing");
    if (f->next) cg_fail(cg,f->next->at,"the entry function is overloaded");
    l->block = new_block(l);
    seal(l,l->block);
    int halves = 0;
    constant(l,BASE_FLOAT,0); /* node 0, which unused lanes name */
    for (Variable *v = cg->syntax.globals; v; v = v->next) {
        if (v->flags & IS_STATIC) { /* others are uniforms, even constant ones */
            Value value = v->init ? initializer(l,v->init,v->type) : zero(l,v->type);
            create(l,v);
            store(l,v,NULL,v->type->lanes,value.lanes);
        } else add_uniform(l,v);
    }
    for (Variable *p = f->parameters; p; p = p->next) {
        if (p->flags & IS_UNIFORM || is_sampler(p->type->base)) add_uniform(l,p);
        else {
            create(l,p);
            Value v = unset(l,p->type);
            l->flags = p->flags;
            if (!(p->flags & IS_OUT) || p->flags & IS_IN) each_leaf(l,p->type,p->name,p->semantic,p->at,v.lanes,NULL,add_input);
            store(l,p,NULL,p->type->lanes,v.lanes);
        }
    }
    if (f->result->base != BASE_VOID) {
        l->result = NEW(cg,Variable);
        l->result->type = f->result;
        if (cg->fragment && f->result->base == BASE_FLOAT && count_returns(f->body) > 1) { /* each of them writes the color */
            l->result->type = cg_type(cg,BASE_HALF,f->result->rows,f->result->columns);
            halves = 1;
        }
        create(l,l->result);
    }
    f->busy = 1;
    statement(l,f->body);
    if (l->finish != NO_BLOCK) {
        uint16_t finish = l->finish;
        jump(l,finish);
        enter(l,finish);
        if (halves) graph->finish = finish;
    }
    if (l->block == NO_BLOCK) cg_fail(cg,f->at,"the program does not reach its end");
    l->output = l->result;
    l->flags = 0;
    if (l->result) each_leaf(l,f->result,f->result->base == BASE_STRUCT ? NULL : f->name,f->semantic,f->at,load(l,l->result).lanes,NULL,add_output);
    for (Variable *p = f->parameters; p; p = p->next)
        if (p->flags & IS_OUT && !(p->flags & IS_UNIFORM)) { l->output = p; l->flags = p->flags; each_leaf(l,p->type,p->name,p->semantic,p->at,load(l,p).lanes,NULL,add_output); }
    remove_trivial_phis(graph);
    if (cg->fragment) settle_rows(graph);
    for (uint32_t i = 0; i < l->arms.count; ++i) *PUSH(cg,graph->arms) = l->arms.items[i];
}
