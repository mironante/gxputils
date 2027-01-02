#include "lower.h"
#include <string.h>

/* The standard library as expressions over a few primitive operations. */

typedef struct {
    Lower *l;
    const Token *at;
} Site;

static Value number(const Site *s, const Type *t, double v) {
    union { float f; uint32_t bits; } x;
    x.f = (float)v;
    return lower_number(s->l,(Base)t->base,x.bits,0);
}

static Value one(const Site *s, Op op, Value a) { return lower_each(s->l,op,a.type,&a,1,0,s->at); }
static Value two(const Site *s, Op op, Value a, Value b) {
    Value args[2] = {a,b};
    return lower_each(s->l,op,a.type->lanes >= b.type->lanes ? a.type : b.type,args,2,0,s->at);
}
static Value add(const Site *s, Value a, Value b) { return two(s,OP_ADD,a,b); }
static Value mul(const Site *s, Value a, Value b) { return two(s,OP_MULTIPLY,a,b); }

static Value flags(const Site *s, Value a, int absolute, int negative) {
    Value v = lower_new(s->l,a.type);
    for (uint32_t i = 0; i < a.type->lanes; ++i) {
        Lane x = a.lanes[i];
        uint32_t bits;
        if (absolute) { x.absolute = 1; x.negative = 0; }
        x.negative ^= (unsigned)negative;
        if (lower_is_constant(s->l,x,&bits)) x = lower_number(s->l,(Base)a.type->base,bits,0).lanes[0];
        v.lanes[i] = x;
    }
    return v;
}
static Value neg(const Site *s, Value a) { return flags(s,a,0,1); }
static Value absolute(const Site *s, Value a) { return flags(s,a,1,0); }
static Value sub(const Site *s, Value a, Value b) { return add(s,a,neg(s,b)); }

static Value dot(const Site *s, Value a, Value b) {
    const Type *t = cg_type(s->l->cg,(Base)a.type->base,0,0);
    Request r = {OP_DOT,(Base)t->base,1,2,0,a.type->lanes,0,{{{{0,0,0,0,0,0}}}},s->at};
    if (a.type->lanes == 1) return mul(s,a,b);
    memcpy(r.in[0].lane,a.lanes,a.type->lanes*sizeof(Lane));
    memcpy(r.in[1].lane,b.lanes,a.type->lanes*sizeof(Lane));
    Value v = lower_new(s->l,t);
    Operand sum = lower_emit(s->l,&r);
    v.lanes[0] = sum.lane[0];
    return v;
}

static Value less(const Site *s, Value a, Value b, Relation relation) {
    Value args[2] = {a,b};
    const Type *t = a.type->lanes >= b.type->lanes ? a.type : b.type;
    return lower_each(s->l,OP_COMPARE,cg_type(s->l->cg,BASE_BOOL,t->rows,t->columns),args,2,(uint8_t)relation,s->at);
}
static Value select(const Site *s, Value condition, Value yes, Value no) {
    Value args[3] = {condition,yes,no};
    const Type *t = yes.type->lanes >= no.type->lanes ? yes.type : no.type;
    if (condition.type->lanes > t->lanes) t = cg_type(s->l->cg,(Base)t->base,condition.type->rows,condition.type->columns);
    return lower_each(s->l,OP_SELECT,t,args,3,0,s->at);
}

static Value saturate(const Site *s, Value x) {
    return two(s,OP_MAX,number(s,x.type,0),two(s,OP_MIN,number(s,x.type,1),x));
}
static Value reciprocal(const Site *s, Value x) { return one(s,OP_RECIPROCAL,x); }
static Value root(const Site *s, Value x) { return one(s,OP_ROOT,x); }
static Value floor_of(const Site *s, Value x) { return one(s,OP_FLOOR,x); }
/* Its factor is numbered behind all other values. */
static Value normalize(const Site *s, Value x) {
    int late = s->l->late;
    s->l->late = 2;
    Value factor = one(s,OP_INVERSE_ROOT,dot(s,x,x));
    s->l->late = late;
    return mul(s,x,factor);
}
static Value power(const Site *s, Value x, Value y) {
    unsigned n = y.type->lanes;
    uint32_t bits = 0, first = 0;
    int equal = 1;
    for (unsigned l = 0; l < n && equal; ++l) {
        equal = lower_is_constant(s->l,y.lanes[l],&bits) && (!l || bits == first);
        first = bits;
    }
    if (equal && (first == 0x40000000u || first == 0x40400000u)) { /* a square, or a cube with the sign that the logarithm loses */
        Value square = mul(s,x,x);
        return first == 0x40000000u ? square : mul(s,square,absolute(s,x));
    }
    return one(s,OP_EXP2,mul(s,one(s,OP_LOG2,absolute(s,x)),y));
}

/* mul: vectors are rows on the left and columns on the right. */
static Value product(const Site *s, Value a, Value b) {
    Lower *l = s->l;
    const Type *x = a.type, *y = b.type;
    Base base = (Base)x->base;
    unsigned rows = x->rows ? x->rows : 1, inner = x->columns ? x->columns : 1, across = y->rows ? y->columns : 1;
    const Type *t = !x->rows ? cg_type(l->cg,base,0,across) : !y->rows ? cg_type(l->cg,base,0,rows) : cg_type(l->cg,base,rows,across);
    Value out = lower_new(l,t);
    if (!y->rows) {
        for (unsigned r = 0; r < rows; ++r) out.lanes[r] = dot(s,lower_element(l,a,r),b).lanes[0];
        return out;
    }
    for (unsigned r = 0; r < rows; ++r) {
        Value sum = {0};
        if (x->rows) {
            for (unsigned c = 0; c < across; ++c) {
                Value column = lower_new(l,cg_type(l->cg,base,0,inner));
                for (unsigned k = 0; k < inner; ++k) column.lanes[k] = b.lanes[k*across+c];
                out.lanes[r*across+c] = dot(s,lower_element(l,a,r),column).lanes[0];
            }
            continue;
        }
        for (unsigned k = 0; k < inner; ++k) {
            Value scale = {cg_type(l->cg,base,0,0),a.lanes+r*inner+k,0};
            Value part = mul(s,lower_element(l,b,k),scale);
            sum = k ? add(s,sum,part) : part;
        }
        memcpy(out.lanes+r*across,sum.lanes,across*sizeof(Lane));
    }
    return out;
}

static Value transpose(const Site *s, Value a) {
    const Type *t = a.type;
    Value v = lower_new(s->l,cg_type(s->l->cg,(Base)t->base,t->columns,t->rows));
    for (unsigned r = 0; r < t->rows; ++r) for (unsigned c = 0; c < t->columns; ++c) v.lanes[c*t->rows+r] = a.lanes[r*t->columns+c];
    return v;
}

static Value any_all(const Site *s, Value x, Op op) {
    Value v = {cg_type(s->l->cg,BASE_BOOL,0,0),x.lanes,0};
    for (uint32_t i = 1; i < x.type->lanes; ++i) v = two(s,op,v,(Value){v.type,x.lanes+i,0});
    return v;
}

/* The parameters of the library functions. Every function exists for floats and for halves. */
typedef enum {
    SHAPE_FREE,      /* chosen by the function itself */
    SHAPE_SAME,      /* vectors of one size */
    SHAPE_BLEND,     /* the same, or with a scalar as the last one */
    SHAPE_THREE,     /* vectors of three components */
    SHAPE_REFRACT,   /* the same and a scalar */
    SHAPE_TRUTH,     /* a vector of truth values */
    SHAPE_TRANSPOSE, /* a matrix of floats */
    SHAPE_PRODUCT    /* a matrix and a vector, a vector and a matrix, or two matrices */
} Shape;

enum { SIGNATURES = 1<<9 };
/* The parameters of an overload. Returns 0 when there is none with this number. */
static int signature(Cg *cg, Shape shape, unsigned id, const Type **p) {
    Base base = id & 1 ? BASE_FLOAT : BASE_HALF;
    unsigned rows = (id>>1 & 3)+1, columns = (id>>3 & 3)+1, inner = (id>>5 & 3)+1, form = id>>7;
    const Type *scalar = cg_type(cg,base,0,0);
    if (shape != SHAPE_PRODUCT && (inner > 1 || form > (unsigned)(shape == SHAPE_BLEND) || (shape != SHAPE_TRANSPOSE && columns > 1))) return 0;
    if ((shape == SHAPE_TRUTH || shape == SHAPE_TRANSPOSE) && base != BASE_FLOAT) return 0;
    if ((shape == SHAPE_THREE || shape == SHAPE_REFRACT) && rows != 3) return 0;
    p[0] = p[1] = p[2] = cg_type(cg,shape == SHAPE_TRUTH ? BASE_BOOL : base,0,rows);
    switch (shape) {
    case SHAPE_BLEND: if (form) { p[2] = scalar; return rows > 1; } break;
    case SHAPE_REFRACT: p[2] = scalar; break;
    case SHAPE_TRANSPOSE: p[0] = cg_type(cg,base,rows,columns); break;
    case SHAPE_PRODUCT:
        if (form > 2 || (form < 2 && inner > 1)) return 0;
        p[0] = form == 1 ? p[0] : cg_type(cg,base,rows,form ? inner : columns);
        p[1] = form ? cg_type(cg,base,form == 1 ? rows : inner,columns) : cg_type(cg,base,0,columns);
        break;
    default: break;
    }
    return 1;
}

/* Converts the arguments to the parameters of the overload that fits them. */
static void resolve(const Site *s, Shape shape, Value *a, unsigned count) {
    Cg *cg = s->l->cg;
    const Type *p[3];
    Overload o;
    overload_start(&o,a,count);
    for (unsigned id = 0; id < SIGNATURES; ++id) if (signature(cg,shape,id,p)) overload_offer(s->l,&o,p,id);
    signature(cg,shape,overload_finish(s->l,&o,s->at),p);
    for (unsigned i = 0; i < count; ++i) a[i] = lower_convert(s->l,a[i],p[i],s->at);
}

static Value texture(const Site *s, const Expr *call, Value *a, unsigned count, Lookup lookup, Base sampler, Base base) {
    Lower *l = s->l;
    if (count < 2 || a[0].type->base != sampler) cg_fail(l->cg,s->at,"the lookup needs a matching sampler");
    unsigned need = sampler == BASE_SAMPLERCUBE ? 3 : sampler == BASE_SAMPLER2D ? 2 : 1, given = a[1].type->lanes;
    int packed = lookup != TEXTURE_PLAIN && lookup != TEXTURE_GRADIENT;
    if (packed && given < need+1) cg_fail(l->cg,s->at,"the coordinate has too few components");
    if (given < need) cg_fail(l->cg,s->at,"the coordinate has too few components");
    const Node *n = cg_node(l->graph,a[0].lanes[0]);
    for (uint32_t i = 0; i < l->graph->blocks.count && n->op == OP_PHI && n->count; ++i) n = cg_node(l->graph,n->in[0].lane[0]); /* nothing changes a sampler */
    if (n->op != OP_UNIFORM) cg_fail(l->cg,s->at,"the sampler is not a parameter");
    int shadow = sampler == BASE_SAMPLER2D && ((lookup == TEXTURE_PLAIN && given == 3) || (lookup == TEXTURE_PROJECTED && given == 4)); /* the last lane is compared with the texels */
    const Type *t = call->type ? call->type : shadow ? cg_type(l->cg,BASE_FLOAT,0,0) : cg_type(l->cg,l->cg->fragment ? base : BASE_FLOAT,0,4);
    Value uv = lower_convert(l,a[1],cg_type(l->cg,BASE_FLOAT,0,given),s->at);
    if (shadow) {
        if (t->base != BASE_FLOAT || t->lanes != 1) cg_fail(l->cg,s->at,"the result of a shadow lookup is a float");
        if (given == 4) { /* all of them are divided first */
            Value first = lower_new(l,cg_type(l->cg,BASE_FLOAT,0,3)), last = lower_new(l,cg_type(l->cg,BASE_FLOAT,0,0));
            memcpy(first.lanes,uv.lanes,3*sizeof(Lane));
            last.lanes[0] = uv.lanes[3];
            uv = lower_binary(l,P1('/'),first,last,s->at);
        }
        Request q = {OP_TEXTURE,BASE_HALF,1,1,TEXTURE_SHADOW,n->value,0,{{{{0,0,0,0,0,0}}}},s->at};
        memcpy(q.in[0].lane,uv.lanes,3*sizeof(Lane));
        q.stride = 3;
        Value v = lower_new(l,cg_type(l->cg,BASE_HALF,0,0));
        Operand light = lower_emit(l,&q);
        v.lanes[0] = light.lane[0];
        return lower_convert(l,v,t,s->at);
    }
    Request r = {OP_TEXTURE,(Base)t->base,t->lanes,1,(uint8_t)lookup,n->value,0,{{{{0,0,0,0,0,0}}}},s->at};
    memcpy(r.in[0].lane,uv.lanes,given*sizeof(Lane));
    r.stride = given;
    if (packed) { r.count = 2; r.in[1].lane[0] = uv.lanes[given-1]; }
    if (lookup == TEXTURE_GRADIENT) for (unsigned i = 0; i < 2; ++i) {
        Value d = lower_convert(l,a[2+i],cg_type(l->cg,BASE_FLOAT,0,need),s->at);
        memcpy(r.in[1+i].lane,d.lanes,need*sizeof(Lane));
        r.count = 3;
    }
    Value v = lower_new(l,t);
    Operand texel = lower_emit(l,&r);
    memcpy(v.lanes,texel.lane,t->lanes*sizeof(Lane));
    return v;
}

enum {
    F_ABS, F_ALL, F_ANY, F_CEIL, F_CLAMP, F_CLIP, F_COS, F_CROSS, F_DDX, F_DDY, F_DEGREES, F_DISTANCE, F_DOT, F_EXP, F_EXP2,
    F_FACEFORWARD, F_FLOOR, F_FMOD, F_FRAC, F_FWIDTH, F_LDEXP, F_LENGTH, F_LERP, F_LOG, F_LOG10, F_LOG2, F_MAX, F_MIN, F_MODF, F_MUL,
    F_NORMALIZE, F_POW, F_RADIANS, F_REFLECT, F_REFRACT, F_ROUND, F_RSQRT, F_SATURATE, F_SIGN, F_SIN, F_SMOOTHSTEP, F_SQRT,
    F_STEP, F_TAN, F_TEX2D, F_TEX2DBIAS, F_TEX2DLOD, F_TEX2DPROJ, F_TEXCUBE, F_TEXCUBEBIAS, F_TEXCUBELOD, F_TEX1D, F_TRANSPOSE, F_TRUNC
};

static const struct { const char *name; uint8_t id, minimum, maximum, shape; } table[] = {
    {"abs",F_ABS,1,1,SHAPE_SAME},{"all",F_ALL,1,1,SHAPE_TRUTH},{"any",F_ANY,1,1,SHAPE_TRUTH},{"ceil",F_CEIL,1,1,SHAPE_SAME},
    {"clamp",F_CLAMP,3,3,SHAPE_SAME},{"clip",F_CLIP,1,1,SHAPE_SAME},{"cos",F_COS,1,1,SHAPE_SAME},
    {"cross",F_CROSS,2,2,SHAPE_THREE},{"ddx",F_DDX,1,1,SHAPE_SAME},{"ddy",F_DDY,1,1,SHAPE_SAME},
    {"degrees",F_DEGREES,1,1,SHAPE_SAME},{"distance",F_DISTANCE,2,2,SHAPE_SAME},{"dot",F_DOT,2,2,SHAPE_SAME},
    {"exp",F_EXP,1,1,SHAPE_SAME},{"exp2",F_EXP2,1,1,SHAPE_SAME},{"faceforward",F_FACEFORWARD,3,3,SHAPE_SAME},
    {"floor",F_FLOOR,1,1,SHAPE_SAME},{"fmod",F_FMOD,2,2,SHAPE_SAME},{"frac",F_FRAC,1,1,SHAPE_SAME},
    {"fwidth",F_FWIDTH,1,1,SHAPE_SAME},{"ldexp",F_LDEXP,2,2,SHAPE_SAME},{"length",F_LENGTH,1,1,SHAPE_SAME},
    {"lerp",F_LERP,3,3,SHAPE_BLEND},{"log",F_LOG,1,1,SHAPE_SAME},{"log10",F_LOG10,1,1,SHAPE_SAME},
    {"log2",F_LOG2,1,1,SHAPE_SAME},{"max",F_MAX,2,2,SHAPE_SAME},{"min",F_MIN,2,2,SHAPE_SAME},{"mul",F_MUL,2,2,SHAPE_PRODUCT},
    {"normalize",F_NORMALIZE,1,1,SHAPE_SAME},{"pow",F_POW,2,2,SHAPE_SAME},{"radians",F_RADIANS,1,1,SHAPE_SAME},
    {"reflect",F_REFLECT,2,2,SHAPE_SAME},{"refract",F_REFRACT,3,3,SHAPE_REFRACT},{"round",F_ROUND,1,1,SHAPE_SAME},
    {"rsqrt",F_RSQRT,1,1,SHAPE_SAME},{"saturate",F_SATURATE,1,1,SHAPE_SAME},{"sign",F_SIGN,1,1,SHAPE_SAME},
    {"sin",F_SIN,1,1,SHAPE_SAME},{"smoothstep",F_SMOOTHSTEP,3,3,SHAPE_SAME},{"sqrt",F_SQRT,1,1,SHAPE_SAME},
    {"step",F_STEP,2,2,SHAPE_SAME},{"tan",F_TAN,1,1,SHAPE_SAME},{"tex1D",F_TEX1D,2,2,SHAPE_FREE},
    {"tex2D",F_TEX2D,2,4,SHAPE_FREE},{"tex2Dbias",F_TEX2DBIAS,2,2,SHAPE_FREE},{"tex2Dlod",F_TEX2DLOD,2,2,SHAPE_FREE},
    {"tex2Dproj",F_TEX2DPROJ,2,2,SHAPE_FREE},{"texCUBE",F_TEXCUBE,2,2,SHAPE_FREE},{"texCUBEbias",F_TEXCUBEBIAS,2,2,SHAPE_FREE},
    {"texCUBElod",F_TEXCUBELOD,2,2,SHAPE_FREE},{"transpose",F_TRANSPOSE,1,1,SHAPE_TRANSPOSE},{"trunc",F_TRUNC,1,1,SHAPE_SAME}
};

/* The other functions are expanded behind the program. */
static int is_primitive(unsigned id) {
    return id == F_ABS || id == F_MIN || id == F_MAX || id == F_DOT || id == F_EXP2 || id == F_LOG2 || id == F_RSQRT || id == F_FRAC ||
           id == F_FLOOR || id == F_DDX || id == F_DDY || id == F_SIN || id == F_COS || id == F_NORMALIZE;
}

int lower_intrinsic(Lower *l, const Expr *call, Value *a, unsigned count, Value *out, Function **function) {
    Site site = {l,call->at}, *s = &site;
    (void)function; /* no entry of the table is written in Cg yet */
    unsigned i = 0;
    Base base = BASE_HALF;
    const Name *name = call->name;
    if (name->length > 2 && name->text[1] == '4' && (name->text[0] == 'h' || name->text[0] == 'f') && !memcmp(name->text+2,"tex",3)) {
        base = name->text[0] == 'h' ? BASE_HALF : BASE_FLOAT;
        name = cg_name(l->cg,name->text+2,name->length-2);
    }
    while (i < COUNT(table) && !cg_is(name,table[i].name)) ++i;
    if (i == COUNT(table)) return 0;
    if (count < table[i].minimum || count > table[i].maximum) cg_fail(l->cg,call->at,"wrong number of arguments");
    if (table[i].shape != SHAPE_FREE) resolve(s,(Shape)table[i].shape,a,count);
    const Type *t = a[0].type;
    l->late = !is_primitive(table[i].id);
    switch (table[i].id) {
    case F_ABS: *out = absolute(s,a[0]); break;
    case F_ALL: *out = any_all(s,a[0],OP_AND); break;
    case F_ANY: *out = any_all(s,a[0],OP_OR); break;
    case F_CEIL: *out = neg(s,floor_of(s,neg(s,a[0]))); break;
    case F_CLAMP: *out = two(s,OP_MAX,a[1],two(s,OP_MIN,a[2],a[0])); break;
    case F_CLIP: {
        Request r = {OP_KILL,BASE_VOID,0,1,0,0,0,{{{{0,0,0,0,0,0}}}},call->at};
        r.in[0].lane[0] = any_all(s,less(s,a[0],number(s,t,0),REL_LT),OP_OR).lanes[0];
        lower_emit(l,&r);
        *out = (Value){cg_type(l->cg,BASE_VOID,0,0),NULL,0};
        break;
    }
    case F_COS: *out = one(s,OP_COSINE,a[0]); break;
    case F_CROSS: {
        Value v[4];
        static const uint8_t order[4][3] = {{1,2,0},{2,0,1},{2,0,1},{1,2,0}};
        for (unsigned k = 0; k < 4; ++k) {
            v[k] = lower_new(l,t);
            for (unsigned j = 0; j < 3; ++j) v[k].lanes[j] = a[k&1].lanes[order[k][j]];
        }
        *out = sub(s,mul(s,v[0],v[1]),mul(s,v[2],v[3]));
        break;
    }
    case F_DDX: *out = one(s,OP_DDX,a[0]); break;
    case F_DDY: *out = one(s,OP_DDY,a[0]); break;
    case F_DEGREES: *out = mul(s,number(s,t,57.29577951),a[0]); break;
    case F_DISTANCE: { Value d = sub(s,a[1],a[0]); *out = root(s,dot(s,d,d)); break; }
    case F_DOT: *out = dot(s,a[0],a[1]); break;
    case F_EXP: *out = one(s,OP_EXP2,mul(s,a[0],number(s,t,t->base == BASE_HALF ? 1.443359375 : 1.4426950408889634))); break;
    case F_EXP2: *out = one(s,OP_EXP2,a[0]); break;
    case F_FACEFORWARD: *out = select(s,less(s,dot(s,a[1],a[2]),number(s,t,0),REL_LT),a[0],neg(s,a[0])); break;
    case F_FLOOR: *out = floor_of(s,a[0]); break;
    case F_FMOD: {
        Value part = mul(s,one(s,OP_FRACTION,absolute(s,mul(s,a[0],reciprocal(s,a[1])))),absolute(s,a[1]));
        *out = select(s,less(s,a[0],number(s,t,0),REL_LT),neg(s,part),part);
        break;
    }
    case F_FRAC: *out = one(s,OP_FRACTION,a[0]); break;
    case F_FWIDTH: *out = add(s,absolute(s,one(s,OP_DDX,a[0])),absolute(s,one(s,OP_DDY,a[0]))); break;
    case F_LDEXP: *out = mul(s,a[0],one(s,OP_EXP2,a[1])); break;
    case F_LENGTH: *out = root(s,dot(s,a[0],a[0])); break;
    case F_LERP: *out = add(s,a[0],mul(s,a[2],sub(s,a[1],a[0]))); break;
    case F_LOG: *out = mul(s,one(s,OP_LOG2,a[0]),number(s,t,t->base == BASE_HALF ? 0.69287109375 : 0.6931471805599453)); break;
    case F_LOG10: *out = mul(s,one(s,OP_LOG2,a[0]),number(s,t,0.3010299956639812)); break;
    case F_LOG2: *out = one(s,OP_LOG2,a[0]); break;
    case F_MAX:
    case F_MIN: *out = two(s,table[i].id == F_MAX ? OP_MAX : OP_MIN,a[0],a[1]); break;
    case F_MUL: *out = product(s,a[0],a[1]); break;
    case F_NORMALIZE: *out = normalize(s,a[0]); break;
    case F_POW: *out = power(s,a[0],a[1]); break;
    case F_RADIANS: *out = mul(s,a[0],number(s,t,0.017453292519943295)); break;
    case F_REFLECT: *out = sub(s,a[0],mul(s,a[1],mul(s,number(s,t,2),dot(s,a[1],a[0])))); break;
    case F_ROUND: *out = floor_of(s,add(s,a[0],number(s,t,0.5))); break;
    case F_RSQRT: *out = one(s,OP_INVERSE_ROOT,a[0]); break;
    case F_SATURATE: *out = saturate(s,a[0]); break;
    case F_SIGN: *out = sub(s,select(s,less(s,a[0],number(s,t,0),REL_GT),number(s,t,1),number(s,t,0)),
                             select(s,less(s,a[0],number(s,t,0),REL_LT),number(s,t,1),number(s,t,0))); break;
    case F_SIN: *out = one(s,OP_SINE,a[0]); break;
    case F_SMOOTHSTEP: {
        Value x = saturate(s,mul(s,sub(s,a[2],a[0]),reciprocal(s,sub(s,a[1],a[0]))));
        *out = mul(s,mul(s,x,x),sub(s,number(s,t,3),mul(s,number(s,t,2),x)));
        break;
    }
    case F_SQRT: *out = root(s,a[0]); break;
    case F_STEP: *out = select(s,less(s,a[1],a[0],REL_GE),number(s,t,1),number(s,t,0)); break;
    case F_TAN: *out = mul(s,one(s,OP_SINE,a[0]),reciprocal(s,one(s,OP_COSINE,a[0]))); break;
    case F_TEX1D: *out = texture(s,call,a,count,TEXTURE_PLAIN,BASE_SAMPLER1D,base); break;
    case F_TEX2D: *out = texture(s,call,a,count,count == 4 ? TEXTURE_GRADIENT : TEXTURE_PLAIN,BASE_SAMPLER2D,base); break;
    case F_TEX2DBIAS: *out = texture(s,call,a,count,TEXTURE_BIAS,BASE_SAMPLER2D,base); break;
    case F_TEX2DLOD: *out = texture(s,call,a,count,TEXTURE_LEVEL,BASE_SAMPLER2D,base); break;
    case F_TEX2DPROJ: *out = texture(s,call,a,count,TEXTURE_PROJECTED,BASE_SAMPLER2D,base); break;
    case F_TEXCUBE: *out = texture(s,call,a,count,TEXTURE_PLAIN,BASE_SAMPLERCUBE,base); break;
    case F_TEXCUBEBIAS: *out = texture(s,call,a,count,TEXTURE_BIAS,BASE_SAMPLERCUBE,base); break;
    case F_TEXCUBELOD: *out = texture(s,call,a,count,TEXTURE_LEVEL,BASE_SAMPLERCUBE,base); break;
    case F_TRANSPOSE: *out = transpose(s,a[0]); break;
    case F_TRUNC: *out = select(s,less(s,a[0],number(s,t,0),REL_LT),neg(s,floor_of(s,neg(s,a[0]))),floor_of(s,a[0])); break;
    default: cg_fail(l->cg,call->at,"this function is not supported");
    }
    l->late = 0;
    return 1;
}
