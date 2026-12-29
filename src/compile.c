/* Allocation-free Cg and GLSL subsets for embedded use. The parser resolves identifiers
 * before the emitter assigns PA, SA and internal registers. */
#include "compiler/shared.h"
#include "compiler/encode.h"
#include <string.h>
#include <float.h>

typedef struct { const char *p; size_t n; } Token;
typedef struct {
    const char *s;
    size_t length, pos, start;
    Token token;
    int bad, glsl;
} Lexer;
typedef struct {
    Token position, uv, matrix, sampler, color[2];
    Token structure, clip, tex;
    unsigned colors;
    int fragment;
} Shader;

static int letter(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static void next(Lexer *l) {
    const char *s = l->s;
    size_t n = l->length, i = l->pos;
    for (;;) {
        while (i < n && strchr(" \t\r\n", s[i])) ++i;
        if (n-i < 2 || s[i] != '/') break;
        if (s[i+1] == '/') {
            while (i < n && s[i] != '\n') ++i;
        } else if (s[i+1] == '*') {
            size_t comment = i;
            i += 2;
            while (n-i >= 2 && !(s[i] == '*' && s[i+1] == '/')) ++i;
            if (n-i < 2) { l->bad = 1; l->start = comment; return; }
            i += 2;
        } else break;
    }
    l->start = i;
    if (i < n && letter(s[i])) {
        do { ++i; } while (i < n && (letter(s[i]) || (s[i] >= '0' && s[i] <= '9')));
    } else if (i < n) ++i;
    l->token = (Token){s+l->start, i-l->start};
    l->pos = i;
}

static int equal(Token a, Token b) {
    return a.n && a.n == b.n && !memcmp(a.p,b.p,a.n);
}
static int match(Lexer *l, Token t) {
    if (l->bad || !equal(l->token,t)) return 0;
    next(l);
    return 1;
}
#define TAKE(l,s) match(l,(Token){s,sizeof(s)-1})
#define NEED(expr) do { if (!(expr)) return 0; } while (0)

static int identifier(Lexer *l, Token *t) {
    static const char *const reserved[] = {
        "float","float2","float3","float4","half4","float4x4","sampler2D","uniform",
        "int","uint","const","return","struct","main","mul","tex2D","if","else","while","for","void"
    };
    NEED(!l->bad && !t->n && l->token.n && l->token.n <= 127 && letter(*l->token.p));
    for (size_t i = 0; i < sizeof reserved / sizeof *reserved; ++i)
        NEED(!equal(l->token,(Token){reserved[i],strlen(reserved[i])}));
    if (l->glsl) {
        static const char *const keywords[] = {"vec2","vec3","vec4","mat4","in","out","layout","texture"};
        NEED(l->token.n < 3 || memcmp(l->token.p,"gl_",3));
        for (size_t i = 0; i < sizeof keywords / sizeof *keywords; ++i)
            NEED(!equal(l->token,(Token){keywords[i],strlen(keywords[i])}));
    }
    *t = l->token;
    next(l);
    return 1;
}

static int parameter(Lexer *l, Shader *s, int global) {
    if (TAKE(l,"uniform")) {
        if (!s->fragment) return TAKE(l,"float4x4") && identifier(l,&s->matrix);
        if (TAKE(l,"sampler2D"))
            return identifier(l,&s->sampler) && TAKE(l,":") && TAKE(l,"TEXUNIT0");
        NEED(s->colors < 2 && TAKE(l,"float4") && identifier(l,&s->color[s->colors]));
        ++s->colors;
        return 1;
    }
    NEED(!global);
    if (!s->fragment && TAKE(l,"float4"))
        return identifier(l,&s->position) && TAKE(l,":") && TAKE(l,"POSITION");
    return TAKE(l,"float2") && identifier(l,&s->uv) && TAKE(l,":") && TAKE(l,"TEXCOORD0");
}

static int position_expr(Lexer *l, const Shader *s) {
    if (!s->matrix.n) return match(l,s->position);
    return TAKE(l,"mul") && TAKE(l,"(") && match(l,s->matrix) &&
           TAKE(l,",") && match(l,s->position) && TAKE(l,")");
}

static int parse(Lexer *l, Shader *s) {
    next(l);
    if (!s->fragment && TAKE(l,"struct")) {
        NEED(identifier(l,&s->structure) && TAKE(l,"{"));
        NEED(TAKE(l,"float4") && identifier(l,&s->clip) && TAKE(l,":") && TAKE(l,"POSITION") && TAKE(l,";"));
        NEED(TAKE(l,"float2") && identifier(l,&s->tex) && TAKE(l,":") && TAKE(l,"TEXCOORD0") && TAKE(l,";"));
        NEED(!equal(s->clip,s->tex) && TAKE(l,"}") && TAKE(l,";"));
    }
    while (equal(l->token,(Token){"uniform",7})) NEED(parameter(l,s,1) && TAKE(l,";"));
    NEED(s->structure.n ? match(l,s->structure) : TAKE(l,"float4"));
    NEED(TAKE(l,"main") && TAKE(l,"("));
    do { NEED(parameter(l,s,0)); } while (TAKE(l,","));
    NEED(TAKE(l,")"));
    Token local = {0};
    if (s->structure.n) {
        NEED(s->position.n && s->uv.n && TAKE(l,"{") && match(l,s->structure) && identifier(l,&local) && TAKE(l,";"));
        NEED(match(l,local) && TAKE(l,".") && match(l,s->clip) && TAKE(l,"=") && position_expr(l,s) && TAKE(l,";"));
        NEED(match(l,local) && TAKE(l,".") && match(l,s->tex) && TAKE(l,"=") && match(l,s->uv) && TAKE(l,";"));
        NEED(TAKE(l,"return") && match(l,local));
    } else if (s->fragment) {
        NEED(TAKE(l,":") && (TAKE(l,"COLOR") || TAKE(l,"COLOR0")) && TAKE(l,"{") && TAKE(l,"return"));
        NEED(TAKE(l,"tex2D") && TAKE(l,"(") && match(l,s->sampler) && TAKE(l,",") && match(l,s->uv) && TAKE(l,")"));
        if (s->colors) NEED(TAKE(l,"*") && match(l,s->color[0]));
        if (s->colors == 2) NEED(TAKE(l,"+") && match(l,s->color[1]));
    } else {
        NEED(!s->uv.n && TAKE(l,":") && TAKE(l,"POSITION") && TAKE(l,"{") && TAKE(l,"return") && position_expr(l,s));
    }
    Token ids[] = {local,s->structure,s->position,s->uv,s->matrix,s->sampler,s->color[0],s->color[1]};
    for (unsigned i = 0; i < sizeof ids / sizeof *ids; ++i)
        for (unsigned j = 0; j < i; ++j) NEED(!equal(ids[i],ids[j]));
    return TAKE(l,";") && TAKE(l,"}") && !l->bad && !l->token.n;
}

/* Fixed register convention. VPCK loads four words into one internal
 * register, using two source pairs. Delay texture reads until after uniforms. */
static uint64_t load_vector(unsigned index, unsigned sa, unsigned word) {
    return UINT64_C(0x40800dbcaf998000) | ((uint64_t)index << 21) |
           (sa ? UINT64_C(0x0040000050000000) : 0) | (word << 7) | (word+2);
}

static unsigned lower(const Shader *s, uint64_t code[6]) {
    unsigned n = 0;
    code[n++] = PHASE; /* PHAS */
    if (!s->fragment) {
        if (s->matrix.n) {
            code[n++] = s->uv.n ? UINT64_C(0x38800d2183080080) /* VMOV o4.xy,pa4 */
                                : NOP_NOSCHED;
            code[n++] = load_vector(0,0,0);
            code[n++] = UINT64_C(0x18903081c011a200); /* VDP4 o0,sa0,i0 repeat 3 */
        } else {
            unsigned repeat = s->uv.n ? 2 : 1;
            code[n++] = UINT64_C(0x3880052183000000) | ((uint64_t)repeat << 44);
        }
        code[n++] = EMIT_VERTEX; /* EMIT */
    } else if (s->colors) {
        code[n++] = NOP_NOSCHED; /* NOP nosched */
        for (unsigned i = 0; i < s->colors; ++i) code[n++] = load_vector(i,1,4*i);
        code[n++] = load_vector(s->colors,0,0);
        code[n++] = s->colors == 1 ? UINT64_C(0x10a4478600040f7c) /* VMUL i1*i0 */
                                   : UINT64_C(0x04a092820003ef3d); /* VMAD2 i2*i0+i1 */
    } /* A bare texture query already occupies the half color output. */
    return n;
}

static void put(uint8_t *p, unsigned offset, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) p[offset+i] = (uint8_t)(value >> (8*i));
}

enum { LOAD_BATCH = 7 };
typedef struct { Token name; unsigned flags, count, resource; } Parameter;

enum { MAX_CODE = 768 };

/* Parameter semantics as stored in the GXP flags. */
enum { SEMANTIC_COLOR = 6, SEMANTIC_POSITION = 11, SEMANTIC_TEXCOORD = 14, MAX_VARYINGS = 12 };
typedef struct {
    Token name;
    unsigned semantic, index, width, word; /* first PA or output register word */
} Varying;

typedef struct {
    uint64_t code[MAX_CODE];
    uint64_t predicates[32]; /* secondary arithmetic or comparison setup */
    unsigned predicate_count, mask_words, mask_offset, literal_one, one_word;
    uint32_t head_literal;
    unsigned project_slots, exact_temps;
    uint64_t projection_pack;
    unsigned load_count, loaded_words, load_prefix, direction_row, overlap_masks, staged_xy, secondary_has_end;
    struct { unsigned offset, width, dst; } loads[30];
    Parameter params[18];
    uint32_t literals[120];
    unsigned literal_count, dependent, extended, uniform_base;
    unsigned count, num, fp, uniforms, temps, pa, v15, flags;
    unsigned position, uv, query, iterator, packed, uniform_output;
    uint64_t input_mask;              /* Read PA words, known for scheduled vertex code. */
    unsigned live_inputs;
    unsigned scalar_outputs;          /* TEXCOORD outputs that use one lane of their pair. */
    Varying inputs[MAX_VARYINGS];     /* Vertex attributes or fragment varyings. */
    unsigned input_count, output_words, color_outputs, texcoord_outputs;
    unsigned sample_word;             /* First PA word of a sample after another varying. */
} Image;

/* The general path assigns one scalar word per lane. r0..3 hold the
 * return value, r4 and r6 stage comparisons. Higher words are reclaimed
 * at statement boundaries, except for locals in the current scope. */
typedef struct { Reg lane[4]; unsigned width; int integral; } Value;
typedef struct { Token name; Value value; int writable; unsigned elements; } Symbol;
typedef struct {
    Lexer *l;
    Image *image;
    Symbol symbols[32];
    unsigned symbols_used, next, depth;
    unsigned returns[64], return_count;
    Token sampler, uv, result, instance;
    Varying outputs[MAX_VARYINGS]; /* Vertex results other than position. */
    unsigned matrix_words;         /* Placed matrices that transform a vector. */
    unsigned output_count;
    int drop_unused; /* Match the SDK's parameter table. */
    unsigned matrices[4], matrix_count, row_vector;
    Value transformed;
    unsigned written; /* Definite assignments on every path reaching this statement. */
    int failed;
} Compiler;

static void instruction(Compiler *c, uint64_t word) {
    Image *im = c->image;
    if (im->count == MAX_CODE) c->failed = 1;
    else im->code[im->count++] = word;
}

static Reg alloc_word(Compiler *c) {
    if (c->next >= 120) {
        c->failed = 1;
        return (Reg){TEMP,0};
    }
    if (c->next >= c->image->temps) c->image->temps = c->next + 1;
    return (Reg){TEMP,c->next++};
}

static Value vector(unsigned bank, unsigned first, unsigned width) {
    Value v = {0};
    v.width = width;
    for (unsigned i = 0; i < width; ++i) v.lane[i] = (Reg){bank,first+i};
    return v;
}

static Symbol *lookup(Compiler *c, Token name) {
    for (unsigned i = 0; i < c->symbols_used; ++i)
        if (equal(name,c->symbols[i].name)) return &c->symbols[i];
    return NULL;
}

/* One-based, so zero means that the name is not a stage output. */
static unsigned find_output(const Compiler *c, Token name) {
    for (unsigned i = 0; i < c->output_count; ++i)
        if (equal(name,c->outputs[i].name)) return i+1;
    return 0;
}

static int bind_value(Compiler *c, Token name, Value v, int writable) {
    NEED(c->symbols_used < 32 && !lookup(c,name) && !equal(c->sampler,name));
    /* GLSL outputs are globals. Cg outputs are fields with their own scope. */
    NEED(!c->l->glsl || (!equal(c->result,name) && !find_output(c,name)));
    c->symbols[c->symbols_used++] = (Symbol){name,v,writable,0};
    return 1;
}

static uint64_t move_word(Reg d, Reg a) {
    return UINT64_C(0x3880050000000000) | ((uint64_t)d.bank << 32) |
        ((uint64_t)(a.word & 1) << 35) | ((uint64_t)a.bank << 30) |
        (1u << (24+(d.word & 1))) | (d.word/2 << 18) | (a.word/2 << 6);
}

static void move(Compiler *c, Reg d, Reg a) {
    instruction(c,move_word(d,a));
}

static void alu(Compiler *c, Reg d, char op, Reg a, Reg b) {
    /* VADD can negate its first source. Split the xxxx/yyyy swizzle
     * across the low word and the high swizzle field. */
    uint64_t swizzle = a.word & 1 ? UINT64_C(0x0004000000248000) : 0;
    instruction(c,UINT64_C(0x0880000000000000) | swizzle |
        ((uint64_t)(b.word & 1) << 44) | (UINT64_C(1) << (39+(d.word & 1))) |
        ((uint64_t)(op == '-') << 37) | ((uint64_t)(op == 'a') << 38) | ((uint64_t)a.bank << 30) | ((uint64_t)b.bank << 28) |
        (d.word/2 << 22) | (a.word/2 << 6) | b.word/2 | (op == 'f' ? 0x2000 : op == '*' || op == 'a' ? 0 : 0x1000));
}

static Reg arithmetic(Compiler *c, char op, Reg a, Reg b) {
    Reg d = alloc_word(c);
    if (op == '/') {
        /* r4 is free between comparisons. Consume each reciprocal immediately. */
        instruction(c,UINT64_C(0x3080000000400001) | ((uint64_t)(b.word & 1) << 35) |
                    ((uint64_t)b.bank << 30) | (b.word/2 << 7));
        b = (Reg){TEMP,4};
        op = '*';
    }
    if (op == '-') { Reg t = a; a = b; b = t; }
    alu(c,d,op,a,b);
    return d;
}

enum { SIGNED_INT = 1, UNSIGNED_INT = 2 };
static Reg int_op(Compiler *c, char op, Reg a, Reg b, int type);
static void to_float(Compiler *c, Value *v);

static int combine(Compiler *c, Value *a, char op, Value b) {
    NEED(a->width == b.width || a->width == 1 || b.width == 1);
    if (a->integral && b.integral) {
        c->image->extended = 1;
        if (op != '<' && op != '>' && b.integral == UNSIGNED_INT) a->integral = UNSIGNED_INT;
        a->lane[0] = int_op(c,op,a->lane[0],b.lane[0],a->integral);
        return !c->failed;
    }
    NEED(op == '*' || op == '/' || op == '+' || op == '-');
    to_float(c,a);
    to_float(c,&b);
    Value result = {0};
    result.width = a->width > b.width ? a->width : b.width;
    for (unsigned i = 0; i < result.width; ++i)
        result.lane[i] = arithmetic(c,op,a->lane[a->width == 1 ? 0 : i],b.lane[b.width == 1 ? 0 : i]);
    *a = result;
    return !c->failed;
}

static int swizzle_value(Lexer *l, Value *v, int writing) {
    if (!TAKE(l,".")) return 1;
    Token t = l->token;
    NEED(!v->integral && t.n && t.n <= 4);
    Value result = {0};
    unsigned mask = 0;
    const char *letters = strchr("rgba",t.p[0]) ? "rgba" : "xyzw";
    for (size_t i = 0; i < t.n; ++i) {
        const char *ch = strchr(letters,t.p[i]);
        NEED(ch && (unsigned)(ch-letters) < v->width);
        unsigned lane = (unsigned)(ch-letters);
        NEED(!writing || !(mask & (1u << lane)));
        mask |= 1u << lane;
        result.lane[result.width++] = v->lane[lane];
    }
    *v = result;
    next(l);
    return 1;
}

static unsigned vector_type(Lexer *l) {
    if (TAKE(l,"float")) return 1;
    if (l->glsl) {
        if (TAKE(l,"vec2")) return 2;
        if (TAKE(l,"vec3")) return 3;
        if (TAKE(l,"vec4")) return 4;
        return 0;
    }
    if (TAKE(l,"float2")) return 2;
    if (TAKE(l,"float3")) return 3;
    if (TAKE(l,"float4")) return 4;
    return 0;
}

static int expression(Compiler *c, Value *v);
static const Parameter *matrix(Compiler *c, Token name) {
    for (unsigned i = 0; i < c->image->num; ++i) {
        const Parameter *p = &c->image->params[i];
        if (p->count == 4 && equal(name,p->name) && !lookup(c,name)->elements) return p;
    }
    return NULL;
}

static int transform(Compiler *c, Value *v, const Parameter *m, Value x, int transpose) {
    NEED(x.width == 4);
    /* Track only uninterrupted products starting at the position input. */
    unsigned n = c->matrix_count;
    int chain = (!n || c->row_vector == (unsigned)transpose) && !c->image->fp && n < 4 && c->image->count == 1+28*n;
    for (unsigned j = 0; chain && j < 4; ++j) {
        Reg expected = n ? c->transformed.lane[j] : (Reg){PA,j};
        chain = expected.bank == x.lane[j].bank && expected.word == x.lane[j].word;
    }
    v->width = 4;
    v->integral = 0;
    for (unsigned row = 0; row < 4; ++row) {
        Reg sum = {0};
        for (unsigned col = 0; col < 4; ++col) {
            unsigned offset = transpose ? 4*col+row : 4*row+col;
            Reg term = arithmetic(c,'*',x.lane[col],(Reg){SA,m->resource+offset});
            sum = col ? arithmetic(c,'+',sum,term) : term;
        }
        v->lane[row] = sum;
    }
    if (chain) {
        c->row_vector = (unsigned)transpose;
        c->matrices[c->matrix_count++] = m->resource;
        c->transformed = *v;
    }
    return !c->failed;
}

static const Parameter *whole_matrix(Compiler *c);

static int product(Compiler *c, Value *v) {
    Lexer *l = c->l;
    NEED(TAKE(l,"("));
    const Parameter *m = whole_matrix(c);
    int transpose = !m;
    Value x = {0};
    if (m) {
        next(l);
        NEED(TAKE(l,",") && expression(c,&x));
    } else {
        NEED(expression(c,&x) && TAKE(l,","));
        m = matrix(c,l->token);
        NEED(m);
        next(l);
    }
    NEED(x.width == 4 && TAKE(l,")"));
    return transform(c,v,m,x,transpose);
}

/* Container 19 starts immediately after the default uniform block.
 * A dependent sampler, when present, occupies its first four words. */
static Reg raw_word(Compiler *c, uint32_t bits) {
    Image *im = c->image;
    unsigned i = 0, base = im->uniforms + 4*im->dependent;
    while (i < im->literal_count && im->literals[i] != bits) ++i;
    if (base+i >= 120) {
        c->failed = 1;
        return (Reg){TEMP,0};
    }
    if (i == im->literal_count) im->literals[im->literal_count++] = bits;
    return (Reg){SA,base+i};
}

/* A float-oriented shader translator can canonicalize -0.0 to +0.0
 * when importing a literal table. Materialize the sign bit with VBW. */
static Reg raw(Compiler *c, uint32_t bits) {
    if (bits != 0x80000000u) return raw_word(c,bits);
    Reg zero = raw_word(c,0), dst = alloc_word(c);
    instruction(c,UINT64_C(0x50c107c820000001) | ((uint64_t)zero.bank << 30) |
                (dst.word << 21) | (zero.word << 7));
    return dst;
}

static Reg literal(Compiler *c, float value) {
    uint32_t bits;
    memcpy(&bits,&value,sizeof bits);
    return raw_word(c,bits);
}

/* Zero and one come from an instruction instead of a literal slot. Fill both
 * source lanes, since a scalarized VMUL may read X even when the destination
 * mask selects only Y. */
static Reg float_constant(Compiler *c, float value) {
    if (value != 0 && value != 1) return literal(c,value);
    Reg d = alloc_word(c);
    instruction(c,UINT64_C(0x0883100090000001) | (UINT64_C(1) << (39+(d.word & 1))) |
                ((uint64_t)(value == 1 ? 5 : 4) * 9 << 15) | (d.word/2 << 22));
    return d;
}

static int digit(char ch) { return ch >= '0' && ch <= '9'; }

/* Scan the original bytes to keep whitespace out of a numeric token.
 * Bounded decimal conversion avoids locale changes and heap allocation. */
static int number(Lexer *l, float *out, int *integral, uint32_t *bits) {
    size_t i = l->start, n = l->length;
    const char *s = l->s;
    unsigned digits = 0, exponent = 0;
    int dot = 0, scale = 0;
    double value = 0;
    if (n-i >= 2 && s[i] == '0' && (s[i+1] == 'x' || s[i+1] == 'X')) {
        i += 2;
        while (i < n) {
            int x = digit(s[i]) ? s[i]-'0' : (s[i]|32)-'a'+10;
            if (!digit(s[i]) && (x < 10 || x > 15)) break;
            NEED(++digits <= 8);
            value = 16*value+x;
            ++i;
        }
        NEED(digits);
        *integral = value > INT32_MAX ? UNSIGNED_INT : SIGNED_INT;
        goto suffix;
    }
    while (i < n) {
        if (digit(s[i])) {
            NEED(++digits <= 15);
            value = value*10 + (s[i]-'0');
            scale -= dot;
        } else if (!dot && s[i] == '.') dot = 1;
        else break;
        ++i;
    }
    NEED(digits);
    *integral = !dot;
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        ++i;
        *integral = 0;
        int neg = i < n && s[i] == '-';
        if (neg || (i < n && s[i] == '+')) ++i;
        NEED(i < n && digit(s[i]));
        while (i < n && digit(s[i])) {
            exponent = exponent*10 + (s[i++]-'0');
            NEED(exponent <= 64);
        }
        scale += neg ? -(int)exponent : (int)exponent;
    }
    if (i < n && (s[i] == 'f' || s[i] == 'F')) { ++i; *integral = 0; }
suffix:
    if (*integral) {
        if (i < n && (s[i] == 'u' || s[i] == 'U')) { ++i; *integral = UNSIGNED_INT; }
        NEED(value <= UINT32_MAX);
        if (value > INT32_MAX) *integral = UNSIGNED_INT;
        *bits = (uint32_t)value;
    }
    while (scale > 0) { value *= 10; --scale; }
    while (scale < 0) { value /= 10; ++scale; }
    NEED(value <= FLT_MAX && (!value || value >= FLT_MIN));
    *out = (float)value;
    l->pos = i;
    next(l);
    return 1;
}

static int integer(Lexer *l, unsigned *out) {
    size_t i = l->start;
    NEED(i < l->length && digit(l->s[i]));
    unsigned value = 0;
    while (i < l->length && digit(l->s[i])) {
        value = value*10 + (l->s[i++]-'0');
        NEED(value <= 30);
    }
    l->pos = i;
    next(l);
    *out = value;
    return 1;
}

static unsigned jump(Compiler *c, int conditional);
static void patch(Compiler *c, unsigned pc, unsigned target);

static unsigned skip_unless_less(Compiler *c, Reg a, Reg b) {
    move(c,(Reg){TEMP,4},a);
    move(c,(Reg){TEMP,6},b);
    instruction(c,UINT64_C(0x4808868100038103));
    return jump(c,1);
}

#include "compiler/integer.h"

typedef struct {
    unsigned count, fixed;
    Reg index;
    int dynamic;
} Index;

static int parse_index(Compiler *c, Index *index, unsigned count) {
    Lexer *l = c->l;
    NEED(count && count <= 30 && TAKE(l,"["));
    index->count = count;
    c->image->extended = 1;
    Lexer probe = *l;
    int negative = TAKE(&probe,"-");
    int constant = 0;
    if (probe.token.n && digit(*probe.token.p)) {
        float unused;
        uint32_t bits = 0;
        NEED(number(&probe,&unused,&constant,&bits));
        index->fixed = bits;
    }
    if (constant && TAKE(&probe,"]")) {
        NEED(!negative && index->fixed < count);
        *l = probe;
    } else {
        Value expr;
        NEED(expression(c,&expr) && expr.width == 1 && (expr.integral || !l->glsl) && TAKE(l,"]"));
        to_float(c,&expr);
        index->index = expr.lane[0];
        index->dynamic = 1;
    }
    return 1;
}

static Value element(Value base, unsigned i, unsigned stride) {
    if (stride == 4) {
        Value item = vector(base.lane[0].bank,base.lane[0].word+4*i,base.width);
        item.integral = base.integral;
        return item;
    }
    if (stride == 1) {
        /* A GLSL column is strided in row-major GXM storage. */
        Value column = vector(SA,base.lane[0].word+i,4);
        for (unsigned j = 0; j < 4; ++j) column.lane[j].word += 3*j;
        return column;
    }
    return vector(base.lane[i].bank,base.lane[i].word,1);
}

/* Reads and writes share the same branch ladder. Only the selected
 * destination changes. The caller evaluates the RHS before any store.
 * Stride 0 selects a lane, 1 a matrix column, 4 a row or array entry. */
static int indexed(Compiler *c, Value base, unsigned stride, Index index, Value *value, int store) {
    Value selected = element(base,index.dynamic ? 0 : index.fixed,stride);
    if (store) NEED(value->width == selected.width);
    if (!index.dynamic) {
        if (store) {
            for (unsigned j = 0; j < selected.width; ++j) move(c,selected.lane[j],value->lane[j]);
        } else *value = selected;
        return !c->failed;
    }
    if (!store) {
        *value = vector(TEMP,c->next,selected.width);
        value->integral = selected.integral;
        for (unsigned j = 0; j < selected.width; ++j) alloc_word(c);
    }
    unsigned exits[30];
    move(c,(Reg){TEMP,4},index.index);
    for (unsigned i = 0; i < index.count; ++i) {
        unsigned skip = 0;
        if (i+1 < index.count) {
            move(c,(Reg){TEMP,6},literal(c,(float)(i+1)));
            instruction(c,UINT64_C(0x4808868100038103));
            skip = jump(c,1);
        }
        selected = element(base,i,stride);
        for (unsigned j = 0; j < selected.width; ++j) {
            if (store) move(c,selected.lane[j],value->lane[j]);
            else move(c,value->lane[j],selected.lane[j]);
        }
        if (i+1 < index.count) {
            exits[i] = jump(c,0);
            patch(c,skip,c->image->count);
        }
    }
    for (unsigned i = 0; i+1 < index.count; ++i) patch(c,exits[i],c->image->count);
    return !c->failed;
}

static int subscript(Compiler *c, Value *v, unsigned count, unsigned stride) {
    Index index = {0};
    NEED((stride || count > 1) && parse_index(c,&index,count));
    return indexed(c,*v,stride,index,v,0);
}

/* Cg selectors use either zero-based _mRC or one-based _RC throughout. */
static int matrix_selector(Compiler *c, Value *v, const Parameter *m) {
    Lexer *l = c->l;
    c->image->extended = 1;
    *v = vector(SA,m->resource,4);
    if (l->glsl || !TAKE(l,".")) return subscript(c,v,4,l->glsl ? 1 : 4);
    Token t = l->token;
    int zero = t.n >= 2 && t.p[1] == 'm';
    size_t step = zero ? 4 : 3;
    NEED(t.n && !(t.n % step) && t.n/step <= 4);
    v->width = 0;
    for (size_t i = 0; i < t.n; i += step) {
        NEED(t.p[i] == '_' && (!zero || t.p[i+1] == 'm'));
        unsigned row = t.p[i+step-2] - (zero ? '0' : '1');
        unsigned col = t.p[i+step-1] - (zero ? '0' : '1');
        NEED(row < 4 && col < 4);
        v->lane[v->width++] = (Reg){SA,m->resource+4*row+col};
    }
    next(l);
    return 1;
}

static int sample(Compiler *c, Value *v) {
    Lexer *l = c->l;
    Image *im = c->image;
    NEED(TAKE(l,"(") && match(l,c->sampler) && TAKE(l,","));
    if (!im->dependent) {
        NEED(match(l,c->uv) && TAKE(l,")"));
        *v = vector(PA,im->sample_word,4);
        im->query = 1;
    } else {
        Value uv;
        NEED(expression(c,&uv) && uv.width == 2 && TAKE(l,")"));
        move(c,(Reg){TEMP,4},uv.lane[0]);
        move(c,(Reg){TEMP,5},uv.lane[1]);
        c->next = (c->next+3u) & ~3u;
        *v = vector(TEMP,c->next,4);
        for (unsigned i = 0; i < 4; ++i) alloc_word(c);
        /* F32 implicit-LOD SMP from r4.xy on DRC0 followed by its SPEC. */
        instruction(c,UINT64_C(0xe001c400e0008000) |
                      (v->lane[0].word << 21) | (im->uniforms/2 << 7));
        instruction(c,UINT64_C(0xf920080000000000));
        im->query = 1;
    }
    return !c->failed;
}

static int atom(Compiler *c, Value *v) {
    Lexer *l = c->l;
    unsigned width = vector_type(l);
    *v = (Value){0};
    int type = TAKE(l,"int") ? SIGNED_INT : TAKE(l,"uint") ? UNSIGNED_INT : 0;
    if (type) {
        c->image->extended = 1;
        NEED(TAKE(l,"(") && expression(c,v) && v->width == 1 && TAKE(l,")"));
        if (!v->integral) v->lane[0] = from_float(c,v->lane[0]);
        v->integral = type;
    } else if (l->glsl ? TAKE(l,"inversesqrt") : TAKE(l,"rsqrt")) {
        Value input;
        NEED(TAKE(l,"(") && expression(c,&input) && input.width == 1 && TAKE(l,")"));
        to_float(c,&input);
        Reg b = input.lane[0];
        instruction(c,UINT64_C(0x3080020000400001) | ((uint64_t)(b.word & 1) << 35) |
                    ((uint64_t)b.bank << 30) | (b.word/2 << 7));
        *v = vector(TEMP,c->next,1);
        Reg d = alloc_word(c);
        move(c,d,(Reg){TEMP,4});
        c->image->extended = 1;
    } else if (TAKE(l,"~")) {
        NEED(++c->depth <= 32 && atom(c,v) && v->integral);
        --c->depth;
        c->image->extended = 1;
        v->lane[0] = bits_op(c,'^',v->lane[0],raw(c,UINT32_MAX));
    } else if (width || (!l->glsl && TAKE(l,"half4"))) {
        if (!width) {
            NEED(c->image->fp);
            width = 4;
        }
        NEED(TAKE(l,"("));
        do {
            Value part;
            NEED(expression(c,&part) && part.width <= width-v->width);
            to_float(c,&part);
            for (unsigned i = 0; i < part.width; ++i) v->lane[v->width++] = part.lane[i];
        } while (TAKE(l,","));
        if (v->width == 1) while (v->width < width) { v->lane[v->width] = v->lane[0]; ++v->width; }
        NEED(v->width == width && TAKE(l,")"));
    } else if (TAKE(l,"(")) {
        NEED(expression(c,v) && TAKE(l,")"));
    } else if (!l->glsl && TAKE(l,"mul")) {
        NEED(product(c,v));
    } else if (l->glsl ? TAKE(l,"texture") : TAKE(l,"tex2D")) {
        NEED(sample(c,v));
    } else if (l->token.n && (digit(*l->token.p) || *l->token.p == '.' || *l->token.p == '-')) {
        int negative = TAKE(l,"-");
        if (negative && l->token.n && !digit(*l->token.p) && *l->token.p != '.') {
            NEED(++c->depth <= 32 && atom(c,v));
            --c->depth;
            if (v->integral) {
                v->lane[0] = int_op(c,'-',raw(c,0),v->lane[0],v->integral);
                return !c->failed;
            }
            Reg zero = literal(c,0);
            for (unsigned i = 0; i < v->width; ++i) v->lane[i] = arithmetic(c,'-',zero,v->lane[i]);
            return !c->failed;
        }
        float value;
        uint32_t bits = 0;
        size_t start = l->start;
        NEED(number(l,&value,&v->integral,&bits));
        if (v->integral) {
            if (negative && bits == 0x80000000u && l->length-start >= 10 &&
                !memcmp(l->s+start,"2147483648",10) &&
                (l->length-start == 10 || (l->s[start+10]|32) != 'u')) v->integral = SIGNED_INT;
            v->lane[0] = raw(c,negative ? 0u-bits : bits);
            v->width = 1;
            return !c->failed;
        }
        if (negative) value = -value;
        v->lane[0] = negative ? literal(c,value) : float_constant(c,value);
        v->width = 1;
    } else {
        int member = match(l,c->instance);
        if (member) NEED(TAKE(l,"."));
        Symbol *sym = lookup(c,l->token);
        NEED(sym && (!member || (!sym->value.width || sym->value.lane[0].bank == SA)));
        *v = sym->value;
        if (equal(sym->name,c->uv)) {
            /* The coordinate itself is not kept beside another varying. */
            NEED(!c->image->sample_word);
            c->image->iterator = 1;
        }
        next(l);
        if (!v->width) {
            const Parameter *m = matrix(c,sym->name);
            NEED(m && matrix_selector(c,v,m));
        } else if (sym->elements) NEED(subscript(c,v,sym->elements,4));
        if (equal(l->token,(Token){"[",1})) NEED(subscript(c,v,v->width,0));
    }
    return swizzle_value(l,v,0);
}

static const Parameter *whole_matrix(Compiler *c) {
    Lexer probe = *c->l;
    const Parameter *m = matrix(c,probe.token);
    if (!m) return NULL;
    next(&probe);
    return TAKE(&probe,"[") || TAKE(&probe,".") ? NULL : m;
}

static int term(Compiler *c, Value *v) {
    Lexer *l = c->l;
    const Parameter *m = l->glsl ? whole_matrix(c) : NULL;
    if (m) {
        next(l);
        Value x;
        NEED(TAKE(l,"*") && atom(c,&x) && transform(c,v,m,x,0));
    } else NEED(atom(c,v));
    for (;;) {
        char op = TAKE(c->l,"*") ? '*' : TAKE(c->l,"/") ? '/' : TAKE(c->l,"%") ? '%' : 0;
        if (!op) break;
        m = l->glsl ? whole_matrix(c) : NULL;
        if (m) {
            NEED(op == '*' && transform(c,v,m,*v,1));
            next(l);
        } else {
            Value b;
            NEED(atom(c,&b) && combine(c,v,op,b));
        }
    }
    return 1;
}

static int additive(Compiler *c, Value *v) {
    NEED(term(c,v));
    for (;;) {
        char op = TAKE(c->l,"+") ? '+' : TAKE(c->l,"-") ? '-' : 0;
        if (!op) break;
        Value b;
        NEED(term(c,&b) && combine(c,v,op,b));
    }
    return !c->failed;
}

static char bit_operator(Lexer *l) {
    if (TAKE(l,"&")) return '&';
    if (TAKE(l,"^")) return '^';
    if (TAKE(l,"|")) return '|';
    /* Leave a single comparison token for the surrounding condition. */
    Lexer scan = *l;
    char op = TAKE(&scan,"<") && TAKE(&scan,"<") ? '<' : 0;
    if (!op) {
        scan = *l;
        if (TAKE(&scan,">") && TAKE(&scan,">")) op = '>';
    }
    if (op) *l = scan;
    return op;
}

static int bit_expression(Compiler *c, Value *v, int level) {
    if (!level) return additive(c,v);
    NEED(bit_expression(c,v,level-1));
    for (;;) {
        Lexer scan = *c->l;
        char op = bit_operator(&scan);
        if (!op || (op == '|' ? 4 : op == '^' ? 3 : op == '&' ? 2 : 1) != level) break;
        *c->l = scan;
        Value rhs;
        NEED(bit_expression(c,&rhs,level-1) && combine(c,v,op,rhs));
    }
    return 1;
}

static int expression(Compiler *c, Value *v) {
    NEED(++c->depth <= 32 && bit_expression(c,v,4));
    --c->depth;
    return !c->failed;
}

static int assignment(Compiler *c) {
    Lexer *l = c->l;
    unsigned saved = c->next;
    char pre = TAKE(l,"+") ? '+' : TAKE(l,"-") ? '-' : 0;
    if (pre) NEED(pre == '+' ? TAKE(l,"+") : TAKE(l,"-"));
    Symbol *sym = lookup(c,l->token);
    NEED(sym && sym->writable);
    next(l);
    Value dst = sym->value, src;
    Index index = {0};
    unsigned stride = sym->elements ? 4 : 0;
    if (sym->elements || equal(l->token,(Token){"[",1})) {
        NEED((stride || dst.width > 1) && parse_index(c,&index,stride ? sym->elements : dst.width));
    } else NEED(swizzle_value(l,&dst,1));
    char op = pre ? pre : TAKE(l,"+") ? '+' : TAKE(l,"-") ? '-' : TAKE(l,"*") ? '*' :
              TAKE(l,"/") ? '/' : TAKE(l,"%") ? '%' : bit_operator(l);
    if (pre || (op == '+' && TAKE(l,"+")) || (op == '-' && TAKE(l,"-"))) {
        NEED(dst.integral);
        src = vector(SA,raw(c,1).word,1);
        src.integral = 1;
    } else NEED(TAKE(l,"=") && expression(c,&src));
    if (index.count) {
        if (op) NEED(indexed(c,sym->value,stride,index,&dst,0));
        else if (!stride) dst.width = 1;
    }
    if (op) {
        Value result = dst;
        NEED(combine(c,&result,op,src));
        src = result;
    }
    NEED(dst.width == src.width && (!dst.integral || src.integral));
    if (!dst.integral) to_float(c,&src);
    /* Read the entire RHS before a swizzled assignment overwrites any lane. */
    if (dst.width > 1) for (unsigned i = 0; i < dst.width; ++i) {
        Reg tmp = alloc_word(c);
        move(c,tmp,src.lane[i]);
        src.lane[i] = tmp;
    }
    if (index.count) {
        NEED(indexed(c,sym->value,stride,index,&src,1));
    } else for (unsigned i = 0; i < dst.width; ++i) move(c,dst.lane[i],src.lane[i]);
    c->next = saved;
    return !c->failed;
}

static unsigned jump(Compiler *c, int conditional) {
    unsigned pc = c->image->count;
    instruction(c,conditional ? UINT64_C(0xfd00004000000000) : UINT64_C(0xf800004000000000));
    return pc;
}

static void patch(Compiler *c, unsigned pc, unsigned target) {
    if (!c->failed) c->image->code[pc] |= (target-pc) & 0xfffffu;
}

static int statement(Compiler *c, int *returns);

/* VTST of r4.x against r6.x: the sign and zero checks and how they combine. */
static const uint64_t SCALAR_TEST = UINT64_C(0x4808800100038103);
static const uint64_t COMPARE_MASK = UINT64_C(0xf80)<<32;
static const uint64_t COMPARE_GT = UINT64_C(0xa80)<<32, COMPARE_LT = UINT64_C(0x680)<<32,
                      COMPARE_GE = UINT64_C(0x900)<<32, COMPARE_LE = UINT64_C(0x500)<<32,
                      COMPARE_EQ = UINT64_C(0x180)<<32, COMPARE_NE = UINT64_C(0x280)<<32;

static uint64_t comparison(Lexer *l) {
    static const char first[] = "><=!";
    const char *kind = l->token.n == 1 ? strchr(first,*l->token.p) : NULL;
    if (!kind) return 0;
    size_t end = l->start+1;
    next(l);
    /* The lexer splits operators, so the second character must be adjacent. */
    int equal_too = l->start == end && TAKE(l,"=");
    if (*kind == '>') return equal_too ? COMPARE_GE : COMPARE_GT;
    if (*kind == '<') return equal_too ? COMPARE_LE : COMPARE_LT;
    return !equal_too ? 0 : *kind == '=' ? COMPARE_EQ : COMPARE_NE;
}

static int local(Compiler *c, unsigned width, int integral, int constant) {
    Lexer *l = c->l;
    Token name = {0};
    unsigned count = 1;
    NEED(identifier(l,&name));
    int array = TAKE(l,"[");
    if (array) NEED(integer(l,&count) && count && TAKE(l,"]"));
    NEED(TAKE(l,"="));
    if (array && l->glsl) {
        unsigned n;
        NEED((integral == UNSIGNED_INT ? TAKE(l,"uint") : integral ? TAKE(l,"int") : vector_type(l) == width) &&
             TAKE(l,"[") && (TAKE(l,"]") || (integer(l,&n) && n == count && TAKE(l,"]"))) &&
             TAKE(l,"("));
    } else if (array) NEED(TAKE(l,"{"));
    Value dst = vector(TEMP,c->next,width);
    dst.integral = integral;
    if (integral || array) c->image->extended = 1;
    /* Keep the same four-word element stride as uniform arrays. */
    for (unsigned i = 0; i < (count-1)*4+width; ++i) alloc_word(c);
    unsigned keep = c->next;
    for (unsigned i = 0; i < count; ++i) {
        Value value;
        NEED((!i || TAKE(l,",")) && expression(c,&value) && value.width == width);
        NEED(!integral || value.integral);
        if (!integral) to_float(c,&value);
        for (unsigned j = 0; j < width; ++j)
            move(c,(Reg){TEMP,dst.lane[j].word+4*i},value.lane[j]);
        c->next = keep;
    }
    if (array) NEED(l->glsl ? TAKE(l,")") : TAKE(l,"}"));
    NEED(TAKE(l,";") && bind_value(c,name,dst,!constant));
    if (array) c->symbols[c->symbols_used-1].elements = count;
    return !c->failed;
}

static int block(Compiler *c, int *returns) {
    unsigned saved = c->next, scope = c->symbols_used;
    *returns = 0;
    while (!TAKE(c->l,"}")) {
        NEED(!*returns);
        int constant = TAKE(c->l,"const");
        int integral = TAKE(c->l,"int") ? SIGNED_INT : TAKE(c->l,"uint") ? UNSIGNED_INT : 0;
        unsigned width = integral ? 1 : vector_type(c->l);
        NEED(width || !constant);
        if (width) {
            NEED(local(c,width,integral,constant));
        } else NEED(statement(c,returns));
    }
    c->symbols_used = scope;
    c->next = saved;
    return !c->failed;
}

/* Slot zero is the position or color result, others index outputs. */
static int write_result(Compiler *c, unsigned slot) {
    Value result;
    const Varying *out = slot ? c->outputs+slot-1 : NULL;
    unsigned width = out ? out->width : 4, first = out ? out->word : 0;
    unsigned saved = c->next;
    NEED(expression(c,&result) && TAKE(c->l,";"));
    if (result.width == 1) to_float(c,&result);
    if (!c->l->glsl && result.width == 1) {
        /* Cg replicates a scalar assigned to a vector. */
        for (; result.width < width; ++result.width) result.lane[result.width] = result.lane[0];
    }
    NEED(result.width == width);
    for (unsigned i = 0; i < width; ++i)
        move(c,(Reg){c->image->fp ? TEMP : OUTPUT,first+i},result.lane[i]);
    c->next = saved;
    return !c->failed;
}

static int statement(Compiler *c, int *returns) {
    Lexer *l = c->l;
    NEED(++c->depth <= 32);
    *returns = 0;
    Token keyword = l->token;
    if (TAKE(l,"{")) {
        NEED(block(c,returns));
    } else if (l->glsl && (equal(keyword,c->result) || find_output(c,keyword))) {
        unsigned slot = find_output(c,keyword);
        next(l);
        NEED(TAKE(l,"=") && write_result(c,slot));
        c->written |= 1u << slot;
    } else if (TAKE(l,"return")) {
        if (l->glsl) {
            NEED(c->written == (2u<<c->output_count)-1 && TAKE(l,";"));
        } else NEED(write_result(c,0));
        NEED(c->return_count < 64);
        c->returns[c->return_count++] = jump(c,0);
        *returns = 1;
    } else if (TAKE(l,"if") || TAKE(l,"while") || TAKE(l,"for")) {
        /* Save the for update as tokens, then parse it at the latch. */
        int is_for = equal(keyword,(Token){"for",3});
        int loop = !equal(keyword,(Token){"if",2});
        NEED(TAKE(l,"("));
        unsigned outer = c->next, scope = c->symbols_used;
        if (is_for && !TAKE(l,";")) {
            if (TAKE(l,"int")) NEED(local(c,1,1,0));
            else if (TAKE(l,"uint")) NEED(local(c,1,2,0));
            else NEED(assignment(c) && TAKE(l,";"));
        }
        unsigned header = c->image->count, saved = c->next;
        Value a,b;
        NEED(expression(c,&a));
        uint64_t compare = comparison(l);
        NEED(compare && expression(c,&b) && a.width == 1 && b.width == 1);
        if (a.integral && b.integral) {
            /* Reduce to a single less-than bit, which GE and LE negate. */
            int sign = a.integral == SIGNED_INT && b.integral == SIGNED_INT;
            int swap = compare == COMPARE_GT || compare == COMPARE_LE;
            NEED(compare != COMPARE_EQ && compare != COMPARE_NE);
            Reg flag = less_bit(c,swap ? b.lane[0] : a.lane[0],swap ? a.lane[0] : b.lane[0],sign);
            a.lane[0] = unpack_halfword(c,flag,0,0);
            b.lane[0] = literal(c,0);
            compare = compare == COMPARE_GT || compare == COMPARE_LT ? COMPARE_GT : COMPARE_EQ;
        } else {
            to_float(c,&a);
            to_float(c,&b);
        }
        move(c,(Reg){TEMP,4},a.lane[0]);
        move(c,(Reg){TEMP,6},b.lane[0]);
        instruction(c,SCALAR_TEST | compare);
        unsigned skip = jump(c,1);
        c->next = saved;
        Lexer update = {0};
        if (is_for) {
            NEED(TAKE(l,";"));
            update = *l;
            unsigned nested = 0;
            for (;;) {
                NEED(!l->bad && l->token.n);
                if (TAKE(l,"(")) ++nested;
                else if (TAKE(l,")")) {
                    if (!nested) break;
                    --nested;
                } else next(l);
            }
        } else NEED(TAKE(l,")"));
        unsigned before = c->written;
        int yes;
        NEED(statement(c,&yes));
        unsigned then_written = c->written;
        c->written = before; /* A loop may run zero times, an if may be skipped. */
        if (loop) {
            NEED(!yes);
            if (is_for) {
                Lexer after = *l;
                *l = update;
                NEED(assignment(c) && TAKE(l,")"));
                *l = after;
            }
            unsigned back = jump(c,0);
            patch(c,back,header);
            c->next = outer;
            c->symbols_used = scope;
            patch(c,skip,c->image->count);
        } else if (TAKE(l,"else")) {
            unsigned end = yes ? 0 : jump(c,0);
            patch(c,skip,c->image->count);
            int no;
            NEED(statement(c,&no));
            if (!yes) patch(c,end,c->image->count);
            if (!yes) c->written = no ? then_written : c->written & then_written;
            *returns = yes && no;
        } else patch(c,skip,c->image->count);
    } else NEED(assignment(c) && TAKE(l,";"));
    --c->depth;
    return !c->failed;
}

/* The SDK leaves a uniform out of the parameter table and closes the gap in
 * the buffer when the program never reads it. The name of a live uniform
 * occurs again after its declaration, other than as a member or selector. */
static int mentioned(const Lexer *l, Token name) {
    Lexer scan = *l;
    int member = 0;
    while (!scan.bad && scan.token.n) {
        if (!member && equal(scan.token,name)) return 1;
        member = equal(scan.token,(Token){".",1});
        next(&scan);
    }
    return 0;
}

/* The SDK aligns a matrix read by a repeated VDP4 by placing it before all
 * other uniforms. Count the words of those declared from here on. */
static int transforms(const Lexer *l, Token name) {
    Lexer scan = *l;
    while (!scan.bad && scan.token.n) {
        if (!TAKE(&scan,"mul")) { next(&scan); continue; }
        if (TAKE(&scan,"(") && equal(scan.token,name)) return 1;
    }
    return 0;
}

static unsigned later_transforms(const Lexer *l) {
    Lexer scan = *l;
    unsigned words = 0;
    while (!scan.bad && scan.token.n) {
        if (!TAKE(&scan,"uniform")) next(&scan);
        else if (TAKE(&scan,"float4x4") && transforms(&scan,scan.token)) words += 16;
    }
    return words;
}

static int uniform_value(Compiler *c, Token name, unsigned rows) {
    Image *im = c->image;
    int array = rows == 1 && TAKE(c->l,"[");
    if (array) NEED(integer(c->l,&rows) && rows && TAKE(c->l,"]"));
    if (c->drop_unused && !mentioned(c->l,name)) return bind_value(c,name,(Value){0},0);
    unsigned first = im->uniforms, transform = 0;
    if (c->drop_unused && !im->fp) {
        transform = !array && rows == 4 && transforms(c->l,name);
        first = transform ? c->matrix_words : im->uniforms+later_transforms(c->l);
        /* Words of matrices seen so far are already part of uniforms. */
    }
    NEED(im->num < 16 && first+4*rows <= 120);
    NEED(bind_value(c,name,vector(SA,first,array || rows == 1 ? 4 : 0),0));
    if (array) c->symbols[c->symbols_used-1].elements = rows;
    im->params[im->num++] = (Parameter){name,0xe401,rows,first};
    if (transform) c->matrix_words += 16;
    im->uniforms += 4*rows;
    return 1;
}

static int same_varying(const Varying *a, const Varying *b) {
    return a->semantic == b->semantic && a->index == b->index;
}

/* Each vertex attribute occupies four PA words in declaration order. */
static int attribute(Compiler *c, Varying in) {
    Image *im = c->image;
    if (in.semantic == SEMANTIC_POSITION) im->position = in.width;
    if (c->drop_unused && !mentioned(c->l,in.name)) return bind_value(c,in.name,(Value){0},0);
    NEED(in.width && im->num < 16 && im->input_count < MAX_VARYINGS);
    for (unsigned i = 0; i < im->input_count; ++i) NEED(!same_varying(&in,im->inputs+i));
    in.word = 4*im->input_count;
    im->inputs[im->input_count++] = in;
    unsigned flags = 0x400u | in.semantic<<16 | in.index<<24;
    im->params[im->num++] = (Parameter){in.name,flags,1,in.word};
    return bind_value(c,in.name,vector(PA,in.word,in.width),0);
}

static int interpolated(Compiler *c, Varying in) {
    Image *im = c->image;
    if (c->drop_unused && !mentioned(c->l,in.name)) return bind_value(c,in.name,(Value){0},0);
    NEED(in.width && in.semantic != SEMANTIC_POSITION && im->input_count < MAX_VARYINGS);
    for (unsigned i = 0; i < im->input_count; ++i) NEED(!same_varying(&in,im->inputs+i));
    im->inputs[im->input_count++] = in;
    return bind_value(c,in.name,vector(PA,0,in.width),0);
}

/* A lone float2 TEXCOORD0 keeps the compact query and coordinate layouts.
 * Other interfaces give each varying two or four PA words in order. */
static int place_inputs(Compiler *c) {
    Image *im = c->image;
    const Varying *first = im->inputs;
    if (!im->input_count) return 1;
    if (im->input_count == 1 && first->semantic == SEMANTIC_TEXCOORD && !first->index && first->width == 2) {
        c->uv = first->name;
        im->input_count = 0;
        lookup(c,c->uv)->value = vector(PA,4,2);
        return 1;
    }
    if (c->sampler.n) {
        /* The sample coordinate beside one more varying, which the combined
         * query stores in front of the sample. */
        unsigned uv = first->semantic != SEMANTIC_TEXCOORD || first->index || first->width != 2;
        NEED(im->input_count == 2 && im->inputs[uv].semantic == SEMANTIC_TEXCOORD && !im->inputs[uv].index &&
             im->inputs[uv].width == 2 && im->inputs[1-uv].width > 1);
        c->uv = im->inputs[uv].name;
        im->inputs[0] = im->inputs[1-uv];
        im->inputs[0].word = 0;
        lookup(c,im->inputs[0].name)->value = vector(PA,0,im->inputs[0].width);
        im->sample_word = im->inputs[0].width > 2 ? 4 : 2;
        im->input_count = 1;
        im->pa = im->sample_word+4;
        return 1;
    }
    /* Scalars follow the other varyings and take one word each. */
    unsigned word = 0, n = 0;
    Varying sorted[MAX_VARYINGS];
    for (unsigned scalar = 0; scalar < 2; ++scalar)
        for (unsigned i = 0; i < im->input_count; ++i)
            if ((im->inputs[i].width == 1) == scalar) sorted[n++] = im->inputs[i];
    memcpy(im->inputs,sorted,n*sizeof *sorted);
    for (unsigned i = 0; i < im->input_count; ++i) {
        Varying *in = im->inputs+i;
        in->word = word;
        lookup(c,in->name)->value = vector(PA,word,in->width);
        word += in->width > 2 ? 4 : in->width;
    }
    im->pa = word;
    return 1;
}

/* Outputs follow a fixed register order: position, colors, coordinates. */
static int place_outputs(Compiler *c) {
    Image *im = c->image;
    unsigned word = 4;
    for (unsigned slot = 0; slot < 12; ++slot) {
        for (unsigned i = 0; i < c->output_count; ++i) {
            Varying *out = c->outputs+i;
            if (slot != (out->semantic == SEMANTIC_COLOR ? 0u : 2u)+out->index) continue;
            for (unsigned j = 0; j < i; ++j) NEED(!same_varying(out,c->outputs+j));
            out->word = word;
            unsigned width = slot < 2 ? 4 : out->width < 2 ? 2 : out->width;
            word += width;
            if (out->width < 2 && slot >= 2) im->scalar_outputs |= 1u<<(slot-2);
            if (slot < 2) im->color_outputs |= 1u<<slot;
            else im->texcoord_outputs |= ((1u<<(width-1))-1) << 3*(slot-2);
        }
    }
    im->output_words = word;
    return 1;
}

/* COLOR and TEXCOORD may omit index zero. */
static int read_semantic(Lexer *l, Varying *v) {
    static const struct { const char *name; unsigned semantic, count; } kinds[] = {
        {"POSITION",SEMANTIC_POSITION,1},{"COLOR",SEMANTIC_COLOR,2},{"TEXCOORD",SEMANTIC_TEXCOORD,10}
    };
    for (unsigned i = 0; i < sizeof kinds/sizeof *kinds; ++i) {
        size_t n = strlen(kinds[i].name);
        Token t = l->token;
        if (t.n < n || memcmp(t.p,kinds[i].name,n) || t.n > n+1 || (t.n == n+1 && !digit(t.p[n]))) continue;
        v->semantic = kinds[i].semantic;
        v->index = t.n > n ? (unsigned)(t.p[n]-'0') : 0;
        NEED(v->index < kinds[i].count);
        next(l);
        return 1;
    }
    return 0;
}

static int declaration(Compiler *c, int global) {
    Lexer *l = c->l;
    Image *im = c->image;
    Token name = {0};
    if (TAKE(l,"uniform")) {
        if (TAKE(l,"sampler2D")) {
            NEED(im->fp && identifier(l,&c->sampler) && !lookup(c,c->sampler) && TAKE(l,":") && TAKE(l,"TEXUNIT0"));
            if (c->drop_unused && !mentioned(l,c->sampler)) c->sampler = (Token){0};
            return 1;
        }
        unsigned rows = TAKE(l,"float4x4") ? 4 : 1;
        NEED((rows == 4 || TAKE(l,"float4")) && identifier(l,&name));
        return uniform_value(c,name,rows);
    }
    NEED(!global);
    unsigned width = vector_type(l);
    NEED(identifier(l,&name) && TAKE(l,":"));
    Varying in = {name,0,0,width,0};
    return read_semantic(l,&in) && (im->fp ? interpolated(c,in) : attribute(c,in));
}

/* Vulkan GLSL subset. The layout drives resource selection, independent
 * of spelling and declaration order. GXM matrix uniforms use rows. */
typedef struct {
    unsigned index;
    int binding, row_major, std140;
} Layout;

static int layout(Lexer *l, Layout *out) {
    int indexed = 0, set = 0;
    NEED(TAKE(l,"layout") && TAKE(l,"("));
    do {
        if (TAKE(l,"row_major")) {
            NEED(!out->row_major);
            out->row_major = 1;
        } else if (TAKE(l,"std140")) {
            NEED(!out->std140);
            out->std140 = 1;
        } else if (TAKE(l,"set")) {
            NEED(!set && TAKE(l,"=") && TAKE(l,"0"));
            set = 1;
        } else {
            NEED(!indexed);
            indexed = 1;
            out->binding = TAKE(l,"binding");
            NEED((out->binding || TAKE(l,"location")) && TAKE(l,"="));
            NEED(l->token.n == 1 && *l->token.p >= '0' && *l->token.p <= '9');
            size_t start = l->start;
            out->index = (unsigned)(*l->token.p - '0');
            next(l);
            if (l->start == start+1 && l->token.n == 1 && *l->token.p >= '0' && *l->token.p <= '9') {
                NEED(out->index);
                out->index = 10*out->index + (unsigned)(*l->token.p - '0');
                next(l);
            }
        }
    } while (TAKE(l,","));
    return indexed && (out->binding || (!set && !out->std140 && !out->row_major)) && TAKE(l,")");
}

static int glsl_interface(Compiler *c) {
    Lexer *l = c->l;
    Image *im = c->image;
    Token block_name = {0};
    NEED(TAKE(l,"#") && TAKE(l,"version"));
    NEED(l->length-l->start >= 3 && !memcmp(l->s+l->start,"450",3));
    NEED(TAKE(l,"4") && TAKE(l,"5") && TAKE(l,"0"));
    if (!im->fp) c->result = (Token){"gl_Position",11};
    while (equal(l->token,(Token){"layout",6})) {
        Layout loc = {0};
        NEED(layout(l,&loc));
        if (loc.binding) {
            NEED(TAKE(l,"uniform"));
            if (TAKE(l,"sampler2D")) {
                NEED(im->fp && !loc.index && !loc.row_major && !loc.std140);
                NEED(identifier(l,&c->sampler) && !lookup(c,c->sampler) && !equal(c->sampler,c->result));
            } else {
                /* Without a sampler, a fragment block may also use binding 0. */
                NEED((loc.index == 16+im->fp || (im->fp && !loc.index && !c->sampler.n)) &&
                     identifier(l,&block_name) && TAKE(l,"{"));
                do {
                    int row = TAKE(l,"layout");
                    if (row) NEED(TAKE(l,"(") && TAKE(l,"row_major") && TAKE(l,")"));
                    unsigned rows = TAKE(l,"mat4") ? 4 : 1;
                    NEED(rows == 4 ? loc.row_major || row : !row && TAKE(l,"vec4"));
                    Token name = {0};
                    NEED(identifier(l,&name) && uniform_value(c,name,rows) && TAKE(l,";"));
                } while (!TAKE(l,"}"));
                if (!equal(l->token,(Token){";",1})) {
                    NEED(identifier(l,&c->instance) && !lookup(c,c->instance));
                }
            }
        } else {
            int input = TAKE(l,"in");
            NEED(input || TAKE(l,"out"));
            unsigned width = vector_type(l);
            Token name = {0};
            NEED(identifier(l,&name) && !lookup(c,name) && !equal(name,c->sampler));
            Varying v = {name,loc.index < 2 ? SEMANTIC_COLOR : SEMANTIC_TEXCOORD,
                         loc.index < 2 ? loc.index : loc.index-2,width,0};
            NEED(loc.index < 12);
            if (input && !im->fp) {
                /* Locations carry no semantic in the vertex stage. Vectors of
                 * four after the position are colors, others coordinates. */
                v.semantic = !loc.index ? SEMANTIC_POSITION : width == 4 ? SEMANTIC_COLOR : SEMANTIC_TEXCOORD;
                v.index = 0;
                for (unsigned i = 0; i < im->input_count; ++i)
                    v.index += v.semantic != SEMANTIC_POSITION && im->inputs[i].semantic == v.semantic;
                NEED(v.index < (v.semantic == SEMANTIC_COLOR ? 2u : 10u) && attribute(c,v));
            } else if (input) {
                NEED(interpolated(c,v));
            } else if (im->fp) {
                NEED(!c->result.n && !loc.index && width == 4);
                c->result = name;
            } else {
                NEED(width && c->output_count < MAX_VARYINGS && (loc.index >= 2 || width == 4));
                c->outputs[c->output_count++] = v;
            }
        }
        NEED(TAKE(l,";"));
    }
    NEED(c->result.n && (im->fp || im->position));
    NEED(TAKE(l,"void") && TAKE(l,"main") && TAKE(l,"(") && TAKE(l,")") && TAKE(l,"{"));
    return 1;
}

/* Probe a copy of the body cursor. A failed match leaves the general
 * expression and control-flow parser at the first statement. */
static int glsl_fast(Compiler *c, Shader *s) {
    Lexer copy = *c->l;
    Lexer *l = &copy;
    const Image *im = c->image;
    s->fragment = im->fp;
    for (unsigned i = 0; i < c->symbols_used; ++i) NEED(!c->symbols[i].elements);
    NEED(match(l,c->result) && TAKE(l,"="));
    if (im->fp) {
        NEED(c->sampler.n && c->uv.n && im->num <= 2);
        s->uv = c->uv;
        s->sampler = c->sampler;
        NEED(TAKE(l,"texture") && TAKE(l,"(") && match(l,s->sampler) && TAKE(l,",") && match(l,s->uv) && TAKE(l,")"));
        for (unsigned i = 0; i < im->num; ++i) {
            NEED(im->params[i].count == 1 && (i ? TAKE(l,"+") : TAKE(l,"*")));
            s->color[s->colors++] = im->params[i].name;
            NEED(match(l,im->params[i].name));
        }
    } else {
        NEED(im->position == 4 && !im->inputs[0].word && im->inputs[0].semantic == SEMANTIC_POSITION &&
             im->input_count < 3 && c->output_count+1 == im->input_count);
        if (c->output_count) {
            const Varying *in = im->inputs+1, *out = c->outputs;
            NEED(in->semantic == SEMANTIC_TEXCOORD && in->width == 2 && same_varying(in,out) && out->width == 2);
            c->uv = in->name;
        }
        for (unsigned i = 0; i < im->num; ++i) {
            const Parameter *p = &im->params[i];
            if (p->flags == 0xb0400) s->position = p->name;
            else if (p->flags&1) {
                NEED(p->count == 4 && !s->matrix.n);
                s->matrix = p->name;
            }
        }
        if (s->matrix.n) NEED(match(l,s->matrix) && TAKE(l,"*"));
        NEED(match(l,s->position));
        if (c->uv.n) {
            s->uv = c->uv;
            NEED(TAKE(l,";") && match(l,c->outputs[0].name) && TAKE(l,"=") && match(l,s->uv));
        }
    }
    return TAKE(l,";") && TAKE(l,"}") && !l->bad && !l->token.n;
}

static void optimized(const Shader *s, Image *im);

/* Choose a single PA layout before parsing the first expression. When
 * any lookup computes coordinates, lower every read of unit 0 to SMP. */
static int prepare_sampler(Compiler *c) {
    if (!c->sampler.n) {
        if (c->uv.n) lookup(c,c->uv)->value = vector(PA,0,2);
        return 1;
    }
    Lexer scan = *c->l;
    while (!scan.bad && scan.token.n) {
        if (scan.glsl ? TAKE(&scan,"texture") : TAKE(&scan,"tex2D")) {
            NEED(TAKE(&scan,"(") && match(&scan,c->sampler) && TAKE(&scan,","));
            if (!match(&scan,c->uv) || !TAKE(&scan,")")) {
                NEED(c->image->uniforms <= 116 && !c->image->sample_word);
                c->image->dependent = 1;
                if (c->uv.n) lookup(c,c->uv)->value = vector(PA,0,2);
                return 1;
            }
        } else next(&scan);
    }
    instruction(c,NOP_NOSCHED);
    return 1;
}

#include "compiler/compact.h"
#include "compiler/color.h"
#include "compiler/matrix.h"
#include "compiler/pairs.h"
#include "compiler/inputs.h"
#include "compiler/branches.h"

static int output_struct(Compiler *c, Token *structure) {
    Lexer *l = c->l;
    NEED(identifier(l,structure) && TAKE(l,"{"));
    while (!TAKE(l,"}")) {
        Varying out = {0};
        out.width = vector_type(l);
        NEED(out.width && identifier(l,&out.name) && !find_output(c,out.name) && !equal(out.name,c->result) &&
             TAKE(l,":") && read_semantic(l,&out) && TAKE(l,";"));
        if (out.semantic == SEMANTIC_POSITION) {
            NEED(!c->result.n && out.width == 4);
            c->result = out.name;
        } else {
            NEED(c->output_count < MAX_VARYINGS && (out.semantic != SEMANTIC_COLOR || out.width == 4));
            c->outputs[c->output_count++] = out;
        }
    }
    return c->result.n && TAKE(l,";");
}

/* Locals and whole-field assignments, ending in a return of the struct. */
static int struct_body(Compiler *c, Token structure) {
    Lexer *l = c->l;
    Token object = {0}, position = c->result;
    NEED(place_outputs(c));
    unsigned count = c->output_count;
    NEED(TAKE(l,"{") && match(l,structure) && identifier(l,&object) && !lookup(c,object) && TAKE(l,";"));
    while (!TAKE(l,"return")) {
        int constant = TAKE(l,"const");
        unsigned width = vector_type(l);
        NEED(width || !constant);
        if (width) {
            NEED(local(c,width,0,constant));
            continue;
        }
        NEED(match(l,object) && TAKE(l,"."));
        unsigned slot = 0;
        if (!equal(l->token,position)) {
            while (slot < count && !equal(l->token,c->outputs[slot].name)) ++slot;
            NEED(slot++ < count);
        }
        next(l);
        NEED(TAKE(l,"=") && write_result(c,slot));
        c->written |= 1u<<slot;
    }
    return c->written == (2u<<count)-1 && match(l,object) && TAKE(l,";") && TAKE(l,"}");
}

static int general(Lexer *l, Image *im, int drop_unused) {
    Compiler state = {0};
    Compiler *c = &state;
    c->drop_unused = drop_unused;
    c->l = l;
    c->image = im;
    c->next = im->temps = 8;
    im->v15 = 1;
    instruction(c,PHASE);
    next(l);
    if (l->glsl) {
        NEED(glsl_interface(c));
        Shader fast = {0};
        NEED(!im->fp || place_inputs(c));
        if (glsl_fast(c,&fast)) {
            *im = (Image){0};
            im->fp = fast.fragment;
            optimized(&fast,im);
            return 1;
        }
        NEED(place_outputs(c) && (!im->fp || prepare_sampler(c)));
        int returns;
        NEED(block(c,&returns) && c->written == (2u<<c->output_count)-1);
        for (unsigned i = 0; i < c->return_count; ++i) patch(c,c->returns[i],im->count);
    } else {
        Token structure = {0};
        for (;;) {
            if (!im->fp && !structure.n && TAKE(l,"struct")) NEED(output_struct(c,&structure));
            else if (equal(l->token,(Token){"uniform",7})) NEED(declaration(c,1) && TAKE(l,";"));
            else break;
        }
        NEED(structure.n ? match(l,structure) : (TAKE(l,"float4") || (im->fp && TAKE(l,"half4"))));
        NEED(TAKE(l,"main") && TAKE(l,"("));
        if (!TAKE(l,")")) {
            do { NEED(declaration(c,0)); } while (TAKE(l,","));
            NEED(TAKE(l,")"));
        }
        NEED(im->fp || im->position);
        if (structure.n) {
            NEED(struct_body(c,structure));
        } else {
            NEED(TAKE(l,":") && (im->fp ? (TAKE(l,"COLOR") || TAKE(l,"COLOR0")) : TAKE(l,"POSITION")));
            NEED(TAKE(l,"{") && place_outputs(c) && (!im->fp || (place_inputs(c) && prepare_sampler(c))));
            int returns;
            NEED(block(c,&returns) && returns && c->return_count);
            /* Fall through from the last return, redirect earlier ones. */
            --im->count;
            for (unsigned i = 0; i+1 < c->return_count; ++i) patch(c,c->returns[i],im->count);
        }
    }
    NEED(!l->bad && !l->token.n && !c->failed);
    if (im->fp) {
        NEED(!im->iterator || !c->sampler.n || im->query);
        if (im->query) im->params[im->num++] = (Parameter){c->sampler,0x10402u,1,0};
        if (im->input_count) im->iterator = 1;
        else im->pa = im->dependent || !im->query ? (im->iterator || im->dependent ? 2 : 0) : im->iterator ? 8 : 4;
        instruction(c,PACK_RESULT);
    } else {
        im->pa = 4*im->input_count;
        schedule_matrix_chain(c);
        instruction(c,EMIT_VERTEX);
    }
    im->flags = im->fp ? (im->dependent ? 0x181005 : im->query ? (im->sample_word ? 0x181805 : 0x180805) : 0x181001) : 0x190000;
    return !c->failed;
}
static void optimized(const Shader *s, Image *im) {
    im->count = lower(s,im->code);
    Parameter *params = im->params;
    unsigned uv = s->uv.n != 0, fp = s->fragment;
    unsigned uniforms = fp ? 4*s->colors : s->matrix.n ? 16 : 0;
    unsigned num = 0;
    if (fp) {
        for (unsigned i = 0; i < s->colors; ++i)
            params[num++] = (Parameter){s->color[i],0xe401,1,4*i};
        params[num++] = (Parameter){s->sampler,uniforms ? 0x10402u : 0x20402u,1,0};
    } else {
        params[num++] = (Parameter){s->position,0xb0400,1,0};
        if (uv) params[num++] = (Parameter){s->uv,0xe0400,1,4};
        if (uniforms) params[num++] = (Parameter){s->matrix,0xe401,4,0};
    }
    /* GXP 1.5 adds the sampler query table offset at 0x98. */
    unsigned v15 = fp || (uv && uniforms);
    im->num = num;
    im->uniforms = uniforms;
    im->v15 = v15;
    im->position = 4;
    im->uv = !fp && uv;
    im->query = fp;
    im->packed = fp && !uniforms;
    im->pa = fp ? (uniforms ? 4 : 2) : (uv ? 8 : 4);
    im->flags = fp ? 0x180801u | (s->colors ? 4u : 0) | (s->colors == 2 ? 0x1000u : 0)
                   : v15 ? 0x190000 : 0x90000;
}

/* GXP identifiers use Fletcher-32 on little-endian words. Each input
 * ends on a word boundary, including an odd-length source or name. */
static uint32_t gxp_fletcher(uint32_t state, const void *data, size_t bytes) {
    const uint8_t *p = data;
    uint32_t a = state & 65535u, b = state >> 16;
    while (bytes) {
        unsigned word = *p++;
        if (--bytes) {
            word |= (unsigned)*p++ << 8;
            --bytes;
        }
        a += word;
        a = (a & 65535u) + (a >> 16);
        b += a;
        b = (b & 65535u) + (b >> 16);
    }
    return a | (b << 16);
}

static uint32_t cg_source_id(const char *source, size_t length, const char *name) {
    /* Six default option words and optimization level 3. */
    static const uint8_t options[28] = { [4] = 1, [24] = 3 };
    uint32_t id = gxp_fletcher(0xdeadbabeu,source,length);
    id = gxp_fletcher(id,name,strlen(name));
    id = gxp_fletcher(id,options,sizeof options);
    return gxp_fletcher(id,"main",4);
}

static unsigned varying_lanes(const Varying *in) {
    return in->width == 1 ? 0 : in->width == 2 ? 1 : 3;
}

/* First word of a fragment input descriptor, see docs/GXP_FORMAT.md. */
static uint32_t varying_word(const Image *im, unsigned i) {
    const Varying *in = im->inputs+i;
    return 0x0c00000fu | (i+1 == im->input_count ? 0x02000000u : 0) | varying_lanes(in)<<22 |
           (in->semantic == SEMANTIC_COLOR ? 0x10a000u : 0) | in->index<<12;
}

static GxpResult emit(const Image *im, uint8_t *p, size_t capacity, size_t *size, int sdk_header) {
    const uint64_t *code = im->code;
    const Parameter *params = im->params;
    unsigned count = im->count, num = im->num, uniforms = im->uniforms;
    unsigned fp = im->fp, uv = im->uv, v15 = im->v15;
    unsigned vary = v15 ? 0x9c : 0x98;
    unsigned dependent = 4*im->dependent, extra = dependent + im->literal_count;
    int combined = im->query && !dependent && (im->input_count || (im->iterator && im->pa == 6));
    unsigned descriptors = fp && im->input_count ? im->input_count :
                           im->iterator && im->query && !dependent && !combined ? 2 :
                           im->uniform_output ? 0 : 1;
    unsigned primary = vary + (fp ? 24+16*descriptors : 36);
    /* Large fragment blocks are addressed through the default buffer.
     * sa0 holds the address, sa2..5 the sampler, followed by literals. */
    unsigned base = im->uniform_base, loads = im->load_count;
    int early_selector = im->projection_pack && !im->staged_xy && loads > 4+2*LOAD_BATCH;
    unsigned prefix = early_selector ? 4 : im->load_prefix;
    unsigned batches = (loads-prefix+LOAD_BATCH-1)/LOAD_BATCH;
    unsigned secondary = primary-4, secondary_count = loads ? loads+batches+(prefix != 0)+im->predicate_count+1+(im->staged_xy != 0) :
                               im->predicate_count ? im->predicate_count + !im->secondary_has_end : 0;
    /* Short lighting programs drain their return load and end on VPCK. */
    if (loads && im->secondary_has_end) secondary_count = loads+3+im->predicate_count;
    primary += 8*secondary_count;
    unsigned literals = primary + 8*count;
    unsigned literal_count = im->literal_count+im->literal_one;
    unsigned samplers = literals + 8*literal_count;
    unsigned containers = samplers + 4*dependent;
    unsigned parameters = containers + (uniforms ? 8 : 0) + (extra ? 8 : 0);
    unsigned queries = parameters + 16*num;
    unsigned names = queries + (im->query ? 32 : 0);
    unsigned end = names;
    for (unsigned i = 0; i < num; ++i) end += (unsigned)params[i].name.n+1;
    *size = (end+3u) & ~3u;
    if (capacity < *size) return GXP_INSUFFICIENT_STORAGE;
    memset(p,0,*size);
    put(p,0,0x505847);
    put(p,4,sdk_header ? 0x03500501 : v15 ? 0x03000501 : 0x01650401);
    put(p,8,end);
    put(p,0x14,im->flags);
    if (uniforms) put(p,0x18,base ? 0x20000000 : 0x10000000);
    put(p,0x1c,dependent ? 2 : im->query);
    put(p,0x24,num);
    put(p,0x28,parameters-0x28);
    put(p,0x2c,vary-0x2c);
    put(p,0x30,im->pa | (((base ? im->loaded_words+base : uniforms+extra)+im->mask_words) << 16));
    put(p,0x34,im->exact_temps ? im->temps : (im->temps+1u) & ~1u);
    put(p,0x38,1u << 16);
    put(p,0x3c,count);
    put(p,0x40,primary-0x40);
    put(p,0x44,secondary_count);
    put(p,0x48,secondary-0x48);
    unsigned cursor = secondary;
    for (unsigned i = 0; i < loads; ++i) {
        /* Alternate independent batches between DRC0 and DRC1. Drain
         * the older batch before reusing its counter. The staged XY
         * words are copied after the first wait and before reuse. */
        unsigned batch = i < prefix ? 0 : (i-prefix)/LOAD_BATCH + (prefix != 0);
        if (prefix && i == prefix) {
            put(p,cursor+4,0xf9200000u);
            cursor += 8;
        }
        if (im->staged_xy && i == prefix) {
            for (unsigned k = 2; k-- > 0;) {
                uint64_t copy = UINT64_C(0x5081000aa0000000) |
                                ((im->staged_xy+k)<<21) | ((im->loads[1].dst+k)<<7);
                put(p,cursor,(uint32_t)copy);
                put(p,cursor+4,(uint32_t)(copy>>32));
                cursor += 8;
            }
        }
        if (i >= prefix && batch >= 2u+(prefix != 0) && (i-prefix)%LOAD_BATCH == 0) {
            put(p,cursor+4,0xf9200000u | (batch&1));
            cursor += 8;
        }
        /* Bring the selector and a spare vector into the initial
         * batch. Drain DRC0 before the final DRC1 load, whose NoSched
         * protects the first mask producer in place of a separate NOP. */
        unsigned slot = i;
        if (early_selector) {
            if (i == 2) slot = 1+LOAD_BATCH;
            else if (i == 3) slot = loads-1;
            else if (i == 3+LOAD_BATCH) slot = loads-3;
            else if (i >= 4 && i < loads-1) slot = i-2;
            else if (i == loads-1) {
                slot = loads-2;
                put(p,cursor+4,0xf9200000u);
                cursor += 8;
            }
        }
        uint64_t load = UINT64_C(0xe8830084a0000000) | ((uint64_t)(batch&1)<<32) |
                        ((uint64_t)(im->loads[slot].width-1)<<44) |
                        ((uint64_t)im->loads[slot].dst<<21) |
                        ((uint64_t)im->loads[slot].offset<<7) | ((uint64_t)(i+1 == loads)<<54);
        put(p,cursor,(uint32_t)load);
        put(p,cursor+4,(uint32_t)(load>>32));
        cursor += 8;
    }
    /* A selector in the first completed batch can feed all masks
     * while unrelated vectors are in flight. The split projection
     * schedule either drains DRC0 early or leaves its primary-only
     * loads to complete at the end of the secondary program. */
    unsigned pending = early_selector || im->staged_xy || batches < 2 ? 1 : 2;
    if (im->secondary_has_end) pending = 0;
    for (unsigned i = 0; i <= im->predicate_count; ++i) {
        if (i == (im->overlap_masks ? im->predicate_count : 0)) {
            for (unsigned j = batches >= pending ? batches-pending : 0; j < batches; ++j) {
                put(p,cursor+4,0xf9200000u | ((j+(prefix != 0))&1));
                cursor += 8;
            }
        }
        if (i == im->predicate_count) break;
        put(p,cursor,(uint32_t)im->predicates[i]);
        put(p,cursor+4,(uint32_t)(im->predicates[i]>>32));
        cursor += 8;
    }
    if (secondary_count && !im->secondary_has_end) put(p,cursor+4,0xf8040140); /* NOP end */
    put(p,0x4c,primary-4-0x4c);
    put(p,0x5c,base ? base : extra);
    put(p,0x64,uniforms);
    put(p,0x6c,sdk_header ? 13276u << 4 : v15 ? 0x33a90 : 0x2df30);
    const unsigned empty[] = {0x68,0x74,0x84,0x8c,0x94};
    for (unsigned i = 0; i < sizeof empty / sizeof *empty; ++i)
        put(p,empty[i],containers-empty[i]);
    if (sdk_header) put(p,0x68,samplers-0x68);
    put(p,0x7c,parameters-0x7c);
    if (extra) {
        unsigned row = containers + (uniforms && !base ? 8 : 0);
        put(p,row,19);
        put(p,row+4,base ? base << 16 : uniforms | (extra << 16));
        put(p,0x70,literal_count);
        put(p,0x74,literals-0x74);
        if (im->literal_one) {
            put(p,literals,1);
            put(p,literals+4,im->head_literal);
            literals += 8;
        }
        for (unsigned i = 0; i < im->literal_count; ++i) {
            put(p,literals+8*i,(base ? 2 : 0)+dependent+i);
            put(p,literals+8*i+4,im->literals[i]);
        }
        put(p,0x80,dependent);
        put(p,0x84,samplers-0x84);
        for (unsigned i = 0; i < dependent; ++i) put(p,samplers+4*i,i | ((i+(base ? 2 : 0)) << 16));
    }
    put(p,0x90,(unsigned)(uniforms && !base) + (unsigned)!!extra);
    if (base) {
        put(p,0x78,1);
        put(p,0x7c,parameters-8-0x7c);
        put(p,parameters-8,14);
        put(p,parameters-4,0xfffffffcu);
    } else if (uniforms) {
        put(p,containers,14);
        put(p,containers+4,uniforms << 16);
    }
    if (fp) {
        put(p,vary+8,0x04010000);
        put(p,vary+16,4);
        if (im->query) {
            put(p,0x98,queries-0x98);
            put(p,queries,im->packed ? 0x302 : 0x301);
        }
        if (im->query && !dependent) {
            put(p,vary+12,0x10000+descriptors);
            put(p,vary+20,!combined ? 0xf900 : im->input_count ? (varying_word(im,0)&~0xfu) | 0x900 : 0x0e400900);
            put(p,vary+28,im->packed ? 0x40 : !combined ? 0xc0 : im->input_count ? 0xc0 | varying_lanes(im->inputs)<<4 : 0xd0);
            put(p,vary+32,im->packed ? 0x20 : 0x30);
            if (descriptors == 2) {
                put(p,vary+36,im->pa == 5 ? 0x0e00000f : 0x0e40000f);
                put(p,vary+44,im->pa == 5 ? 0 : 0x30);
            }
        } else if (im->input_count) {
            put(p,vary+12,im->input_count);
            for (unsigned i = 0; i < im->input_count; ++i) {
                put(p,vary+20+16*i,varying_word(im,i));
                put(p,vary+28+16*i,varying_lanes(im->inputs+i)<<4);
            }
        } else if (im->iterator) {
            put(p,vary+12,1);
            put(p,vary+20,im->pa == 4 ? 0x0e00000f : 0x0e40000f);
            put(p,vary+28,im->pa == 4 ? 0 : 0x10);
        }
    } else {
        uint64_t mask = uv ? 0x3f : im->input_count ? 0 : (1u << im->position)-1;
        for (unsigned i = 0; i < im->input_count; ++i)
            mask |= (uint64_t)((1u<<im->inputs[i].width)-1) << im->inputs[i].word;
        if (sdk_header && im->live_inputs) mask = im->input_mask;
        unsigned words = im->output_words ? im->output_words : uv ? 6 : 4;
        put(p,vary,(uint32_t)mask);
        put(p,vary+4,(uint32_t)(mask>>32));
        put(p,vary+16,words<<24 | 0x1000 | (im->color_outputs&1)<<11 | (im->color_outputs&2)<<9);
        put(p,vary+20,uv ? 1 : im->texcoord_outputs);
    }
    for (unsigned i = 0; i < count; ++i) {
        put(p,primary+8*i,(uint32_t)code[i]);
        put(p,primary+8*i+4,(uint32_t)(code[i] >> 32));
    }
    for (unsigned i = 0; i < num; ++i) {
        unsigned off = parameters + 16*i;
        put(p,off,names-off);
        put(p,off+4,params[i].flags);
        put(p,off+8,params[i].count);
        put(p,off+12,params[i].resource);
        memcpy(p+names,params[i].name.p,params[i].name.n);
        names += (unsigned)params[i].name.n+1;
    }
    return GXP_SUCCESS;
}

/* The SDK lists attributes before uniforms and leaves out unread ones. */
static void sdk_parameters(Image *im) {
    Parameter sorted[sizeof im->params/sizeof *im->params];
    unsigned n = 0;
    for (unsigned uniform = 0; uniform < 2; ++uniform) {
        for (unsigned i = 0; i < im->num; ++i) {
            const Parameter *p = im->params+i;
            if ((p->flags&1) != uniform) continue;
            if (!uniform && im->live_inputs && !(im->input_mask>>p->resource&15)) continue;
            sorted[n++] = *p;
        }
    }
    memcpy(im->params,sorted,n*sizeof *sorted);
    im->num = n;
    if (im->live_inputs && !im->input_mask) im->pa = 0;
}

static GxpResult compile_source(int extended_only, int is_glsl, const char *name, GxpStage stage, const char *source, size_t length,
                         void *output, size_t capacity, size_t *size, size_t *error_offset) {
    if (size) *size = 0;
    if (error_offset) *error_offset = 0;
    if (!source || !size || (!output && capacity) ||
        (stage != GXP_STAGE_VERTEX && stage != GXP_STAGE_FRAGMENT)) return GXP_INVALID_ARGUMENT;
    if (length > 1048576) return GXP_INVALID_SIZE;
    const char *nul = memchr(source,0,length);
    Lexer l = {0};
    Shader s = {0};
    l.s = source;
    l.length = length;
    s.fragment = stage == GXP_STAGE_FRAGMENT;
    Image im = {0};
    im.fp = s.fragment;
    if (!nul && !is_glsl && parse(&l,&s)) {
        optimized(&s,&im);
    } else {
        size_t first = l.start;
        l = (Lexer){0};
        l.s = source;
        l.length = length;
        l.glsl = is_glsl;
        if (nul || !general(&l,&im,name != NULL)) {
            if (error_offset) *error_offset = nul ? (size_t)(nul-source) : first > l.start ? first : l.start;
            return GXP_UNSUPPORTED_SOURCE;
        }
    }
    if (!schedule_general(&im) && im.fp && !im.input_count && !im.dependent && !im.uniform_base &&
        !schedule_select(&im)) schedule_color(&im);
    if (name && !im.fp && !im.v15) {
        im.v15 = 1;
        im.flags |= 0x100000;
    }
    if (name && im.query && !im.iterator && !im.dependent) im.flags &= ~0x1000u;
    if (im.fp && im.dependent) {
        compact_fragment(&im);
        /* Leave the primary output open for the GXM fragment patcher,
         * as in the SDK's F32-to-F16 output pack. */
        if (im.count && im.code[im.count-1] == PACK_RESULT)
            im.code[im.count-1] = UINT64_C(0x40800d7e00198002);
    }
    if (extended_only && !im.extended && !im.dependent) return GXP_UNSUPPORTED_SOURCE;
    if (name && !im.fp) sdk_parameters(&im);
    GxpResult status = emit(&im,output,capacity,size,name != NULL);
    if (status == GXP_SUCCESS && name) {
        uint8_t *p = output;
        /* Both identifier fields are zero during the binary checksum. */
        put(p,0x0c,gxp_fletcher(0xffffffffu,p,*size));
        put(p,0x10,cg_source_id(source,length,name));
    }
    return status;
}

GxpResult gxp_compile_extended_source(int glsl, GxpStage stage, const char *source, size_t length,
                                      void *output, size_t capacity, size_t *size) {
    return compile_source(1,glsl,NULL,stage,source,length,output,capacity,size,NULL);
}

GxpResult gxp_compile_cg(GxpStage stage, const char *source, size_t length,
                         void *output, size_t capacity, size_t *size, size_t *error_offset) {
    return compile_source(0,0,NULL,stage,source,length,output,capacity,size,error_offset);
}

GxpResult gxp_compile_cg_named(GxpStage stage, const char *source, size_t length,
                               const char *source_name, void *output, size_t capacity,
                               size_t *size, size_t *error_offset) {
    if (!source_name || !*source_name) {
        if (size) *size = 0;
        if (error_offset) *error_offset = 0;
        return GXP_INVALID_ARGUMENT;
    }
    return compile_source(0,0,source_name,stage,source,length,output,capacity,size,error_offset);
}

GxpResult gxp_compile_glsl(GxpStage stage, const char *source, size_t length,
                           void *output, size_t capacity, size_t *size, size_t *error_offset) {
    return compile_source(0,1,NULL,stage,source,length,output,capacity,size,error_offset);
}
