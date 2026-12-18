/* Allocation-free Cg subset for embedded use. The parser resolves identifiers
 * before the emitter assigns PA, SA and internal registers. */
#include <gxp.h>
#include <string.h>

typedef struct { const char *p; size_t n; } Token;
typedef struct {
    const char *s;
    size_t length, pos, start;
    Token token;
    int bad;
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
        "float","float2","float3","float4","float4x4","sampler2D","uniform",
        "return","struct","main","mul","tex2D","if","else","while","for","void"
    };
    NEED(!l->bad && !t->n && l->token.n && l->token.n <= 127 && letter(*l->token.p));
    for (size_t i = 0; i < sizeof reserved / sizeof *reserved; ++i)
        NEED(!equal(l->token,(Token){reserved[i],strlen(reserved[i])}));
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
static uint64_t load_vector(unsigned internal, unsigned sa, unsigned word) {
    return UINT64_C(0x40800dbcaf998000) | ((uint64_t)internal << 21) |
           (sa ? UINT64_C(0x0040000050000000) : 0) | (word << 7) | (word+2);
}

static unsigned lower(const Shader *s, uint64_t code[6]) {
    unsigned n = 0;
    code[n++] = UINT64_C(0xfa44070000000000); /* PHAS */
    if (!s->fragment) {
        if (s->matrix.n) {
            code[n++] = s->uv.n ? UINT64_C(0x38800d2183080080) /* VMOV o4.xy,pa4 */
                                : UINT64_C(0xf800094000000000);
            code[n++] = load_vector(0,0,0);
            code[n++] = UINT64_C(0x18903081c011a200); /* VDP4 o0,sa0,i0 repeat 3 */
        } else {
            unsigned repeat = s->uv.n ? 2 : 1;
            code[n++] = UINT64_C(0x3880052183000000) | ((uint64_t)repeat << 44);
        }
        code[n++] = UINT64_C(0xfb275000a0200000); /* EMIT */
    } else if (s->colors) {
        code[n++] = UINT64_C(0xf800094000000000); /* NOP nosched */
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

typedef struct { Token name; unsigned flags, count, resource; } Parameter;

static GxpResult emit(const Shader *s, uint8_t *p, size_t capacity, size_t *size) {
    uint64_t code[6];
    unsigned count = lower(s,code);
    unsigned uv = s->uv.n != 0, fp = s->fragment;
    unsigned uniforms = fp ? 4*s->colors : s->matrix.n ? 16 : 0;
    Parameter params[3];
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
    unsigned vary = v15 ? 0x9c : 0x98;
    unsigned primary = vary + (fp ? 40 : 36);
    unsigned containers = primary + 8*count;
    unsigned parameters = containers + (uniforms ? 8 : 0);
    unsigned queries = parameters + 16*num;
    unsigned names = queries + (fp ? 32 : 0);
    unsigned end = names;
    for (unsigned i = 0; i < num; ++i) end += (unsigned)params[i].name.n+1;
    *size = (end+3u) & ~3u;
    if (capacity < *size) return GXP_INSUFFICIENT_STORAGE;
    memset(p,0,*size);
    put(p,0,0x505847);
    put(p,4,v15 ? 0x03000501 : 0x01650401);
    put(p,8,end);
    put(p,0x14,fp ? 0x180801u | (s->colors ? 4u : 0) | (s->colors == 2 ? 0x1000u : 0)
                  : v15 ? 0x190000 : 0x90000);
    if (uniforms) put(p,0x18,0x10000000);
    put(p,0x1c,fp);
    put(p,0x24,num);
    put(p,0x28,parameters-0x28);
    put(p,0x2c,vary-0x2c);
    unsigned pa = fp ? (uniforms ? 4 : 2) : (uv ? 8 : 4);
    put(p,0x30,pa | (uniforms << 16));
    put(p,0x38,1u << 16);
    put(p,0x3c,count);
    put(p,0x40,primary-0x40);
    put(p,0x48,primary-4-0x48);
    put(p,0x4c,primary-4-0x4c);
    put(p,0x64,uniforms);
    put(p,0x6c,v15 ? 0x33a90 : 0x2df30);
    const unsigned empty[] = {0x68,0x74,0x84,0x8c,0x94};
    for (unsigned i = 0; i < sizeof empty / sizeof *empty; ++i)
        put(p,empty[i],containers-empty[i]);
    put(p,0x7c,parameters-0x7c);
    if (uniforms) {
        put(p,0x90,1);
        put(p,containers,14);
        put(p,containers+4,uniforms << 16);
    }
    if (fp) {
        put(p,0x98,queries-0x98);
        put(p,vary+8,0x04010000);
        put(p,vary+12,0x10001);
        put(p,vary+16,4);
        put(p,vary+20,0xf900);
        put(p,vary+28,(pa-1) << 6);
        put(p,vary+32,uniforms ? 0x30 : 0x20);
        put(p,queries,uniforms ? 0x301 : 0x302);
    } else {
        put(p,vary,uv ? 0x3f : 0xf);
        put(p,vary+16,uv ? 0x06001000 : 0x04001000);
        put(p,vary+20,uv);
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

GxpResult gxp_compile_cg(GxpStage stage, const char *source, size_t length,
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
    if (nul || !parse(&l,&s)) {
        if (error_offset) *error_offset = nul ? (size_t)(nul-source) : l.start;
        return GXP_UNSUPPORTED_SOURCE;
    }
    return emit(&s,output,capacity,size);
}
