#include "terms.h"
#include <string.h>

/* Registers of the program interface and the tables of the GXP file about it. */

enum { UNIFORM_WORDS = 124, POOL_ALIGNMENT = 2 };

typedef struct { const char *name; uint8_t code; } Semantic;
static const Semantic vertex_semantics[] = {
    {"ATTR",1},{"BCOL",2},{"BINORMAL",3},{"BLENDINDICES",4},{"BLENDWEIGHT",5},{"COLOR",6},{"COL",6},{"DIFFUSE",7},{"FOGCOORD",8},
    {"NORMAL",9},{"PSIZE",10},{"POSITION",11},{"HPOS",11},{"SPECULAR",12},{"TANGENT",13},{"TEXCOORD",14},{"TEX",14}};
enum { SEM_POSITION, SEM_COLOR, SEM_FOG, SEM_TEXCOORD, SEM_PSIZE, SEM_CLIP, SEM_WINDOW, SEM_DEPTH, SEM_TARGET };
static const Semantic varying_semantics[] = {
    {"POSITION",SEM_POSITION},{"HPOS",SEM_POSITION},{"COLOR",SEM_COLOR},{"COL",SEM_COLOR},{"FOG",SEM_FOG},{"FOGC",SEM_FOG},
    {"TEXCOORD",SEM_TEXCOORD},{"TEX",SEM_TEXCOORD},{"PSIZE",SEM_PSIZE},{"PSIZ",SEM_PSIZE},{"CLP",SEM_CLIP},{"WPOS",SEM_WINDOW},{"DEPTH",SEM_DEPTH},
    {"FRAGCOLOR",SEM_TARGET}};

/* Letters in any case with a number behind them. */
static int find_semantic(const Semantic *table, unsigned count, const Name *name, unsigned *code, unsigned *index) {
    size_t letters = name->length;
    unsigned number = 0, scale = 1;
    while (letters && name->text[letters-1] >= '0' && name->text[letters-1] <= '9' && scale <= 1000) {
        number += (unsigned)(name->text[--letters]-'0')*scale;
        scale *= 10;
    }
    for (unsigned i = 0; i < count; ++i) {
        size_t k = 0;
        for (; k < letters && table[i].name[k]; ++k) {
            char c = name->text[k];
            if (c >= 'a' && c <= 'z') c = (char)(c-'a'+'A');
            if (c != table[i].name[k]) break;
        }
        if (k != letters || table[i].name[k]) continue;
        *code = table[i].code;
        *index = number;
        return 1;
    }
    return 0;
}

int cg_is_coordinate(const Name *semantic) {
    unsigned code, index;
    return semantic && find_semantic(varying_semantics,COUNT(varying_semantics),semantic,&code,&index) && code == SEM_TEXCOORD && index < 10;
}
int cg_is_point_size(const Name *semantic) {
    unsigned code, index;
    return semantic && find_semantic(varying_semantics,COUNT(varying_semantics),semantic,&code,&index) && code == SEM_PSIZE;
}

static unsigned io_width(const Interface *io) { return io->type->columns ? io->type->columns : 1; }

/* Uniforms ----------------------------------------------------------------- */

/* Codes of the parameter table. */
static int base_code(unsigned base, unsigned *size) {
    switch (base) {
    case BASE_FLOAT: *size = 4; return 0;
    case BASE_HALF: *size = 2; return 1;
    case BASE_UINT: *size = 4; return 3;
    case BASE_INT: *size = 4; return 4;
    case BASE_USHORT: *size = 2; return 5;
    case BASE_SHORT: *size = 2; return 6;
    case BASE_BOOL: case BASE_UCHAR: *size = 1; return 7;
    case BASE_CHAR: *size = 1; return 8;
    default: return -1;
    }
}

typedef struct { unsigned type, components, elements, stride, alignment, words; } Shape;
static Shape uniform_shape(Program *p, const Uniform *u) {
    Shape s = {0};
    const Type *t = u->type;
    unsigned size = 0, count = 1, array = 0;
    for (; t->base == BASE_ARRAY; t = t->element) { count *= t->count; array = 1; }
    int code = base_code(t->base,&size);
    if (code < 0) cg_fail(p->cg,u->variable->at,"unsupported type of a uniform");
    s.components = t->columns ? t->columns : 1;
    if (t->rows) {
        array = 1;
        if (u->variable->flags & IS_COLUMN_MAJOR) { s.components = t->rows; count *= t->columns; }
        else count *= t->rows;
    }
    unsigned words = (s.components*size+3)/4;
    s.type = (unsigned)code;
    s.elements = count;
    s.alignment = s.components > 1 && (t->base == BASE_FLOAT || t->base == BASE_HALF) ? 2 : 1;
    s.stride = (words+s.alignment-1)/s.alignment*s.alignment;
    s.words = array ? s.stride*count : words;
    return s;
}

static Record *add_record(Program *p, const Name *name, unsigned category, unsigned type, unsigned components, unsigned container) {
    Record *r = PUSH(p->cg,p->records);
    r->name = name;
    r->flags = category | type<<4 | components<<8 | container<<12;
    r->count = 1;
    return r;
}

static int is_live(const Web *w) { return w && w->used; }

/* Uniforms of a buffer lie there in the order of their declaration, also those that nothing reads. */
static int in_buffer(const Uniform *u) { return u->variable->slot >= 0; }
static unsigned place_in_buffer(Program *p, uint32_t slot, int place) {
    const Graph *g = p->graph;
    unsigned words = 0;
    for (uint32_t i = 0; i < g->uniforms.count; ++i) {
        const Uniform *u = g->uniforms.items+i;
        if (!in_buffer(u) || (uint32_t)u->variable->slot != slot) continue;
        if (slot > 13 || u->variable->element >= 0) cg_fail(p->cg,u->variable->at,"this place of a uniform is not supported");
        Shape s = uniform_shape(p,u);
        words = (words+s.alignment-1)/s.alignment*s.alignment;
        if (place) p->uniform_register[i] = (uint16_t)words;
        words += s.words;
        if (words > 0xffff) cg_fail(p->cg,u->variable->at,"the buffer is too large");
    }
    return words;
}
/* Uniforms that are read more often come first. Returns those that have a place. */
static uint8_t *order_uniforms(Program *p, unsigned *loads) {
    const Graph *g = p->graph;
    uint32_t n = g->uniforms.count, words = 0;
    uint8_t *placed = cg_alloc(p->cg,n+1);
    p->uniform_register = cg_alloc(p->cg,(n+1)*sizeof *p->uniform_register);
    for (uint32_t i = 0; i < n; ++i) if (loads[i] && g->uniforms.items[i].loads.count > 1) loads[i] += g->uniforms.items[i].loads.count-1;
    for (;;) {
        uint32_t best = n;
        for (uint32_t i = 0; i < n; ++i) if (loads[i] && !placed[i] && !in_buffer(g->uniforms.items+i) && (best == n || loads[i] > loads[best])) best = i;
        if (best == n) break;
        const Uniform *u = g->uniforms.items+best;
        Shape s = uniform_shape(p,u);
        words = (words+s.alignment-1)/s.alignment*s.alignment;
        if (words+s.words > UNIFORM_WORDS) cg_fail(p->cg,u->variable->at,"the uniforms do not fit into the registers");
        p->uniform_register[best] = (uint16_t)words;
        words += s.words;
        placed[best] = 1;
    }
    p->uniform_words = (words+1) & ~1u;
    p->buffers.count = 0;
    for (uint32_t i = 0; i < n; ++i) { /* a buffer counts from its first uniform on, whether that one is read or not */
        const Uniform *u = g->uniforms.items+i;
        uint32_t k = 0, used = 0;
        if (!in_buffer(u)) continue;
        uint32_t slot = (uint32_t)u->variable->slot;
        while (k < p->buffers.count && p->buffers.items[k].slot != slot) ++k;
        for (uint32_t j = 0; j < n; ++j) used |= in_buffer(g->uniforms.items+j) && (uint32_t)g->uniforms.items[j].variable->slot == slot && loads[j];
        if (k < p->buffers.count || !used) continue;
        *PUSH(p->cg,p->buffers) = (Buffer){slot,4*place_in_buffer(p,slot,1)};
    }
    return placed;
}
void cg_guess_uniforms(Program *p) {
    unsigned *loads = cg_alloc(p->cg,(p->graph->uniforms.count+1)*sizeof *loads);
    for (uint32_t i = 0; i < p->terms.count; ++i) if (p->terms.items[i]->kind == TERM_UNIFORM && p->terms.items[i]->users.count) ++loads[p->terms.items[i]->leaf];
    order_uniforms(p,loads);
}
static void place_uniforms(Program *p) {
    const Graph *g = p->graph;
    uint32_t n = g->uniforms.count;
    unsigned *loads = cg_alloc(p->cg,(n+1)*sizeof *loads);
    for (uint32_t i = 0; i < p->terms.count; ++i) {
        const Term *t = p->terms.items[i];
        if (t->kind == TERM_UNIFORM && is_live(t->web)) ++loads[t->leaf];
    }
    for (uint32_t i = 0; i < p->indexed.count; ++i) if (is_live(p->indexed.items[i].term->web)) ++loads[p->indexed.items[i].uniform];
    const uint8_t *placed = order_uniforms(p,loads);
    for (uint32_t i = 0; i < p->terms.count; ++i) {
        const Term *t = p->terms.items[i];
        if (t->kind == TERM_UNIFORM && is_live(t->web))
            t->web->index = (uint16_t)(p->uniform_register[t->leaf]+t->row*uniform_shape(p,g->uniforms.items+t->leaf).stride);
    }
    for (uint32_t i = 0; i < n; ++i) if (placed[i]) {
        const Uniform *u = g->uniforms.items+i;
        Shape s = uniform_shape(p,u);
        Record *r = add_record(p,u->name,1,s.type,s.components,14);
        r->count = s.elements;
        r->resource = p->uniform_register[i];
    }
    for (uint32_t k = 0; k < p->buffers.count; ++k) { /* and what the program reads from every buffer, with its size behind them */
        const Buffer *b = p->buffers.items+k;
        for (uint32_t i = 0; i < n; ++i) {
            const Uniform *u = g->uniforms.items+i;
            if (!loads[i] || !in_buffer(u) || (uint32_t)u->variable->slot != b->slot) continue;
            Shape s = uniform_shape(p,u);
            Record *r = add_record(p,u->name,1,s.type,s.components,b->slot);
            r->count = s.elements;
            r->resource = p->uniform_register[i];
        }
        Record *r = add_record(p,cg_name(p->cg,"",0),4,9,0,0);
        r->count = b->bytes;
        r->resource = (int32_t)b->slot;
        for (uint32_t i = 0; i < p->indexed.count; ++i) /* the program computes addresses in it */
            if (is_live(p->indexed.items[i].term->web) && (uint32_t)g->uniforms.items[p->indexed.items[i].uniform].variable->slot == b->slot) r->flags |= 0x10000u;
    }
}

/* Literals ----------------------------------------------------------------- */

/* The operand k belongs to a product of single lanes. */
static int is_scalar_factor(const Term *t, unsigned k) {
    if (!t || t->width == 1 || (t->kind == TERM_MAD && t->paired && t->paired < 3)) return 1;
    if (t->kind != TERM_MAD || k > 1 || t->in[!k].selected) return 0;
    for (unsigned l = 1; l < t->width; ++l) if (t->in[!k].lane[l] != t->in[!k].lane[0]) return 0;
    return 1;
}
/* A sum whose literal x has been the factor of a single number of halves. */
static int scales_number(const Term *t, const Term *x) {
    if (!t || t->kind != TERM_MAD || t->width < 3 || !t->half) return 0;
    for (unsigned k = 0; k < 2; ++k) if (t->in[k].of == x && t->in[!k].of != x && t->in[!k].of->base == BASE_HALF) return is_scalar_factor(t,k);
    return 0;
}
typedef struct { Web *web; unsigned size, alignment, weight; uint32_t first; uint8_t repeated, whole, output;     unsigned late;     /* a hardware constant that is only here because its load is half of a pair */
    int halved;        /* an operation reads two of its three lanes */
} Constant;

/* The registers of the color, two halves in each. */
unsigned cg_color_words(const Program *p) { return p->graph->outputs.count && p->graph->outputs.items[0].io.type->lanes < 3 ? 1 : 2; }

/* The nearest half, ties to even. */
uint32_t cg_half(uint32_t bits) {
    uint32_t sign = bits>>16 & 0x8000u, mantissa = (bits & 0x7fffffu) | 0x800000u;
    int exponent = (int)(bits>>23 & 0xff)-127+15;
    if ((bits & 0x7fffffffu) > 0x7f800000u) return sign | 0x7e00u;
    if (exponent >= 31) return sign | 0x7c00u;
    unsigned shift = exponent > 0 ? 13 : (unsigned)(14-exponent);
    if (shift > 24) return sign;
    uint32_t low = mantissa & ((1u<<shift)-1), tie = 1u<<(shift-1), out = mantissa>>shift;
    if (exponent > 0) out += (uint32_t)(exponent-1)<<10;
    return sign | (out+(low > tie || (low == tie && out & 1)));
}
/* Word k of a literal. Halves fill the lanes that are left with the first one when an operation reads all lanes. */
static uint32_t literal_word(const Constant *c, unsigned k) {
    const Term *t = c->web->term;
    if (!c->web->half) return t->bits[k];
    unsigned next = 2*k+1;
    uint32_t low = cg_half(t->bits[2*k]);
    return low | (next < t->width ? cg_half(t->bits[next]) : (t->width == 1 ? c->repeated : c->whole) ? cg_half(t->bits[0]) : 0)<<16;
}
/* Whether a half literal of several lanes needs both words of a register pair, or its operand cannot start at lane z. */
static int is_even_half(const Step *s, unsigned k) {
    static const char *const mad[3] = {"xxxx yyyy zzzz wwww xyzw yzxw xyww zwxy","xxxx yyyy zzzz wwww xyzw xyyz yyww wyzw","xxxx yyyy zzzz wwww xyzw xzww xxyz xyzz"};
    uint8_t lane[4];
    unsigned n = 0;
    for (unsigned l = 0; l < 4; ++l) if (s->in[k].lane[l] <= LANE_W) {
        if (s->in[k].lane[l] > LANE_Y) return 1;
        lane[n++] = (uint8_t)(s->in[k].lane[l]+2);
    }
    return s->op == MOP_MAD && !cg_swizzle(mad[k],lane,n);
}

static unsigned natural(unsigned size) { return size & (0u-size); }
static int constant_before(const Constant *a, const Constant *b) {
    if (a->alignment != b->alignment) return a->alignment > b->alignment;
    if (natural(a->size) != natural(b->size)) return natural(a->size) > natural(b->size);
    if (a->size != b->size) return a->size > b->size;
    if (a->late != b->late) return a->late < b->late;
    if (a->weight != b->weight) return a->weight < b->weight;
    if (a->output != b->output) return a->output > b->output;
    return a->output ? a->first < b->first : a->first > b->first; /* the constants of outputs keep their order */
}

/* The first step that evaluates a part of t. */
static uint32_t begin_of(const Steps *steps, uint32_t end, const Term *t) {
    uint32_t first = end;
    for (uint32_t i = 0; i < end; ++i) if (steps->items[i].term == t) { first = i; break; }
    for (unsigned k = 0; k < t->count && first < end; ++k) {
        uint32_t x = begin_of(steps,first,t->in[k].of);
        if (x < first) first = x;
    }
    return first;
}
/* The first step of the main program that needs the result of a secondary one. */
static uint32_t needed_at(const Program *p, const Web *w) {
    uint32_t first = p->main.count;
    for (uint32_t i = 0; i < first; ++i) for (unsigned k = 0; k < 3; ++k) if (p->main.items[i].in[k].used && p->main.items[i].in[k].web == w) first = i;
    for (uint32_t i = 0; i < p->early.count; ++i) for (unsigned k = 0; k < 3; ++k) {
        const Step *s = p->early.items+i;
        if (!s->in[k].used || s->in[k].web != w || s->web == w) continue;
        uint32_t x = needed_at(p,s->web);
        if (x < first) first = x;
    }
    return first;
}
/* Two numbers are clamped together. What is done with the first one alone came before the second one was clamped: that step, or 0. */
static uint32_t clamped_beside(const Steps *steps, uint32_t at) {
    const Step *s = steps->items+at;
    for (unsigned k = 0; k < 2; ++k) for (uint32_t i = at; s->in[k].used && s->in[k].web && !s->in[k].web->literal && i-- > 0;) {
        const Step *x = steps->items+i;
        if (x->web != s->in[k].web) continue;
        if (x->op != MOP_MAX || !x->term || x->term->width != 2 || (x->term->paired != 1 && x->term->paired != 2) || s->in[k].lane[0] != LANE_X) return 0;
        for (uint32_t j = i; j-- > 0;) {
            const Step *y = steps->items+j;
            if (y->web == x->in[0].web && y->op == MOP_MIN && y->mask & 2 && y->in[1].web && y->in[1].web->literal) return j;
        }
        return 0;
    }
    return 0;
}
/* When the literals of a step were met: products of halves join a sum of floats later. */
static uint32_t met_at(const Steps *steps, uint32_t at) {
    const Term *t = steps->items[at].term;
    uint32_t clamp = t && t->width == 1 && term_is_pair(t) ? clamped_beside(steps,at) : 0;
    if (clamp) return 2*clamp;
    return t && t->kind == TERM_MAD && t->fused == 1 ? 2*begin_of(steps,at,t->in[2].of) : 2*at+1;
}

/* Whether an operation of the main program takes w for several lanes. */
static int spreads_out(const Program *p, const Web *w) {
    for (uint32_t i = 0; i < p->main.count; ++i) for (unsigned k = 0; k < 3; ++k) {
        const Read *r = p->main.items[i].in+k;
        unsigned lanes = 0;
        for (unsigned l = 0; l < 4; ++l) lanes += r->lane[l] <= LANE_W;
        if (r->used && r->web == w && lanes > 1) return 1;
    }
    return 0;
}
static void place_literals(Program *p) {
    LIST(Constant) list = {0};
    const Steps *streams[2] = {&p->early,&p->main};
    int samples = 0;
    for (uint32_t i = 0; i < p->main.count; ++i) samples = samples || p->main.items[i].op == MOP_SAMPLE;
    for (unsigned n = 0; n < 2; ++n) for (uint32_t i = 0; i < streams[n]->count; ++i) for (unsigned k = 0; k < 3; ++k) {
        Step *s = streams[n]->items+i;
        Read widened, *r = s->in+k;
        uint32_t j = 0;
        int twice = 0;
        if (!r->used || !r->web || (s->term && term_is_widening(s->term))) continue;
        if (r->web->term && term_is_widening(r->web->term)) { /* the literal behind it counts, once for the whole operation */
            if (i && streams[n]->items[i-1].term == s->term) continue;
            widened = *r;
            widened.web = r->web->term->in[0].of->web;
            memset(widened.lane,LANE_NONE,4);
            widened.lane[0] = r->web->term->in[0].lane[0];
            r = &widened;
            twice = 1;
            if (!r->web) continue; /* a constant of the hardware */
        }
        if (!r->web->literal) continue;
        while (j < list.count && list.items[j].web != r->web) ++j;
        if (j == list.count) *PUSH(p->cg,list) = (Constant){r->web,r->web->words,1,0,0xffffffffu,0,0,s->web && s->web->bank == BANK_OUTPUT && s->op != MOP_MUL && s->op != MOP_ADD && s->op != MOP_MAD,0,0};
        Constant *c = list.items+j;
        uint32_t met = n<<30 | met_at(streams[n],i)<<2 | k;
        if (!n && (samples || !p->cg->fragment || (p->cg->fragment && s->term && s->term->width == 1 && s->term->kind == TERM_ADD && s->term->base == BASE_FLOAT)) && s->web) met = 1u<<30 | needed_at(p,s->web)<<3 | k; /* before the work was moved to the secondary program */
        if (!n && s->op == MOP_TEST && p->cg->fragment) met |= 2u<<30; /* the condition is in front of the values */
        if (s->op == MOP_TEST && (s->from == FORMAT_S32 || s->from == FORMAT_U8)) r->web->parts = 1; /* so do numbers that switches are compared with */
        if (r->web->parts) met = (n+1u)<<30 | (0x3fffffffu-(met & 0x3fffffffu)); /* the parts of a vector keep their order */
        if (r->web->parts ? c->first == 0xffffffffu || met > c->first : met < c->first) c->first = met;
        if (r->web->parts) c->weight = 0;
        int pair = s->term && (s->term->paired == 1 || s->term->paired == 2) && (s->term->base == BASE_FLOAT || p->cg->fragment), half = !p->cg->fragment && n && s->term && i && streams[n]->items[i-1].term == s->term;
        if (!half) c->weight += c->size*(pair && (p->cg->fragment || term_is_pair(s->term)) ? 2 : 1); /* two operations that are one by now */
        for (unsigned h = 0; h < p->cg->hints.pooled && s->op == MOP_MOVE && r->web->term && r->web->term->width == 1; ++h) c->late |= p->cg->hints.pool[h] == r->web->term->bits[0];
        if (r->web->even || (s->op == MOP_TEST && k == 1 && !twice && s->from != FORMAT_S32 && s->from != FORMAT_U8) || s->op == MOP_CHOOSE || (s->term && s->term->spread)) c->alignment = 2;
        /* Two different lanes of one operand need a register pair. */
        unsigned low = 4, high = 0;
        for (unsigned l = 0; l < 4; ++l) if (r->lane[l] <= LANE_W) {
            if (r->lane[l] < low) low = r->lane[l];
            if (r->lane[l] > high) high = r->lane[l];
        }
        if (r->web->half) {
            unsigned lanes = 0;
            for (unsigned l = 0; l < 4; ++l) lanes += r->lane[l] <= LANE_W;
            int single = s->term && s->term->kind == TERM_MAD && s->term->widened; /* the source has one lane */
            if (!single && ((twice && s->op != MOP_TEST && !is_scalar_factor(s->term,k)) || (lanes > 1 && !r->scalar && !scales_number(s->term,r->web->term)))) c->repeated = 1;
            if (!n && lanes == 1 && s->op == MOP_MUL && s->web && s->web->half && p->cg->fragment && spreads_out(p,s->web)) c->repeated = 1; /* it was a factor of every lane */
            if (lanes == 4) c->whole = 1;
            if (low < high && is_even_half(s,k)) c->alignment = 2;
        } else if (low < high && c->size != 3) c->alignment = 2;
        else if (low+1 == high) c->halved = 1;
    }
    unsigned at = 0;
    unsigned gap = p->fixed_words; /* the word behind them is free in front of the samplers when their number is odd */
    for (; at < gap; ++at) *PUSH(p->cg,p->pool) = at || p->buffers.count == gap ? 0 : 0x0000e000u;
    for (uint32_t left = list.count; left || at < p->reserved_words;) {
        Constant *best = NULL;
        for (uint32_t i = 0; i < list.count; ++i) {
            Constant *c = list.items+i;
            if (at == gap && p->reserved_words == gap+1 && c->halved) continue;
            if (c->web && at%c->alignment == 0 && (!best || constant_before(c,best))) best = c;
        }
        if (gap && at == gap && p->reserved_words == gap+1 && best && best->size == 3) { /* three words fill the pair and another one */
            for (uint32_t i = 0; i < p->webs.count; ++i) {
                Web *w = p->webs.items[i];
                if (w->bank == BANK_SA && w->index >= p->uniform_words+p->reserved_words && w->index < p->uniform_words+p->reserved_words+p->sampler_words) w->index = (uint16_t)(w->index+2);
            }
            p->reserved_words += 2;
        }
        if (gap && at == gap && p->reserved_words == gap+1 && best && best->size > 1) best = NULL; /* one word is free in front of the samplers */
        if (!best) { *PUSH(p->cg,p->pool) = 0xffffffffu; ++at; continue; }
        best->web->index = (uint16_t)(p->uniform_words+(at < p->reserved_words ? at : p->sampler_words+at));
        for (unsigned k = 0; k < best->size; ++k) *PUSH(p->cg,p->pool) = literal_word(best,k);
        at += best->size;
        best->web = NULL;
        --left;
    }
    p->secondary_words = p->uniform_words+p->sampler_words+p->pool.count;
}

/* Vertex programs ---------------------------------------------------------- */

static void place_vertex_outputs(Program *p) {
    const Graph *g = p->graph;
    unsigned sems[32][2], words[32], count = 4, at = 4;
    unsigned mask = 0x1000, size20 = 0, half24 = 0, position = 0;
    if (g->outputs.count > 32) cg_fail(p->cg,NULL,"too many outputs");
    for (uint32_t i = 0; i < g->outputs.count; ++i) {
        const Interface *io = &g->outputs.items[i].io;
        unsigned code, index, n = io_width(io);
        if (!find_semantic(varying_semantics,COUNT(varying_semantics),io->semantic,&code,&index) || code >= SEM_WINDOW ||
            index > (code == SEM_TEXCOORD ? 9u : code == SEM_CLIP ? 7u : code == SEM_COLOR ? 1u : 0u)) cg_fail(p->cg,io->at,"unknown semantic of an output");
        for (uint32_t k = 0; k < i; ++k) if (sems[k][0] == code && sems[k][1] == index) cg_fail(p->cg,io->at,"two outputs have the same semantic");
        sems[i][0] = code;
        sems[i][1] = index;
        words[i] = n;
        switch (code) {
        case SEM_POSITION: if (n != 4) cg_fail(p->cg,io->at,"the position has four components"); position = 1; break;
        case SEM_COLOR: if (n != 4) cg_fail(p->cg,io->at,"only colors of four components are supported"); mask |= index ? 1u<<10 : 1u<<11; count += 4; break;
        case SEM_FOG: mask |= 1u<<9; count += 2; words[i] = 2; break;
        case SEM_PSIZE: mask |= 1u<<8; count += 1; break;
        case SEM_CLIP: mask |= 1u<<index; count += 1; break;
        case SEM_TEXCOORD:
            words[i] = n < 2 ? 2 : n;
            size20 |= (n < 3 ? 1u : n == 3 ? 3u : 7u)<<3*index;
            if (io->type->base != BASE_FLOAT) half24 |= 1u<<index;
            count += words[i];
            break;
        default: break;
        }
    }
    if (!position) cg_fail(p->cg,NULL,"a vertex program writes a position");
    static const uint8_t order[] = {SEM_COLOR,SEM_FOG,SEM_TEXCOORD,SEM_PSIZE,SEM_CLIP};
    for (unsigned o = 0; o < sizeof order; ++o) for (unsigned index = 0; index < 10; ++index)
        for (uint32_t i = 0; i < g->outputs.count; ++i) if (sems[i][0] == order[o] && sems[i][1] == index) {
            p->output_register[i] = (uint16_t)at;
            at += words[i];
        }
    p->interface_words[4] = mask | count<<24;
    p->interface_words[5] = size20;
    p->interface_words[6] = half24;
}

/* The main program unpacks an attribute in front of the first operation that reads it. */
static void unpack_input(Program *p, Web *w, const Interface *io, unsigned index) {
    unsigned base = io->type->base, format = base == BASE_HALF ? FORMAT_F16 : base == BASE_SHORT ? FORMAT_S16 : base == BASE_USHORT ? FORMAT_U16 : base == BASE_UCHAR ? FORMAT_U8 : FORMAT_S8;
    int pairs = base == BASE_HALF || (io->flags & IS_SCALED && (base == BASE_UCHAR || base == BASE_CHAR));
    unsigned words = 0;
    uint32_t at = 0;
    Web *raw = NEW(p->cg,Web);
    *PUSH(p->cg,p->webs) = raw;
    raw->bank = BANK_PA;
    raw->index = (uint16_t)index;
    raw->words = base == BASE_UCHAR || base == BASE_CHAR ? 1 : 2;
    raw->half = raw->used = raw->placed = 1;
    raw->raw = base == BASE_UCHAR || base == BASE_CHAR ? 2 : 1;
    raw->lanes = 15;
    for (uint32_t i = 0; i < p->early.count; ++i) for (unsigned k = 0; k < 3; ++k) if (p->early.items[i].in[k].used && p->early.items[i].in[k].web == w) cg_fail(p->cg,io->at,"this type of an input is not supported");
    while (at < p->main.count) {
        int reads = 0;
        for (unsigned k = 0; k < 3; ++k) reads |= p->main.items[at].in[k].used && (p->main.items[at].in[k].web == w || p->main.items[at].in[k].beside == w);
        if (reads) break;
        ++at;
    }
    while (at && p->main.items[at-1].dual) --at;
    for (unsigned l = 0; l < 4; l += pairs ? 2 : 1) {
        unsigned lanes = w->lanes>>l & (pairs ? 3u : 1u);
        if (!lanes) continue;
        Step x;
        memset(&x,0,sizeof x);
        x.op = MOP_PACK;
        x.to = FORMAT_F32;
        x.from = (uint8_t)format;
        x.scaled = io->flags & IS_SCALED ? 1 : 0;
        x.mask = (uint8_t)(lanes<<l);
        x.alone = 1;
        x.web = w;
        memset(x.rest,LANE_NONE,4);
        for (unsigned k = 0; k < 3; ++k) memset(x.in[k].lane,LANE_NONE,4);
        x.in[0].used = 1;
        x.in[0].web = raw;
        for (unsigned i = l; i < l+(pairs ? 2u : 1u); ++i) if (lanes>>(i-l) & 1) x.in[0].lane[i] = (uint8_t)i;
        *PUSH(p->cg,p->main) = x;
        memmove(p->main.items+at+1,p->main.items+at,(p->main.count-1-at)*sizeof x);
        p->main.items[at++] = x;
    }
    for (uint32_t k = 0; k < p->main.count; ++k) p->main.items[k].time = k+1;
    for (unsigned l = 0; l < 4; ++l) if (w->lanes>>l & 1) words = l+1;
    w->bank = BANK_NONE;
    w->index = 0;
    w->words = (uint8_t)words;
    w->even = words > 1;
}
static void place_vertex_inputs(Program *p) {
    const Graph *g = p->graph;
    p->index_web = cg_alloc(p->cg,(g->inputs.count+1)*sizeof *p->index_web);
    uint64_t live = 0, whole = 0; /* registers that the program reads, and those of attributes in the form they have in memory */
    unsigned at = 0;
    for (uint32_t i = 0; i < g->inputs.count; ++i) {
        const Interface *io = &g->inputs.items[i];
        unsigned code = 0, index = 0;
        Web *web = NULL;
        for (uint32_t k = 0; k < p->terms.count && !web; ++k) {
            const Term *t = p->terms.items[k];
            if (t->kind == TERM_INPUT && t->leaf == i && is_live(t->web)) web = t->web;
        }
        if (io->semantic && !find_semantic(vertex_semantics,COUNT(vertex_semantics),io->semantic,&code,&index)) cg_fail(p->cg,io->at,"unknown semantic of an input");
        for (uint32_t k = 0; k < p->indexed.count && !web; ++k) if (p->indexed.items[k].input == i && is_live(p->indexed.items[k].term->web)) { /* the program only reads indices there */
            web = NEW(p->cg,Web);
            *PUSH(p->cg,p->webs) = web;
            web->bank = BANK_PA;
            web->words = 2;
            web->half = web->raw = !p->indexed.items[k].number;
            web->used = web->placed = 1;
            if (!web->half) web->words = 4;
            for (uint32_t j = k; j < p->indexed.count; ++j) if (p->indexed.items[j].input == i && is_live(p->indexed.items[j].term->web)) web->lanes |= (uint8_t)(1u<<p->indexed.items[j].lane);
        }
        if (web && !web->raw) for (uint32_t k = 0; k < p->indexed.count; ++k) if (p->indexed.items[k].input == i) {
            if (!p->indexed.items[k].number || (io->flags & IS_RAW && io->type->base != BASE_FLOAT)) cg_fail(p->cg,io->at,"this type of an input is not supported");
            p->index_web[i] = web;
            web->lanes |= (uint8_t)(1u<<p->indexed.items[k].lane);
        }
        if (!web) continue;
        unsigned raw = io->flags & IS_RAW ? io->type->base : BASE_VOID, size = 4, columns = io->type->columns ? io->type->columns : 1, words = 4;
        int type = raw ? base_code(raw,&size) : 0;
        if (type < 0 || (raw && (io->type->rows || columns > 4))) cg_fail(p->cg,io->at,"this type of an input is not supported");
        if (raw) words = raw == BASE_HALF ? columns > 1 ? 2 : 1 : (columns*size+3)/4;
        if (words == 3) words = 4;
        if (words > 1) at = (at+1) & ~1u;
        if (at+words > 64) cg_fail(p->cg,io->at,"too many inputs");
        unsigned lanes = web->lanes;
        for (unsigned l = 0; l < 4 && size < 4; ++l) if (web->lanes>>l & 1) lanes = (l ? lanes & ~(1u<<l) : lanes & ~1u) | 1u<<(4+l*size/4);
        if (size < 4) lanes >>= 4;
        live |= (uint64_t)lanes<<at;
        if (raw) whole |= (uint64_t)((1u<<words)-1)<<at;
        web->index = (uint16_t)at;
        if (web->raw) p->index_web[i] = web;
        else if (size < 4 && !(raw == BASE_HALF && web->half)) unpack_input(p,web,io,at);
        Record *r = add_record(p,io->name,0,(unsigned)type,raw ? columns : 4,0);
        r->flags |= code<<16 | index<<24;
        r->resource = (int32_t)at;
        at += words;
    }
    p->primary_words = at;
    p->interface_words[0] = (uint32_t)live;
    p->interface_words[1] = (uint32_t)(live>>32);
    p->interface_words[2] = (uint32_t)whole;
    p->interface_words[3] = (uint32_t)(whole>>32);
}

/* Fragment programs -------------------------------------------------------- */

enum { NO_NUMBER = 0xffff };
typedef struct { uint16_t number, words; uint8_t is_query, narrow; } Item;

/* Takes the first item of a class that is left. */
static unsigned take(Item *list, unsigned count, int query, int narrow) {
    for (unsigned i = 0; i < count; ++i) if (list[i].words && list[i].is_query == query && list[i].narrow == narrow) return i;
    return NO_NUMBER;
}

static unsigned bits_above(unsigned mask) { unsigned n = 0; while (mask>>n) ++n; return n; }

static unsigned columns_of(const Type *t) { return t->columns ? t->columns : 1; }
/* The iterator writes varyings and texels in pairs of one of each. Single words fill the gaps. */
static void place_varyings(Program *p) {
    const Graph *g = p->graph;
    Item list[64];
    uint32_t first[64];
    Web *webs[64];
    unsigned count = 0, at = 0, varyings = 0, queries = 0;
    for (uint32_t i = 0; i < p->terms.count; ++i) {
        const Term *t = p->terms.items[i];
        if (t->kind != TERM_INPUT || !is_live(t->web)) continue;
        for (uint32_t k = i+1; k < p->terms.count; ++k) if (p->terms.items[k]->kind == TERM_INPUT && p->terms.items[k]->leaf == t->leaf) cg_fail(p->cg,NULL,"an input has two registers");
    }
    for (uint32_t i = 0; i < g->inputs.count; ++i) {
        const Interface *io = &g->inputs.items[i];
        unsigned code, index, half = io->type->base == BASE_HALF, components, words, format;
        Web *web = NULL;
        for (uint32_t k = 0; k < p->terms.count && !web; ++k) {
            const Term *t = p->terms.items[k];
            if (t->kind == TERM_INPUT && t->leaf == i && is_live(t->web)) web = t->web;
        }
        if (!io->semantic || !find_semantic(varying_semantics,COUNT(varying_semantics),io->semantic,&code,&index) ||
            (code != SEM_COLOR && code != SEM_TEXCOORD && code != SEM_FOG && code != SEM_WINDOW && code != SEM_TARGET) ||
            index > (code == SEM_TEXCOORD ? 9u : code == SEM_COLOR ? 1u : 0u)) cg_fail(p->cg,io->at,"unknown semantic of an input");
        if (io->type->base != BASE_FLOAT && !half) cg_fail(p->cg,io->at,"only inputs of real numbers are supported");
        if ((code == SEM_TARGET) != !!(io->flags & IS_RAW) || (code == SEM_TARGET && (!p->cg->native || !half || columns_of(io->type) != 4))) cg_fail(p->cg,io->at,"this form of an input is not supported");
        if (!web) continue;
        if (code == SEM_TARGET) { /* what is there already lies in the output register */
            web->bank = BANK_OUTPUT;
            web->index = 0;
            p->flags |= 0x80;
            continue;
        }
        if (count == COUNT(list)) cg_fail(p->cg,io->at,"too many inputs");
        components = code == SEM_COLOR ? 4 : bits_above(web->lanes);
        if (components == 3) components = 4;
        format = half ? 2u<<28 : code == SEM_COLOR ? 1u<<20 : 0;
        words = half ? (components+1)/2 : components;
        if ((code == SEM_FOG || code == SEM_WINDOW) && half) cg_fail(p->cg,io->at,"this input is a float");
        first[count] = (code == SEM_TEXCOORD ? index : code == SEM_COLOR ? 10+index : code == SEM_FOG ? 12u : 13u)<<12 | (components-1)<<22 | 3u<<26 | format;
        webs[count] = web;
        list[count] = (Item){(uint16_t)varyings++,(uint16_t)words,0,(uint8_t)(words > 1 ? 0 : web->even ? 2 : 1)};
        ++count;
    }
    /* Texels of three words come behind the other wide ones. */
    for (uint32_t i = 0; i < p->queries.count; ++i) {
        const Query *q = p->queries.items+i;
        if (!q->term || !q->term->web) continue;
        if (count == COUNT(list)) cg_fail(p->cg,NULL,"too many textures");
        webs[count] = q->term->web;
        first[count] = i;
        list[count] = (Item){(uint16_t)queries++,(uint16_t)(q->term->base == BASE_HALF ? 2 : 4),1,0};
        ++count;
    }
    unsigned last_varying = NO_NUMBER, last_query = NO_NUMBER;
    while (1) {
        unsigned wide = take(list,count,0,0), small = take(list,count,0,1), texel = take(list,count,1,0), even = NO_NUMBER, v = NO_NUMBER, q = NO_NUMBER, next = NO_NUMBER;
        if (wide == NO_NUMBER) wide = even = take(list,count,0,2); /* one word in an even register */
        if (wide == NO_NUMBER && small == NO_NUMBER && texel == NO_NUMBER) break;
        if (at & 1) v = small;
        else v = wide != NO_NUMBER ? wide : texel != NO_NUMBER ? NO_NUMBER : small;
        if (v != NO_NUMBER || !(at & 1)) q = texel;
        if (v != NO_NUMBER && v == even && small != NO_NUMBER) q = NO_NUMBER; /* the other word is filled first */
        for (unsigned i = 0; i < count && v == even && even != NO_NUMBER; ++i) if (i != v && list[i].words && list[i].narrow == 2) next = i;
        if (v == NO_NUMBER && q == NO_NUMBER) { ++at; continue; }
        Descriptor d = {{0,0,0,0}};
        if (v == NO_NUMBER) d.word[0] |= 0xf000;
        else {
            if (q != NO_NUMBER || (v == even && small == NO_NUMBER && next != NO_NUMBER)) list[v].words += (at+list[v].words) & 1; /* the next one begins with an even register */
            d.word[0] |= first[v];
            d.word[2] |= (list[v].words-1u)<<4;
            webs[v]->index = (uint16_t)at;
            webs[v]->room = (uint8_t)list[v].words;
            at += list[v].words;
            list[v].words = 0;
            last_varying = p->descriptors.count;
        }
        if (q == NO_NUMBER) d.word[0] |= 0xf;
        else {
            const Query *x = p->queries.items+first[q];
            unsigned code, index;
            const Interface *io = &g->inputs.items[x->input];
            if (!io->semantic || !find_semantic(varying_semantics,COUNT(varying_semantics),io->semantic,&code,&index) || code != SEM_TEXCOORD || index > 9)
                cg_fail(p->cg,io->at,"unknown semantic of an input");
            d.word[0] |= index | (x->lookup == TEXTURE_PROJECTED ? 2u : g->uniforms.items[x->sampler].type->base == BASE_SAMPLERCUBE ? 3u : 1u)<<8;
            d.word[1] = p->uniform_register ? p->uniform_register[x->sampler] : 0;
            d.word[2] |= (list[q].words-1u)<<6;
            d.word[3] = (x->term->base == BASE_HALF ? 0x20u : 0x30u) | (x->width < 4 ? 0x40u : 0);
            webs[q]->index = (uint16_t)at;
            webs[q]->room = (uint8_t)list[q].words;
            at += list[q].words;
            list[q].words = 0;
            last_query = p->descriptors.count;
        }
        *PUSH(p->cg,p->descriptors) = d;
    }
    if (last_varying != NO_NUMBER) p->descriptors.items[last_varying].word[0] |= 1u<<25;
    if (last_query != NO_NUMBER) p->descriptors.items[last_query].word[0] |= 1u<<11;
    if (varyings) p->flags |= 0x1000;
    if (queries) p->flags |= 0x800;
    p->query_count = queries;
    if (p->cg->native) p->flags |= p->main.count ? 0x2040u : 0x40u;
    unsigned to = p->color && !p->cg->native ? p->color->index : 0;
    unsigned words = p->cg->native ? 0 : cg_color_words(p);
    p->primary_words = to+words <= at ? at : (at+1)/2*2+words;
}

/* Whether t is computed from the texel x. */
static int enters(Visit *v, const Term *of, uint32_t walk) { /* once in every search */
    if (v->of == of && v->walk == walk) return 0;
    v->of = of;
    v->walk = walk;
    return 1;
}
static int finds_texel(Term *t, const Term *x, uint32_t walk) {
    if (t == x || t->viewed == x) return 1;
    if (!enters(&t->visit,x,walk)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (finds_texel(t->in[k].of,x,walk)) return 1;
    return 0;
}
static int reads_texel(Term *t, const Term *x) { return finds_texel(t,x,++((Term *)x)->walks); }
/* Whether t is only read for the coordinate of a lookup. */
static int ends_there(Term *t, Term *coordinate, const Term *lookup, uint32_t walk) {
    if (!enters(&t->plain,lookup,walk)) return 1;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        Term *user = t->users.items[i];
        if (user != lookup && (!reads_texel(coordinate,user) || !ends_there(user,coordinate,lookup,walk))) return 0;
    }
    return 1;
}
static int is_only_for(const Term *t, Term *coordinate, const Term *lookup) { return ends_there((Term *)t,coordinate,lookup,++((Term *)lookup)->walks); }
/* The lookups in the order in which the program finds the words of their samplers: one whose coordinate is computed from a texel
 * comes in front of that, and the first value of a selection in front of the other one. */
typedef struct { const Step *at; int seen; } Find;
typedef LIST(Find) Finds;
static void find_lookup(Program *p, Finds *all, uint32_t at, Finds *out) {
    const Term *t = all->items[at].at->term;
    if (all->items[at].seen) return;
    all->items[at].seen = 1;
    for (uint32_t i = at+1; i < all->count; ++i) {
        const Term *user = all->items[i].at->term;
        const Use *u = user->in;
        int direct = u->of->kind == TERM_SAMPLE && !u->negative && !u->absolute;
        for (unsigned l = 0; l < user->lanes && direct; ++l) direct = u->lane[l] == l;
        if (!direct && reads_texel(u->of,t) && is_only_for(t,u->of,user)) find_lookup(p,all,i,out);
    }
    *PUSH(p->cg,*out) = all->items[at];
}
/* Where the source reads a texture first, among the lookups of iterators only or among all of them. */
static uint32_t first_place(const Program *p, const Finds *all, const Web *w, int iterated) {
    uint32_t place = UINT32_MAX;
    for (uint32_t i = 0; i < p->queries.count; ++i) if (p->queries.items[i].term && p->queries.items[i].sampler+1u == w->sampler && p->queries.items[i].term->place < place) place = p->queries.items[i].term->place;
    for (uint32_t i = 0; i < all->count && !iterated; ++i) if (all->items[i].at->in[1].web == w && all->items[i].at->term->place < place) place = all->items[i].at->term->place;
    return place;
}
/* Samplers with more lookups come first. */
static void place_words(Program *p) {
    const Steps *streams[2] = {&p->early,&p->main};
    Finds all = {0}, out = {0};
    for (unsigned n = 0; n < 2; ++n) for (uint32_t k = 0; k < streams[n]->count; ++k) if (streams[n]->items[k].op == MOP_SAMPLE) *PUSH(p->cg,all) = (Find){streams[n]->items+k,0};
    for (uint32_t i = 1; i < all.count; ++i) for (uint32_t k = i; k > 0; --k) {
        const Term *x = all.items[k-1].at->term, *y = all.items[k].at->term;
        if (!x->part || !y->part || x->part == y->part || x->place < y->place) break;
        Find f = all.items[k];
        all.items[k] = all.items[k-1];
        all.items[k-1] = f;
    }
    for (uint32_t i = 0; i < all.count; ++i) find_lookup(p,&all,i,&out);
    for (;;) {
        Web *best = NULL;
        unsigned most = 0;
        for (uint32_t i = 0; i < out.count; ++i) {
            Web *w = out.items[i].at->in[1].web;
            unsigned n = 0;
            for (uint32_t k = 0; k < out.count; ++k) n += out.items[k].at->in[1].web == w;
            if (!w->placed && n > most) { best = w; most = n; }
        }
        for (uint32_t i = 0; i < out.count && best; ++i) { /* one of the same number that an iterator has read before */
            Web *w = out.items[i].at->in[1].web;
            unsigned n = 0;
            for (uint32_t k = 0; k < out.count; ++k) n += out.items[k].at->in[1].web == w;
            if (!w->placed && n == most && first_place(p,&out,w,1) < first_place(p,&out,best,0)) best = w;
        }
        if (!best) return;
        best->placed = 1;
        best->index = (uint16_t)(p->uniform_words+p->reserved_words+p->sampler_words);
        p->sampler_words += 4;
        *PUSH(p->cg,p->samplers) = p->uniform_register[best->sampler-1];
    }
}
/* The textures that are read take the lowest units. */
/* The texture unit that the source gives a sampler, or -1. */
static int unit_of(const Program *p, const Uniform *u) {
    const Name *n = u->variable->semantic;
    unsigned unit = 0;
    if (!n || (u->type->base != BASE_SAMPLER2D && u->type->base != BASE_SAMPLERCUBE) || n->length < 8 || n->length > 9 || memcmp(n->text,"TEXUNIT",7)) return -1;
    for (size_t i = 7; i < n->length; ++i) {
        if (n->text[i] < '0' || n->text[i] > '9') return -1;
        unit = unit*10+(unsigned)(n->text[i]-'0');
    }
    if (unit > 15) cg_fail(p->cg,u->variable->at,"unknown texture unit");
    return (int)unit;
}
static void place_samplers(Program *p) {
    const Graph *g = p->graph;
    const Steps *streams[2] = {&p->early,&p->main};
    unsigned next = 0, taken = 0;
    for (uint32_t i = 0; i < g->uniforms.count; ++i) { /* the units that the source names */
        int named = unit_of(p,g->uniforms.items+i);
        if (named >= 0) taken |= 1u<<named;
    }
    for (uint32_t i = 0; i < p->main.count && p->reserved_words; ++i) if (p->main.items[i].op == MOP_SAMPLE) p->reserved_words = (p->fixed_words+1)/2*2;
    for (uint32_t i = 0; i < g->uniforms.count; ++i) {
        const Uniform *u = g->uniforms.items+i;
        unsigned mask = 0, flags = 0, width = 4;
        for (uint32_t k = 0; k < p->queries.count; ++k) {
            const Query *q = p->queries.items+k;
            if (q->sampler != i || !q->term) continue;
            mask |= q->term->base == BASE_HALF ? 2u : 1u;
            flags |= 1;
            width = q->width;
        }
        for (unsigned n = 0; n < 2; ++n) for (uint32_t k = 0; k < streams[n]->count; ++k) {
            const Step *s = streams[n]->items+k;
            if (s->op != MOP_SAMPLE || s->in[1].web->sampler != i+1) continue;
            mask |= s->to == FORMAT_F16 ? 2u : 1u;
            flags |= 2;
        }
        if (!mask) continue;
        int shadow = 0;
        for (uint32_t k = 0; k < g->nodes.count && flags & 2; ++k) { /* the type that the source reads */
            const Node *n = g->nodes.items+k;
            if (n->op != OP_TEXTURE || n->value != i || !p->reads[k]) continue;
            shadow |= n->detail == TEXTURE_SHADOW;
            width = n->width;
        }
        int named = unit_of(p,u);
        while (named < 0 && next < 16 && taken>>next & 1) ++next;
        unsigned unit = named >= 0 ? (unsigned)named : next++;
        if (unit > 15) cg_fail(p->cg,u->variable->at,"too many textures");
        int cube = u->type->base == BASE_SAMPLERCUBE;
        p->uniform_register[i] = (uint16_t)unit;
        p->query_table[unit] = (uint16_t)(mask | (width-1)<<8 | (cube ? 0x800u : 0) | (shadow ? 0x3000u : 0));
        p->texture_flags[unit/8] |= flags<<4*(unit%8);
        Record *r = add_record(p,u->name,2,0,width,0);
        r->flags |= mask<<16 | (cube ? 0x10u<<24 : 0);
        r->resource = (int32_t)unit;
    }
    place_words(p);
}

/* Programs ----------------------------------------------------------------- */

void cg_outputs(Program *p) {
    const Graph *g = p->graph;
    p->output_register = cg_alloc(p->cg,(g->outputs.count+1)*sizeof *p->output_register);
    if (!p->cg->fragment) { place_vertex_outputs(p); return; }
    for (uint32_t i = 0; i < g->outputs.count; ++i) {
        const Interface *io = &g->outputs.items[i].io;
        unsigned code = SEM_COLOR, index = 0;
        if (io->semantic && (!find_semantic(varying_semantics,COUNT(varying_semantics),io->semantic,&code,&index) || code != SEM_COLOR || index))
            cg_fail(p->cg,io->at,"unknown semantic of an output");
        if (p->cg->native ? !(io->flags & IS_RAW) || io->type->base != BASE_HALF || io->type->columns != 4 : io->flags & IS_RAW) cg_fail(p->cg,io->at,"this form of a color is not supported");
        if (i) cg_fail(p->cg,io->at,"only one color is supported");
    }
}

/* An operand that lies in one half of a row reads the register pair of this half. */
static void read_halves(Steps *s) {
    for (uint32_t i = 0; i < s->count; ++i) for (unsigned k = 0; k < 3; ++k) {
        Read *r = s->items[i].in+k;
        unsigned halves = 0;
        if (!r->used || !r->web || !r->web->twin[0]) continue;
        for (unsigned l = 0; l < 4; ++l) if (r->lane[l] <= LANE_W) halves |= 1u<<r->lane[l]/2;
        if (halves != 1 && halves != 2) continue;
        const Web *row = r->web;
        r->web = row->twin[halves-1];
        for (unsigned l = 0; l < 4; ++l) if (r->lane[l] <= LANE_W) r->lane[l] = (uint8_t)(row->twin_at[halves-1]+r->lane[l]%2);
        for (unsigned l = 0; l < 3 && halves == 2; ++l) if (r->behind[l] <= LANE_W) r->behind[l] = (uint8_t)(r->behind[l] < LANE_Z ? LANE_0 : row->twin_at[1]+r->behind[l]-LANE_Z);
    }
}
/* Marks the registers of the leaves and the lanes that the steps read. */
static void find_reads(Program *p) {
    const Steps *streams[2] = {&p->early,&p->main};
    for (unsigned n = 0; n < 2; ++n) for (uint32_t i = 0; i < streams[n]->count; ++i) for (unsigned k = 0; k < 3; ++k) {
        const Read *r = streams[n]->items[i].in+k;
        if (!r->used || !r->web) continue;
        r->web->used = 1;
        for (unsigned l = 0; l < 4; ++l) if (r->lane[l] <= LANE_W && r->web->twin[r->lane[l]/2]) {
            Web *w = r->web->twin[r->lane[l]/2];
            w->used = 1;
            w->lanes |= (uint8_t)(1u<<(r->web->twin_at[r->lane[l]/2]+r->lane[l]%2));
        }
        unsigned last = 4;
        if (r->beside) {
            while (r->lane[last-1] > LANE_W) --last;
            --last;
            r->beside->used = 1;
            r->beside->lanes |= (uint8_t)(1u<<r->beside_lane);
        }
        for (unsigned l = 0; l < last; ++l) if (r->lane[l] <= LANE_W) r->web->lanes |= (uint8_t)(1u<<r->lane[l]);
    }
    for (uint32_t i = 0; i < p->webs.count; ++i) { /* lanes of a uniform that a vector keeps where they are */
        const Web *w = p->webs.items[i];
        if (!w->over || w->bank != BANK_SA) continue;
        w->over->used = 1;
        w->over->lanes |= w->covered;
    }
}

void cg_plan(Program *p) {
    place_varyings(p);
    p->descriptors.count = 0;
    p->flags &= ~0x1800u;
}

/* A comparison that gives a mask reads whole registers, so an odd uniform is copied. */
static void copy_compared(Program *p, Steps *steps) {
    for (uint32_t i = 0; i < steps->count; ++i) for (unsigned k = 0; k < 2; ++k) {
        Step *s = steps->items+i;
        Read *r = s->in+k;
        if (s->op != MOP_TEST || !s->web || !r->used || !r->web || r->web->half || r->web->bank != BANK_SA || !r->web->term || r->web->term->kind != TERM_UNIFORM || !(r->web->index & 1)) continue;
        Web *w = cg_alloc(p->cg,sizeof *w);
        int early = steps == &p->early;
        w->words = 1;
        w->even = 1;
        w->bank = early ? BANK_ANY : BANK_NONE;
        *PUSH(p->cg,p->webs) = w;
        Step copy = {0};
        copy.op = MOP_OR;
        copy.to = copy.from = FORMAT_F32;
        copy.web = w;
        copy.mask = 1;
        copy.term = r->web->term;
        for (unsigned n = 0; n < 3; ++n) memset(copy.in[n].lane,LANE_NONE,4);
        copy.in[0] = *r;
        for (unsigned l = 0; l < 4; ++l) if (r->lane[l] <= LANE_W) { copy.in[0].lane[0] = r->lane[l]; r->lane[l] = LANE_X; }
        memset(copy.in[0].lane+1,LANE_NONE,3);
        r->web = w;
        r->uniform = 0;
        PUSH(p->cg,p->early);
        uint32_t at = early ? i++ : p->early.count-1;
        memmove(p->early.items+at+1,p->early.items+at,(p->early.count-1-at)*sizeof copy);
        p->early.items[at] = copy;
    }
}
/* The secondary program reads the values of a selection in lane x of whole registers. */
static void copy_chosen(Program *p) {
    for (uint32_t i = 0; i < p->early.count; ++i) for (unsigned k = 0; k < 3; ++k) {
        const Step *s = p->early.items+i;
        Read *r = p->early.items[i].in+k;
        if (s->op != MOP_CHOOSE || s->mask & (s->mask-1) || !r->used || !r->web || r->web->half || r->web->bank != BANK_SA || !r->web->term || r->web->term->kind != TERM_UNIFORM || r->web->term->width > 1 || !(r->web->index & 1)) continue;
        unsigned lane = 0;
        while (lane < LANE_W && !(s->mask>>lane & 1)) ++lane;
        if (r->lane[lane] != LANE_X) continue;
        Web *w = NULL;
        for (uint32_t n = 0; n < i && !w; ++n) {
            const Step *x = p->early.items+n;
            if (x->op == MOP_OR && x->in[0].web == r->web) w = x->web;
        }
        if (!w) {
            w = cg_alloc(p->cg,sizeof *w);
            w->words = 1;
            w->even = 1;
            w->bank = BANK_ANY;
            *PUSH(p->cg,p->webs) = w;
            Step copy = {0};
            copy.op = MOP_OR;
            copy.to = copy.from = FORMAT_F32;
            copy.web = w;
            copy.mask = 1;
            copy.term = r->web->term;
            for (unsigned n = 0; n < 3; ++n) memset(copy.in[n].lane,LANE_NONE,4);
            copy.in[0] = *r;
            copy.in[0].lane[0] = LANE_X;
            memset(copy.in[0].lane+1,LANE_NONE,3);
            (void)PUSH(p->cg,p->early);
            memmove(p->early.items+i+1,p->early.items+i,(p->early.count-1-i)*sizeof copy);
            p->early.items[i++] = copy;
            r = p->early.items[i].in+k;
        }
        r->web = w;
        r->uniform = 0;
    }
}
/* A uniform that lies in the second word of a register pair is not copied there. */
static void drop_upper(Program *p) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < p->early.count; ++i) {
        const Step x = p->early.items[i];
        const Read *from = x.in;
        unsigned lane = LANE_X;
        while (lane < LANE_W && from->lane[lane] > LANE_W) ++lane;
        if (!x.term || !x.term->upper || x.term->taken || !from->web || from->web->bank != BANK_SA || !from->web->term || from->web->term->kind != TERM_UNIFORM || !((from->web->index+from->lane[lane]) & 1)) {
            p->early.items[n++] = x;
            continue;
        }
        for (uint32_t k = 0; k < p->main.count; ++k) for (unsigned m = 0; m < 3; ++m) {
            Read *r = p->main.items[k].in+m;
            if (!r->used || r->web != x.web) continue;
            r->web = from->web;
            r->uniform = from->uniform;
            for (unsigned l = 0; l < 4; ++l) if (r->lane[l] == LANE_Y) r->lane[l] = from->lane[lane];
        }
        x.web->used = 0;
    }
    p->early.count = n;
}
/* The third lane of a row that lies in the first word of a register pair is read there. */
static void drop_halves(Program *p) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < p->early.count; ++i) {
        const Step x = p->early.items[i];
        const Read *from = x.in;
        int there = (x.op == MOP_MOVE || x.op == MOP_OR) && x.mask == 1 && x.web && from->web && from->web->bank == BANK_SA && from->web->term && from->web->term->kind == TERM_UNIFORM &&
                    from->lane[0] <= LANE_W && !from->negative && !from->absolute && !((from->web->index+from->lane[0]) & 1);
        Web *row = NULL;
        there = there && x.term && x.term->kind == TERM_COPY && x.term->secondary;
        for (uint32_t k = 0; k < p->webs.count && there; ++k) if (p->webs.items[k]->twin[1] == x.web) row = p->webs.items[k];
        if (!row) { p->early.items[n++] = x; continue; }
        row->twin[1] = from->web;
        row->twin_at[1] = from->lane[0];
        for (unsigned m = 0; m < 2; ++m) for (uint32_t k = 0; k < (m ? p->main.count : p->early.count); ++k) for (unsigned q = 0; q < 3; ++q) {
            Read *r = (m ? p->main.items : p->early.items)[k].in+q;
            if (!r->used || r->web != x.web || (!m && k <= i)) continue;
            r->web = from->web;
            for (unsigned l = 0; l < 4; ++l) if (r->lane[l] <= LANE_W) r->lane[l] = from->lane[0];
        }
        x.web->used = 0;
    }
    p->early.count = n;
}
static unsigned first_lane(const Read *r) {
    for (unsigned l = 0; l < LANE_W; ++l) if (r->lane[l] <= LANE_W) return r->lane[l];
    return r->lane[LANE_W];
}
/* The second operand of a test lies in an even register. */
static void copy_tested(Program *p) {
    for (uint32_t i = 0; i < 3*p->main.count; ++i) {
        const Step *s = p->main.items+i/3;
        Read *r = p->main.items[i/3].in+i%3;
        int filled = i%3 < 2 && s->term && s->term->sparse == 4; /* a scalar operation that gives a constant as well */
        if (filled && !(i%3) && s->term->replicated) continue; /* the first source selects any lane */
        if (!filled && !(i%3 && s->op == MOP_CHOOSE) && !(i%3 == 1 && s->op == MOP_TEST && s->from != FORMAT_S32 && s->from != FORMAT_U8)) continue;
        if (s->op == MOP_CHOOSE) { /* one lane may be odd when the other value has no register or is odd as well */
            const Read *other = s->in+3-i%3;
            if (!other->web) continue;
            if (!(s->mask & (s->mask-1)) && (other->web->bank == BANK_PA || other->web->bank == BANK_SA || (other->web->bank == BANK_NONE && other->web->words == 2)) && !other->web->half && (other->web->index+first_lane(other)) & 1) continue;
        }
        if (s->op == MOP_TEST && s->web) continue;
        if (!r->used || !r->web || r->web->half || r->web->bank != BANK_SA || !r->web->term || r->web->term->kind != TERM_UNIFORM || first_lane(r) > LANE_W || !((r->web->index+first_lane(r)) & 1)) continue;
        for (unsigned l = 0; l < 4; ++l) if (r->lane[l] <= LANE_W && r->lane[l] != first_lane(r)) cg_fail(p->cg,NULL,"the lanes of this selection are not supported");
        Web *w = NULL;
        for (uint32_t k = 0; k < p->early.count && !w; ++k) {
            const Step *x = p->early.items+k;
            if ((x->op == MOP_OR || x->op == MOP_MOVE) && x->in[0].web == r->web && x->in[0].lane[0] == first_lane(r) && x->web->words == 1 && x->web->bank == BANK_NONE) w = x->web;
        }
        if (!w) {
            w = cg_alloc(p->cg,sizeof *w);
            w->words = 1;
            w->even = 1;
            *PUSH(p->cg,p->webs) = w;
            Step *x = PUSH(p->cg,p->early);
            int moved = r->web->term->width > 1 && !(s->op == MOP_TEST && s->detail == TEST_ADD) && (s->op == MOP_TEST ? r->lane[0] != s->in[0].lane[0] : first_lane(r) != LANE_X);
            x->op = moved ? MOP_MOVE : MOP_OR; /* from another lane */
            w->copied = (uint8_t)!moved;
            x->to = x->from = FORMAT_F32;
            x->web = w;
            x->mask = 1;
            x->term = r->web->term;
            for (unsigned k = 0; k < 3; ++k) memset(x->in[k].lane,LANE_NONE,4);
            x->in[0] = *r;
            memset(x->in[0].lane,LANE_NONE,4);
            x->in[0].lane[0] = (uint8_t)first_lane(r);
        }
        if (r->lane[0] > LANE_W) for (unsigned l = 1; l < 4; ++l) { if (r->lane[l] <= LANE_W) r->lane[l] = LANE_X; }
        else r->lane[0] = LANE_X;
        r->web = w;
        r->uniform = 0;
    }
}

/* One instruction moves two lanes of a row when the first one leaves the second word of a register pair. */
static void join_words(Program *p) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < p->early.count; ++i) {
        const Step x = p->early.items[i], *y = p->early.items+i+1;
        const Web *w = x.web;
        p->early.items[n++] = x;
        if (i+1 == p->early.count || !w || w != y->web || w->over || w->half || w->part == 1 || !w->term || w->term->kind != TERM_JOIN) continue;
        const Use *u = w->term->in;
        if (w->words == 4 && x.mask == 1 && u[2].of == u->of && u[3].of == u->of && u[2].lane[0] == LANE_Z && u[3].lane[0] == LANE_W) continue; /* the other lanes stay */
        if ((x.op != MOP_MOVE && x.op != MOP_OR) || (y->op != MOP_MOVE && y->op != MOP_OR) || (x.mask != 1 && x.mask != 4) || y->mask != x.mask<<1) continue;
        unsigned l = x.mask == 1 ? 0 : 2;
        const Read *a = x.in, *b = y->in;
        if (!a->used || !b->used || !a->web || !b->web || a->web->bank != BANK_SA || b->web->bank != BANK_SA || a->negative || a->absolute || b->negative || b->absolute) continue;
        if (!((a->lane[l]+(l || w->part == 2 ? a->web->index : 0)) & 1)) continue;
        Step *z = p->early.items+n-1;
        z->op = MOP_PACK;
        z->twin = 1;
        z->mask |= y->mask;
        z->in[1] = *b;
        ++i;
    }
    p->early.count = n;
}
/* Only copies of the main program read two register pairs at once. For other operations the halves of a row are put side by side. */
static int reads_row(const Steps *s, const Web *w, int copies, uint32_t *first) {
    for (uint32_t i = 0; i < s->count; ++i) for (unsigned k = 0; k < 3; ++k) {
        const Step *x = s->items+i;
        if (!x->in[k].used || x->in[k].web != w || (copies && x->op == MOP_MOVE && x->to == FORMAT_F32)) continue;
        *first = i;
        return 1;
    }
    return 0;
}
static void join_halves(Program *p) {
    for (uint32_t i = 0; i < p->webs.count; ++i) {
        Web *w = p->webs.items[i];
        uint32_t at = 0, first = 0;
        if (!w->twin[0]) continue;
        int early = reads_row(&p->early,w,0,&first);
        if (!early && !reads_row(&p->main,w,1,&first)) continue;
        Web *to = cg_alloc(p->cg,sizeof *to);
        to->words = 4;
        to->used = 1;
        to->last = (uint8_t)!early;
        to->term = w->term;
        *PUSH(p->cg,p->webs) = to;
        for (uint32_t k = 0; k < p->early.count; ++k) {
            Step *x = p->early.items+k;
            for (unsigned h = 0; h < 2; ++h) if (x->web && x->web == w->twin[h]) {
                at = k+1;
                if (!early || !x->web->part) continue;
                x->web = to; /* it is written there at once */
                if (!h) continue;
                x->mask <<= 2;
                for (unsigned m = 0; m < 2; ++m) { memmove(x->in[m].lane+2,x->in[m].lane,2); memset(x->in[m].lane,LANE_NONE,2); }
            }
        }
        for (unsigned h = 0; h < 2; ++h) {
            unsigned lanes = h && w->term->width == 3 ? 1 : 2;
            if (early && w->twin[h]->part) continue;
            Step x = {0};
            x.op = lanes == 1 && !(w->twin_at[h] & 1) ? MOP_OR : MOP_MOVE;
            x.to = x.from = FORMAT_F32;
            x.web = to;
            x.mask = (uint8_t)((lanes == 1 ? 1u : 3u)<<(2*h));
            x.term = w->term;
            for (unsigned m = 0; m < 3; ++m) memset(x.in[m].lane,LANE_NONE,4);
            x.in[0].used = 1;
            x.in[0].web = w->twin[h];
            for (unsigned l = 0; l < lanes; ++l) x.in[0].lane[2*h+l] = (uint8_t)(w->twin_at[h]+l);
            (void)PUSH(p->cg,p->early);
            memmove(p->early.items+at+1,p->early.items+at,(p->early.count-1-at)*sizeof x);
            p->early.items[at++] = x;
        }
        for (unsigned n = 0; n < 2; ++n) for (uint32_t k = 0; k < (n ? p->main.count : p->early.count); ++k) for (unsigned m = 0; m < 3; ++m) {
            Read *r = (n ? p->main.items : p->early.items)[k].in+m;
            if (r->used && r->web == w) r->web = to;
        }
    }
}
/* An operand in an internal register, or a number that may get one. */
static int is_near(const Read *r) { return r->used && r->web && (r->web->bank == BANK_INTERNAL || r->web->bank == BANK_ANY); }
/* Two lanes of an output that lie in different register pairs are read by the first source of a product or a sum only, or beside two internal
 * registers. For other operands they are copied to a pair of their own, which later operations read as well. */
static void copy_crossing(Program *p) {
    Steps *steps = &p->main;
    struct { const Web *from; Web *to; unsigned at; } last = {NULL,NULL,0};
    for (uint32_t i = 0; i < steps->count; ++i) {
        if (last.from && steps->items[i].web == last.from) last.from = NULL;
        if (steps->items[i].op != MOP_MUL && steps->items[i].op != MOP_ADD && steps->items[i].op != MOP_MAD) continue;
        for (unsigned k = steps->items[i].op != MOP_MAD; k < 3; ++k) {
            Step *s = steps->items+i;
            Read *r = s->in+k;
            unsigned lane[4], n = 0;
            for (unsigned l = 0; l < 4; ++l) if (s->mask>>l & 1) lane[n++] = l;
            if (n != 2 || !r->used || !r->web || r->web->bank != BANK_OUTPUT || r->web->half || r->lane[lane[0]] > LANE_W || r->lane[lane[1]] != r->lane[lane[0]]+1) continue;
            unsigned at = (unsigned)r->web->index+r->lane[lane[0]];
            if (!(at & 1)) continue;
            if (s->op == MOP_MAD && k < 2 && is_near(s->in+!k) && is_near(s->in+2)) continue;
            if (last.from != r->web || last.at != at) {
                Web *w = NEW(p->cg,Web);
                w->words = 2;
                w->bank = BANK_NONE;
                w->term = r->web->term;
                *PUSH(p->cg,p->webs) = w;
                Step copy = {0};
                copy.op = MOP_PACK;
                copy.to = copy.from = FORMAT_F32;
                copy.web = w;
                copy.mask = 3;
                copy.term = r->web->term;
                for (unsigned m = 0; m < 3; ++m) memset(copy.in[m].lane,LANE_NONE,4);
                copy.in[0].used = 1;
                copy.in[0].web = r->web;
                for (unsigned l = 0; l < 2; ++l) copy.in[0].lane[l] = r->lane[lane[l]];
                last.from = r->web;
                last.to = w;
                last.at = at;
                PUSH(p->cg,*steps);
                memmove(steps->items+i+1,steps->items+i,(steps->count-1-i)*sizeof copy);
                steps->items[i++] = copy;
                r = steps->items[i].in+k;
            }
            r->web = last.to;
            for (unsigned l = 0; l < 2; ++l) r->lane[lane[l]] = (uint8_t)l;
        }
    }
}
/* Whether x reads the web w. */
static int reads_web(const Step *x, const Web *w) {
    for (unsigned k = 0; k < 3; ++k) if (x->in[k].used && (x->in[k].web == w || x->in[k].beside == w)) return 1;
    return 0;
}
typedef struct { LIST(Web *) webs; uint32_t depth; } Wanted;
/* The uniforms of buffers that a step needs: its own operands first, then those of the operations that compute the others. */
static void want(Program *p, Wanted *found, const Steps *steps, uint32_t at) {
    const Step *x = steps->items+at, *from[3];
    uint32_t place[3], n = 0;
    if (++found->depth > 200) { --found->depth; return; }
    for (unsigned k = 0; k < 3; ++k) {
        Web *w = x->in[k].used ? x->in[k].web : NULL;
        uint32_t i = at;
        for (int more = 1; w && more;) { /* through copies */
            more = 0;
            while (i > 0 && steps->items[i-1].web != w) --i;
            if (!i) break;
            const Step *y = steps->items+--i;
            if ((y->op == MOP_MOVE || y->op == MOP_PACK || y->op == MOP_OR) && y->in[0].used && y->in[0].web && !y->in[1].used) { w = y->in[0].web; more = 1; }
            else { from[n] = y; place[n++] = i; w = NULL; }
        }
        uint32_t k2 = 0;
        while (w && k2 < found->webs.count && found->webs.items[k2] != w) ++k2;
        if (w && k2 == found->webs.count && w->term && w->term->kind == TERM_UNIFORM && in_buffer(p->graph->uniforms.items+w->term->leaf)) *PUSH(p->cg,found->webs) = w;
    }
    for (uint32_t k = 0; k < n; ++k) { (void)from[k]; want(p,found,steps,place[k]); }
    --found->depth;
}
/* The secondary program loads what the program reads from buffers, in front of the first operation there that needs it. */
static void load_buffers(Program *p) {
    const Graph *g = p->graph;
    if (!p->buffers.count) return;
    Wanted found = {0};
    for (uint32_t i = p->main.count; i-- > 0;) want(p,&found,&p->main,i);
    for (uint32_t i = 0; i < p->terms.count; ++i) {
        uint32_t k = 0;
        if (p->terms.items[i]->kind != TERM_UNIFORM || !is_live(p->terms.items[i]->web)) continue;
        while (k < found.webs.count && found.webs.items[k] != p->terms.items[i]->web) ++k;
        if (k == found.webs.count) *PUSH(p->cg,found.webs) = p->terms.items[i]->web;
    }
    for (unsigned n = 0; n < 2; ++n) for (uint32_t i = 0; i < found.webs.count; ++i) {
        const Term *t = found.webs.items[i]->term;
        uint32_t at = 0, buffer = 0;
        if (!t || t->kind != TERM_UNIFORM || t->web != found.webs.items[i] || !is_live(t->web) || !in_buffer(g->uniforms.items+t->leaf) || t->web->loaded) continue;
        const Uniform *u = g->uniforms.items+t->leaf;
        Web *w = t->web;
        while (at < p->early.count && !reads_web(p->early.items+at,w)) ++at;
        if ((at == p->early.count) != (n > 0)) continue; /* those of the main program behind the others */
        while (p->buffers.items[buffer].slot != (uint32_t)u->variable->slot) ++buffer;
        Step x;
        memset(&x,0,sizeof x);
        unsigned lanes = 0;
        for (unsigned l = 0; l < 4; ++l) if (w->lanes>>l & 1) lanes = l+1;
        unsigned words = w->half ? (lanes+1)/2 : lanes;
        x.op = MOP_LOAD;
        x.to = x.from = FORMAT_F32;
        x.mask = (uint8_t)((1u<<(w->half ? 2*words : words))-1);
        x.detail = (uint8_t)words;
        x.alone = 1;
        x.web = w;
        memset(x.rest,LANE_NONE,4);
        for (unsigned k = 0; k < 3; ++k) memset(x.in[k].lane,LANE_NONE,4);
        x.in[1].immediate = 1;
        x.in[1].value[0] = p->uniform_register[t->leaf]+t->row*uniform_shape(p,u).stride;
        x.in[1].value[1] = p->uniform_words+(p->fixed_words-p->buffers.count)+buffer;
        w->loaded = 1;
        w->bank = BANK_NONE;
        w->words = (uint8_t)words;
        w->even = words > 1;
        *PUSH(p->cg,p->early) = x;
        memmove(p->early.items+at+1,p->early.items+at,(p->early.count-1-at)*sizeof x);
        p->early.items[at] = x;
        for (uint32_t k = 0; k < p->early.count; ++k) p->early.items[k].time = k+1;
    }
}
/* The main program loads whole elements of arrays before anything else. */
static void load_indexed(Program *p) {
    const Graph *g = p->graph;
    uint32_t at = 0, words = 0;
    uint8_t *done = cg_alloc(p->cg,p->indexed.count+1);
    LIST(uint32_t) first = {0};
#define OF(i,w) (p->indexed.items[i].term->web == (w))
    for (uint32_t i = 0; i < p->main.count; ++i) for (unsigned k = 0; k < 3; ++k) for (uint32_t n = 0; n < p->indexed.count; ++n) { /* in the order of their use */
        const Read *r = p->main.items[i].in+k;
        const Indexed *x = p->indexed.items+n;
        if (!r->used || !r->web || !is_live(x->term->web) || !(OF(n,r->web) || OF(n,r->beside)) || done[n]) continue;
        *PUSH(p->cg,first) = n;
        for (uint32_t j = 0; j < p->indexed.count; ++j) if (p->indexed.items[j].uniform == x->uniform && p->indexed.items[j].input == x->input && p->indexed.items[j].lane == x->lane) done[j] = 1;
        words += (x->stride+3)/4*4;
    }
#undef OF
    for (uint32_t i = 0; i < p->early.count; ++i) for (unsigned k = 0; k < 3; ++k) for (uint32_t n = 0; n < p->indexed.count; ++n)
        if (p->early.items[i].in[k].used && p->early.items[i].in[k].web && p->early.items[i].in[k].web == p->indexed.items[n].term->web) cg_fail(p->cg,NULL,"this index is not supported");
    if (!first.count) return;
    if (words > 96) cg_fail(p->cg,NULL,"the program needs too many registers");
    p->indexed_words = words;
    for (uint32_t i = 0; i < first.count; ++i) { /* numbers become integers first */
        const Indexed *x = p->indexed.items+first.items[i];
        Web *w = p->index_web[x->input], *raw;
        unsigned lanes = 0;
        if (!x->number || w->raw) continue;
        for (uint32_t j = 0; j < p->indexed.count; ++j) if (p->indexed.items[j].input == x->input && is_live(p->indexed.items[j].term->web)) lanes |= 1u<<p->indexed.items[j].lane;
        raw = NEW(p->cg,Web);
        *PUSH(p->cg,p->webs) = raw;
        raw->bank = BANK_NONE;
        raw->words = lanes & 12 ? 2 : 1;
        raw->half = raw->raw = raw->used = raw->even = 1;
        raw->lanes = (uint8_t)lanes;
        for (unsigned l = 0; l < 4; l += 2) {
            if (!(lanes>>l & 3)) continue;
            Step y;
            memset(&y,0,sizeof y);
            y.op = MOP_PACK;
            y.to = FORMAT_U16;
            y.from = FORMAT_F32;
            y.mask = (uint8_t)(lanes & 3u<<l);
            y.alone = 1;
            y.web = raw;
            memset(y.rest,LANE_NONE,4);
            for (unsigned k = 0; k < 3; ++k) memset(y.in[k].lane,LANE_NONE,4);
            y.in[0].used = 1;
            y.in[0].web = w;
            for (unsigned k = l; k < l+2; ++k) if (lanes>>k & 1) y.in[0].lane[k] = (uint8_t)k;
            *PUSH(p->cg,p->main) = y;
            memmove(p->main.items+at+1,p->main.items+at,(p->main.count-1-at)*sizeof y);
            p->main.items[at++] = y;
        }
        p->index_web[x->input] = raw;
    }
    for (uint32_t i = 0; i < first.count; ++i) {
        const Indexed *x = p->indexed.items+first.items[i];
        const Uniform *u = g->uniforms.items+x->uniform;
        uint32_t buffer = 0;
        words -= (x->stride+3)/4*4;
        while (p->buffers.items[buffer].slot != (uint32_t)u->variable->slot) ++buffer;
        Web *address = NEW(p->cg,Web);
        *PUSH(p->cg,p->webs) = address;
        address->bank = BANK_NONE;
        address->words = 1;
        address->used = 1;
        address->lanes = 1;
        Step y;
        memset(&y,0,sizeof y);
        y.op = MOP_ADDRESS;
        y.to = y.from = FORMAT_U32;
        y.mask = 1;
        y.alone = 1;
        y.web = address;
        memset(y.rest,LANE_NONE,4);
        for (unsigned k = 0; k < 3; ++k) memset(y.in[k].lane,LANE_NONE,4);
        y.in[0].used = 1;
        y.in[0].web = p->index_web[x->input];
        y.in[0].lane[0] = (uint8_t)x->lane;
        y.in[1].immediate = 1;
        y.in[1].value[0] = 4*x->stride;
        y.in[1].value[1] = p->uniform_words+(p->fixed_words-p->buffers.count)+buffer;
        *PUSH(p->cg,p->main) = y;
        memmove(p->main.items+at+1,p->main.items+at,(p->main.count-1-at)*sizeof y);
        p->main.items[at++] = y;
        if (4*x->stride > 63) { /* the instruction takes small numbers only: half of it, twice */
            p->main.items[at-1].in[1].value[0] = y.in[1].value[0] = 2*x->stride;
            y.in[2].used = 1;
            y.in[2].web = address;
            y.in[2].lane[0] = LANE_X;
            *PUSH(p->cg,p->main) = y;
            memmove(p->main.items+at+1,p->main.items+at,(p->main.count-1-at)*sizeof y);
            p->main.items[at++] = y;
            y.in[2].used = 0;
            y.in[2].web = NULL;
            y.in[2].lane[0] = LANE_NONE;
        }
        int silent = 0;
        for (uint32_t j = 0; j < p->indexed.count; ++j) {
            const Indexed *z = p->indexed.items+j;
            if (z->uniform != x->uniform || z->input != x->input || z->lane != x->lane || !is_live(z->term->web)) continue;
            Web *row = z->term->web;
            row->bank = BANK_TEMP;
            row->index = (uint16_t)(words+z->offset%x->stride);
            row->words = 4;
            row->placed = 1;
            y.op = MOP_LOAD;
            y.to = y.from = FORMAT_F32;
            y.mask = 15;
            y.detail = (uint8_t)x->stride;
            y.silent = (uint8_t)silent;
            y.web = row;
            y.in[0].web = address;
            y.in[0].lane[0] = LANE_X;
            y.in[1].value[0] = p->uniform_register[x->uniform]+(x->offset-x->offset%x->stride);
            y.in[1].value[1] = words;
            *PUSH(p->cg,p->main) = y;
            memmove(p->main.items+at+1,p->main.items+at,(p->main.count-1-at)*sizeof y);
            p->main.items[at++] = y;
            silent = 1;
        }
    }
    if (p->temporaries < p->indexed_words) p->temporaries = p->indexed_words;
    for (uint32_t k = 0; k < p->main.count; ++k) p->main.items[k].time = k+1;
}
void cg_layout(Program *p) {
    read_halves(&p->early);
    read_halves(&p->main);
    find_reads(p);
    if (p->tests.count) p->flags |= 8;
    if (p->cg->fragment) p->flags |= 1;
    else {
        p->flags |= 1u<<16;
        place_vertex_inputs(p);
    }
    place_uniforms(p);
    p->reserved_words = p->fixed_words = (p->cg->fragment && p->tests.count)+p->buffers.count; /* a program with a discard has a word of its own there */
    drop_upper(p);
    drop_halves(p);
    join_words(p);
    join_halves(p);
    copy_compared(p,&p->early);
    copy_compared(p,&p->main);
    copy_chosen(p);
    copy_tested(p);
    if (!p->cg->fragment) copy_crossing(p);
    if (!p->cg->fragment) for (uint32_t i = 0; i < p->main.count; ++i) if (p->main.items[i].op == MOP_SAMPLE) { place_samplers(p); break; }
    if (p->cg->fragment) {
        place_samplers(p);
        place_varyings(p);
        for (uint32_t i = 0; i < p->webs.count; ++i) {
            Web *w = p->webs.items[i];
            if (w->over) w->index = (uint16_t)(w->over->index+w->apart);
        }
    }
    place_literals(p);
    load_indexed(p);
    load_buffers(p);
}
