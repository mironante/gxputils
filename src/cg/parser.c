#include "cg.h"
#include <float.h>
#include <string.h>

/* Recursive descent over the preprocessed tokens. Names are bound to their
 * declarations here, types of expressions are computed by the lowering pass. */

enum { MAX_DEPTH = 200 }; /* nested expressions and statements */

typedef struct {
    Cg *cg;
    const Token *at;
    Variable *shadowed; /* local variables in scope, innermost first */
    const Type *object; /* the structure whose method is being read */
    int library;
    unsigned depth;
} Parser;

static Expr *expression(Parser *p);
static Expr *assignment(Parser *p);
static Stmt *statement(Parser *p);

static int is(const Parser *p, uint32_t op) { return p->at->punctuator == op; }
static int is_word(const Parser *p, const char *text) { return cg_is(p->at->name,text); }

static int take(Parser *p, uint32_t op) {
    if (!is(p,op)) return 0;
    ++p->at;
    return 1;
}

static int take_word(Parser *p, const char *text) {
    if (!is_word(p,text)) return 0;
    ++p->at;
    return 1;
}

static void need(Parser *p, uint32_t op, const char *message) {
    if (!take(p,op)) cg_fail(p->cg,p->at,message);
}

static void enter(Parser *p) {
    if (++p->depth > MAX_DEPTH) cg_fail(p->cg,p->at,"the source is nested too deeply");
}

/* Types ------------------------------------------------------------------ */

const Type *cg_type(Cg *cg, Base base, unsigned rows, unsigned columns) {
    if (!rows && columns == 1) columns = 0;
    const Type **slot = &cg->types[base][rows][columns];
    if (!*slot) {
        Type *t = NEW(cg,Type);
        t->base = (uint8_t)base;
        t->rows = (uint8_t)rows;
        t->columns = (uint8_t)columns;
        t->lanes = base == BASE_VOID ? 0 : (rows ? rows : 1)*(columns ? columns : 1);
        *slot = t;
    }
    return *slot;
}

const Type *cg_array(Cg *cg, const Type *element, uint32_t count) {
    Type *t = NEW(cg,Type);
    t->base = BASE_ARRAY;
    t->element = element;
    t->count = count;
    if (count && element->lanes > UINT32_C(65536)/count) cg_fail(cg,NULL,"the array is too large");
    t->lanes = element->lanes*count;
    return t;
}

/* float, float3, half4x4 and so on. */
static const Type *builtin_type(Cg *cg, Name *name) {
    static const struct { const char *text; uint8_t base; } bases[] = {
        {"float",BASE_FLOAT},{"half",BASE_HALF},{"fixed",BASE_FIXED},{"int",BASE_INT},{"bool",BASE_BOOL},
        {"short",BASE_SHORT},{"char",BASE_CHAR},{"void",BASE_VOID},{"sampler1D",BASE_SAMPLER1D},
        {"sampler2D",BASE_SAMPLER2D},{"samplerCUBE",BASE_SAMPLERCUBE},{"isampler1D",BASE_ISAMPLER1D},
        {"isampler2D",BASE_ISAMPLER2D},{"isamplerCUBE",BASE_ISAMPLERCUBE},{"usampler1D",BASE_USAMPLER1D},
        {"usampler2D",BASE_USAMPLER2D},{"usamplerCUBE",BASE_USAMPLERCUBE}
    };
    if (name->type) return name->type;
    for (unsigned i = 0; i < COUNT(bases); ++i) {
        size_t n = strlen(bases[i].text);
        if (name->length < n || memcmp(name->text,bases[i].text,n)) continue;
        const char *s = name->text+n;
        size_t rest = name->length-n;
        unsigned rows = 0, columns = 0;
        int numeric = bases[i].base >= BASE_BOOL && bases[i].base <= BASE_FLOAT;
        if (rest == 1 && numeric && s[0] >= '1' && s[0] <= '4') columns = (unsigned)(s[0]-'0');
        else if (rest == 3 && numeric && s[0] >= '1' && s[0] <= '4' && s[1] == 'x' && s[2] >= '1' && s[2] <= '4') {
            rows = (unsigned)(s[0]-'0');
            columns = (unsigned)(s[2]-'0');
        } else if (rest) continue;
        return name->type = cg_type(cg,(Base)bases[i].base,rows,columns);
    }
    return NULL;
}

/* A type name at the cursor, or NULL. A variable hides a type of the same name. */
static const Type *type_name(Parser *p) {
    if (take_word(p,"struct")) {
        if (!p->at->name || !p->at->name->type) cg_fail(p->cg,p->at,"unknown structure");
        return p->at++->name->type;
    }
    int is_unsigned = take_word(p,"unsigned"), is_signed = !is_unsigned && take_word(p,"signed");
    Name *name = p->at->name;
    const Type *t = name && !name->variable ? builtin_type(p->cg,name) : NULL;
    if (is_unsigned || is_signed) {
        if (!t || t->base < BASE_CHAR || t->base > BASE_INT) return cg_type(p->cg,is_unsigned ? BASE_UINT : BASE_INT,0,0);
        if (is_unsigned) t = cg_type(p->cg,(Base)(t->base+1),t->rows,t->columns);
    }
    if (t) ++p->at;
    return t;
}

static int starts_type(const Parser *p) {
    Name *name = p->at->name;
    return name && !name->variable && (cg_is(name,"struct") || cg_is(name,"unsigned") || cg_is(name,"signed") || builtin_type(p->cg,name));
}

/* Numbers ---------------------------------------------------------------- */

static uint32_t float_bits(float value) {
    uint32_t bits;
    memcpy(&bits,&value,sizeof bits);
    return bits;
}

/* The decimal value rounded once to binary32. Up to 19 digits are exact, the
 * powers of ten up to 10^22 are exact in binary64. */
static float decimal(Parser *p, const Token *t, uint64_t digits, int scale) {
    double value = (double)digits;
    if (!digits) return 0;
    if (scale > 60 || scale < -80) cg_fail(p->cg,t,"number out of range");
    double power = 1;
    for (int i = scale < 0 ? -scale : scale; i > 0; --i) power *= 10;
    value = scale < 0 ? value/power : value*power;
    if (value > FLT_MAX) cg_fail(p->cg,t,"number out of range");
    return (float)value;
}

static Expr *number(Parser *p) {
    const Token *t = p->at++;
    Expr *e = NEW(p->cg,Expr);
    e->kind = EXPR_NUMBER;
    e->at = t;
    const char *s = t->text;
    uint32_t n = t->length, i = 0;
    uint64_t value = 0;
    int hex = n > 2 && s[0] == '0' && (s[1]|32) == 'x', scale = 0, point = 0, exponent = 0, octal = 1;
    if (hex) {
        for (i = 2; i < n; ++i) {
            char c = (char)(s[i]|32);
            int x = c >= '0' && c <= '9' ? c-'0' : c >= 'a' && c <= 'f' ? c-'a'+10 : -1;
            if (x < 0) break;
            value = value*16+(unsigned)x;
            if (value > UINT32_MAX) cg_fail(p->cg,t,"number out of range");
        }
    } else {
        for (; i < n && ((s[i] >= '0' && s[i] <= '9') || (s[i] == '.' && !point)); ++i) {
            if (s[i] == '.') { point = 1; continue; }
            if (s[i] > '7') octal = 0;
            if (value < UINT64_C(1000000000000000000)) { value = value*10+(unsigned)(s[i]-'0'); scale -= point; }
            else scale += !point;
        }
        if (i < n && (s[i]|32) == 'e') {
            int minus = i+1 < n && s[i+1] == '-', sum = 0;
            i += 1+(uint32_t)(i+1 < n && (s[i+1] == '-' || s[i+1] == '+'));
            if (i >= n || s[i] < '0' || s[i] > '9') cg_fail(p->cg,t,"invalid number");
            for (; i < n && s[i] >= '0' && s[i] <= '9'; ++i) if (sum < 1000) sum = sum*10+(s[i]-'0');
            scale += minus ? -sum : sum;
            exponent = 1;
        }
    }
    char suffix = i < n ? (char)(s[i++]|32) : 0;
    if (i < n) cg_fail(p->cg,t,"invalid number suffix");
    if (!hex && (point || exponent)) {
        e->base = suffix == 'h' ? BASE_HALF : suffix == 'x' ? BASE_FIXED : BASE_FLOAT;
        if (suffix && suffix != 'f' && suffix != 'h' && suffix != 'x') cg_fail(p->cg,t,"invalid number suffix");
        /* An unsuffixed constant adapts to the type it meets. */
        e->op = suffix ? 0 : 1;
        e->bits = float_bits(decimal(p,t,value,scale));
        return e;
    }
    if (suffix && suffix != 'u') cg_fail(p->cg,t,"invalid number suffix");
    if (!hex && n > 1 && s[0] == '0') {
        uint64_t v = 0;
        for (uint32_t k = 1; k < n && s[k] >= '0' && s[k] <= '9'; ++k) v = v*8+(unsigned)(s[k]-'0');
        if (!octal) cg_fail(p->cg,t,"invalid octal number");
        value = v;
    }
    if (value > UINT32_MAX) cg_fail(p->cg,t,"number out of range");
    e->base = suffix == 'u' || value > INT32_MAX ? BASE_UINT : BASE_INT;
    e->op = suffix ? 0 : 1;
    e->bits = (uint32_t)value;
    return e;
}

/* Expressions ------------------------------------------------------------ */

static Expr *node(Parser *p, ExprKind kind, const Token *at, uint32_t op, Expr *a, Expr *b) {
    Expr *e = NEW(p->cg,Expr);
    e->kind = (uint8_t)kind;
    e->at = at;
    e->op = op;
    e->a = a;
    e->b = b;
    return e;
}

/* Arguments up to the closing parenthesis or brace, linked by next. */
static Expr *expression_list(Parser *p, uint32_t close) {
    Expr *first = NULL, **link = &first;
    if (take(p,close)) return NULL;
    do {
        if (close == P1('}') && is(p,close)) break; /* a trailing comma */
        const Token *at = p->at;
        *link = close == P1('}') && take(p,P1('{')) ? node(p,EXPR_LIST,at,0,expression_list(p,close),NULL) : assignment(p);
        link = &(*link)->next;
    } while (take(p,P1(',')));
    need(p,close,close == P1('}') ? "expected } after the initializer" : "expected ) after the arguments");
    return first;
}

static Function *method(const Type *object, const Name *name) {
    if (object) for (Function *f = object->record->methods; f; f = f->next) if (f->name == name) return f;
    return NULL;
}

/* The object inside a method. */
static Expr *this_object(Parser *p, const Token *at) {
    Expr *e = node(p,EXPR_NAME,at,0,NULL,NULL);
    e->name = cg_name(p->cg,"this",4);
    e->variable = e->name->variable;
    return e;
}

static Expr *primary(Parser *p) {
    Cg *cg = p->cg;
    const Token *at = p->at;
    if (at->kind == TOKEN_NUMBER) return number(p);
    if (take(p,P1('('))) {
        Expr *e = expression(p);
        need(p,P1(')'),"expected )");
        /* Parentheses keep a comma list or a member access apart from the outside. */
        return e;
    }
    if (at->kind != TOKEN_NAME) cg_fail(cg,at,at->kind == TOKEN_END ? "unexpected end of the source" : "expected an expression");
    if (is_word(p,"true") || is_word(p,"false")) {
        Expr *e = node(p,EXPR_BOOL,at,0,NULL,NULL);
        e->bits = (uint32_t)is_word(p,"true");
        ++p->at;
        return e;
    }
    if (starts_type(p)) {
        const Type *t = type_name(p);
        need(p,P1('('),"expected ( after the type");
        Expr *e = node(p,EXPR_CONSTRUCT,at,0,expression_list(p,P1(')')),NULL);
        e->type = t;
        return e;
    }
    Expr *e = node(p,EXPR_NAME,at,0,NULL,NULL);
    e->name = p->at++->name;
    if (is(p,P1('<')) && !e->name->variable && e->name->length > 3 && !memcmp(e->name->text,"tex",3)) {
        /* tex2D<half4>(...) selects the result type. */
        const Token *back = p->at++;
        e->type = type_name(p);
        if (!e->type || !take(p,P1('>'))) cg_fail(cg,back,"expected a type argument");
    }
    if (take(p,P1('('))) {
        e->kind = EXPR_CALL;
        e->library = (uint8_t)p->library;
        e->a = expression_list(p,P1(')'));
        if (method(p->object,e->name)) e->b = this_object(p,at);
        return e;
    }
    e->variable = e->name->variable;
    if (!e->variable) cg_fail(cg,at,"undeclared identifier");
    if (e->variable->flags & IS_FIELD) {
        e->kind = EXPR_MEMBER;
        e->a = this_object(p,at);
        e->variable = NULL;
    }
    return e;
}

static Expr *postfix(Parser *p) {
    Expr *e = primary(p);
    for (;;) {
        const Token *at = p->at;
        if (take(p,P1('['))) {
            e = node(p,EXPR_INDEX,at,0,e,NULL);
            e->b = expression(p);
            need(p,P1(']'),"expected ]");
        } else if (take(p,P1('.'))) {
            e = node(p,EXPR_MEMBER,at,0,e,NULL);
            if (!p->at->name) cg_fail(p->cg,p->at,"expected a member name");
            e->name = p->at++->name;
            if (take(p,P1('('))) {
                e->kind = EXPR_CALL;
                e->b = e->a;
                e->a = expression_list(p,P1(')'));
            }
        } else if (is(p,P2('+','+')) || is(p,P2('-','-'))) {
            ++p->at;
            e = node(p,EXPR_POSTFIX,at,at->punctuator,e,NULL);
        } else return e;
    }
}

static Expr *unary(Parser *p) {
    const Token *at = p->at;
    uint32_t op = at->punctuator;
    enter(p);
    Expr *e = NULL;
    if (op == P1('-') || op == P1('+') || op == P1('!') || op == P1('~') || op == P2('+','+') || op == P2('-','-')) {
        ++p->at;
        e = node(p,EXPR_UNARY,at,op,unary(p),NULL);
    } else {
        if (op == P1('(')) {
            ++p->at;
            /* (float4)(x) is a cast, (float4(x)) an expression in parentheses. */
            const Token *inside = p->at;
            const Type *t = starts_type(p) ? type_name(p) : NULL;
            while (t && take(p,P1('['))) {
                t = cg_array(p->cg,t,(uint32_t)cg_constant(p->cg,expression(p)));
                need(p,P1(']'),"expected ]");
            }
            if (t && take(p,P1(')'))) {
                e = node(p,EXPR_CAST,at,0,unary(p),NULL);
                e->type = t;
            } else p->at = inside-1;
        }
        if (!e) e = postfix(p);
    }
    --p->depth;
    return e;
}

static Expr *binary(Parser *p, int level) {
    static const struct { uint32_t op; int level; } table[] = {
        {P2('|','|'),1},{P2('&','&'),2},{P1('|'),3},{P1('^'),4},{P1('&'),5},{P2('=','='),6},{P2('!','='),6},
        {P1('<'),7},{P1('>'),7},{P2('<','='),7},{P2('>','='),7},{P2('<','<'),8},{P2('>','>'),8},
        {P1('+'),9},{P1('-'),9},{P1('*'),10},{P1('/'),10},{P1('%'),10}
    };
    Expr *e = unary(p);
    for (;;) {
        const Token *at = p->at;
        int found = 0;
        for (unsigned i = 0; i < COUNT(table); ++i) if (at->punctuator && table[i].op == at->punctuator) found = table[i].level;
        if (found <= level) return e;
        ++p->at;
        enter(p);
        e = node(p,EXPR_BINARY,at,at->punctuator,e,binary(p,found));
        --p->depth;
    }
}

static Expr *assignment(Parser *p) {
    static const uint32_t operators[] = {
        P1('='),P2('+','='),P2('-','='),P2('*','='),P2('/','='),P2('%','='),P2('&','='),P2('|','='),P2('^','='),
        P3('<','<','='),P3('>','>','=')
    };
    enter(p);
    Expr *e = binary(p,0);
    const Token *at = p->at;
    if (take(p,P1('?'))) {
        Expr *yes = expression(p);
        need(p,P1(':'),"expected : in a conditional expression");
        Expr *select = node(p,EXPR_SELECT,at,0,e,yes);
        select->c = assignment(p);
        e = select;
    } else for (unsigned i = 0; i < COUNT(operators); ++i) {
        if (!take(p,operators[i])) continue;
        /* The operator of a compound assignment without its = sign. */
        uint32_t op = i ? operators[i] & (operators[i]>>16 ? 0xffffu : 0xffu) : 0;
        e = node(p,EXPR_ASSIGN,at,op,e,assignment(p));
        break;
    }
    --p->depth;
    return e;
}

static Expr *expression(Parser *p) {
    Expr *e = assignment(p);
    for (const Token *at = p->at; take(p,P1(',')); at = p->at) e = node(p,EXPR_COMMA,at,0,e,assignment(p));
    return e;
}

int64_t cg_constant(Cg *cg, const Expr *e) {
    if (e->kind == EXPR_NUMBER && (e->base == BASE_INT || e->base == BASE_UINT)) return e->base == BASE_INT ? (int32_t)e->bits : (int64_t)e->bits;
    if (e->kind == EXPR_BOOL) return e->bits;
    if (e->kind == EXPR_NAME && e->variable->flags & IS_CONST && e->variable->init && e->variable->type->base <= BASE_UINT &&
        e->variable->type->lanes == 1) return cg_constant(cg,e->variable->init);
    if (e->kind == EXPR_UNARY && e->op == P1('-')) return -cg_constant(cg,e->a);
    if (e->kind == EXPR_UNARY && e->op == P1('+')) return cg_constant(cg,e->a);
    if (e->kind == EXPR_BINARY) {
        int64_t a = cg_constant(cg,e->a), b = cg_constant(cg,e->b);
        if (a > INT32_MAX || a < INT32_MIN || b > INT32_MAX || b < INT32_MIN) cg_fail(cg,e->at,"constant out of range");
        switch (e->op) {
        case P1('+'): return a+b;
        case P1('-'): return a-b;
        case P1('*'): return a*b;
        case P1('/'): if (b) return a/b; break;
        case P1('%'): if (b) return a%b; break;
        case P2('<','<'): if (a >= 0 && b >= 0 && b < 31) return a<<b; break;
        case P2('>','>'): if (a >= 0 && b >= 0 && b < 31) return a>>b; break;
        default: break;
        }
    }
    cg_fail(cg,e->at,"expected a constant integer expression");
}

/* Declarations ----------------------------------------------------------- */

static uint32_t qualifiers(Parser *p) {
    static const struct { const char *text; uint32_t flag; } table[] = {
        {"uniform",IS_UNIFORM},{"const",IS_CONST},{"static",IS_STATIC},{"in",IS_IN},{"out",IS_OUT},{"inout",IS_IN|IS_OUT},
        {"row_major",IS_ROW_MAJOR},{"column_major",IS_COLUMN_MAJOR},{"packed",IS_PACKED},{"extern",0},{"inline",0},{"varying",0},
        {"__nativecolor",IS_NATIVE},{"__msaa",0},{"__regformat",IS_RAW}
    };
    uint32_t flags = 0;
    for (;;) {
        unsigned i = 0;
        while (i < COUNT(table) && !take_word(p,table[i].text)) ++i;
        if (i == COUNT(table)) return flags;
        flags |= table[i].flag;
    }
}

/* : TEXCOORD0, : BUFFER[1], : register(c3) */
static void semantic(Parser *p, Variable *v) {
    v->slot = v->element = -1;
    while (take(p,P1(':'))) {
        int parenthesis = take_word(p,"register") || take_word(p,"packoffset");
        if (parenthesis) need(p,P1('('),"expected (");
        if (!p->at->name) cg_fail(p->cg,p->at,"expected a semantic");
        v->semantic = p->at++->name;
        if (take(p,P1('['))) {
            v->slot = (int32_t)cg_constant(p->cg,expression(p));
            need(p,P1(']'),"expected ]");
            if (take(p,P1('['))) {
                v->element = (int32_t)cg_constant(p->cg,expression(p));
                need(p,P1(']'),"expected ]");
            }
        }
        if (parenthesis) need(p,P1(')'),"expected )");
    }
}

/* Array bounds after a name. The first one may be empty when an initializer follows. */
static const Type *bounds(Parser *p, const Type *t) {
    if (!take(p,P1('['))) return t;
    uint32_t count = 0;
    if (!take(p,P1(']'))) {
        const Token *at = p->at;
        int64_t n = cg_constant(p->cg,expression(p));
        if (n < 1 || n > 65536) cg_fail(p->cg,at,"invalid array size");
        count = (uint32_t)n;
        need(p,P1(']'),"expected ]");
    }
    return cg_array(p->cg,bounds(p,t),count);
}

static void declare(Parser *p, Variable *v) {
    v->hidden = v->name->variable;
    v->name->variable = v;
    if (v->flags & IS_GLOBAL) return;
    v->scope = p->shadowed;
    p->shadowed = v;
}

static void leave_scope(Parser *p, Variable *mark) {
    for (; p->shadowed != mark; p->shadowed = p->shadowed->scope) p->shadowed->name->variable = p->shadowed->hidden;
}

static Variable *variable(Parser *p, const Type *t, uint32_t flags) {
    Variable *v = NEW(p->cg,Variable);
    v->at = p->at;
    v->flags = flags;
    if (!p->at->name) cg_fail(p->cg,p->at,"expected a name");
    v->name = p->at++->name;
    v->type = bounds(p,t);
    if (flags & IS_PACKED && v->type->base != BASE_ARRAY) cg_fail(p->cg,v->at,"only arrays can be packed");
    semantic(p,v);
    return v;
}

static uint32_t list_length(const Expr *e) {
    uint32_t n = 0;
    for (e = e->a; e; e = e->next) ++n;
    return n;
}

/* The declarators behind a type, up to and including the semicolon. */
static Variable *declarators(Parser *p, const Type *t, uint32_t flags) {
    Variable *first = NULL, **link = &first;
    do {
        Variable *v = *link = variable(p,t,flags);
        link = &v->next;
        if (take(p,P1('='))) {
            const Token *at = p->at;
            v->init = take(p,P1('{')) ? node(p,EXPR_LIST,at,0,expression_list(p,P1('}')),NULL) : assignment(p);
        }
        if (v->type->base == BASE_ARRAY && !v->type->count) {
            if (!v->init || v->init->kind != EXPR_LIST || !v->init->a) cg_fail(p->cg,v->at,"the array needs a size");
            v->type = cg_array(p->cg,v->type->element,list_length(v->init));
        }
        if (v->type->base == BASE_VOID) cg_fail(p->cg,v->at,"a variable cannot be void");
        declare(p,v);
    } while (take(p,P1(',')));
    need(p,P1(';'),"expected ; after the declaration");
    return first;
}

static void function(Parser *p, const Type *result, Function **list, const Type *object);
static Stmt *block(Parser *p);

/* Methods see every member, also those declared behind them, so their bodies are read last. */
static void method_body(Parser *p, const Type *object, Function *f) {
    const Token *back = p->at;
    Variable *mark = p->shadowed;
    for (uint32_t i = 0; i < object->record->fields.count; ++i) {
        Variable *v = NEW(p->cg,Variable);
        *v = object->record->fields.items[i];
        v->flags |= IS_FIELD;
        declare(p,v);
    }
    for (Variable *v = f->parameters; v; v = v->next) declare(p,v);
    p->object = object;
    p->at = f->text;
    f->body = block(p);
    p->object = NULL;
    p->at = back;
    leave_scope(p,mark);
}

static void structure(Parser *p) {
    Cg *cg = p->cg;
    Type *t = NEW(cg,Type);
    t->base = BASE_STRUCT;
    t->record = NEW(cg,Struct);
    t->record->name = p->at->name;
    p->at++->name->type = t;
    need(p,P1('{'),"expected {");
    while (!take(p,P1('}'))) {
        uint32_t flags = qualifiers(p);
        const Token *at = p->at;
        const Type *base = type_name(p);
        if (!base) cg_fail(cg,at,"expected a type");
        flags |= qualifiers(p);
        if (p->at->name && p->at[1].punctuator == P1('(')) {
            function(p,base,&t->record->methods,t);
            continue;
        }
        do {
            Variable *v = variable(p,base,flags);
            if (!v->type->lanes) cg_fail(cg,at,"a member needs a complete type");
            v->offset = t->lanes;
            t->lanes += v->type->lanes;
            if (t->lanes > 65536) cg_fail(cg,at,"the structure is too large");
            *PUSH(cg,t->record->fields) = *v;
        } while (take(p,P1(',')));
        need(p,P1(';'),"expected ; after the member");
    }
    for (Function *f = t->record->methods; f; f = f->next) method_body(p,t,f);
}

/* Statements ------------------------------------------------------------- */

static Stmt *new_statement(Parser *p, StmtKind kind) {
    Stmt *s = NEW(p->cg,Stmt);
    s->kind = (uint8_t)kind;
    s->at = p->at;
    return s;
}

static Stmt *simple_statement(Parser *p) {
    Stmt *s = new_statement(p,STMT_EXPRESSION);
    const Token *start = p->at;
    uint32_t flags = qualifiers(p);
    if (starts_type(p)) {
        /* A constructor such as float4(1) can start an expression. */
        const Type *t = type_name(p);
        if (!is(p,P1('('))) {
            s->kind = STMT_DECLARE;
            s->variables = declarators(p,t,flags | qualifiers(p));
            return s;
        }
        p->at = start;
    } else if (flags) cg_fail(p->cg,p->at,"expected a type");
    s->condition = expression(p);
    need(p,P1(';'),"expected ; after the expression");
    return s;
}

static Stmt *block(Parser *p) {
    Stmt *s = new_statement(p,STMT_BLOCK), **link = &s->body;
    Variable *mark = p->shadowed;
    while (!take(p,P1('}'))) {
        if (p->at->kind == TOKEN_END) cg_fail(p->cg,p->at,"expected }");
        *link = statement(p);
        link = &(*link)->next;
    }
    leave_scope(p,mark);
    return s;
}

static Expr *condition(Parser *p) {
    need(p,P1('('),"expected (");
    Expr *e = expression(p);
    need(p,P1(')'),"expected )");
    return e;
}

static Stmt *statement(Parser *p) {
    Stmt *s;
    enter(p);
    if (is(p,P1(';'))) {
        s = new_statement(p,STMT_EMPTY);
        ++p->at;
    } else if (take(p,P1('{'))) s = block(p);
    else if (is_word(p,"if")) {
        s = new_statement(p,STMT_IF);
        ++p->at;
        s->condition = condition(p);
        s->body = statement(p);
        if (take_word(p,"else")) s->otherwise = statement(p);
    } else if (is_word(p,"while")) {
        s = new_statement(p,STMT_FOR);
        ++p->at;
        s->condition = condition(p);
        s->body = statement(p);
    } else if (is_word(p,"for")) {
        s = new_statement(p,STMT_FOR);
        ++p->at;
        Variable *mark = p->shadowed;
        need(p,P1('('),"expected (");
        if (!take(p,P1(';'))) s->init = simple_statement(p);
        if (!is(p,P1(';'))) s->condition = expression(p);
        need(p,P1(';'),"expected ;");
        if (!is(p,P1(')'))) s->step = expression(p);
        need(p,P1(')'),"expected )");
        s->body = statement(p);
        leave_scope(p,mark);
    } else if (is_word(p,"do")) {
        s = new_statement(p,STMT_DO);
        ++p->at;
        s->body = statement(p);
        if (!take_word(p,"while")) cg_fail(p->cg,p->at,"expected while");
        s->condition = condition(p);
        need(p,P1(';'),"expected ;");
    } else if (is_word(p,"return")) {
        s = new_statement(p,STMT_RETURN);
        ++p->at;
        if (!is(p,P1(';'))) s->condition = expression(p);
        need(p,P1(';'),"expected ; after return");
    } else if (is_word(p,"break") || is_word(p,"continue")) {
        s = new_statement(p,is_word(p,"break") ? STMT_BREAK : STMT_CONTINUE);
        ++p->at;
        need(p,P1(';'),"expected ;");
    } else if (is_word(p,"discard")) {
        s = new_statement(p,STMT_DISCARD);
        ++p->at;
        if (!is(p,P1(';'))) s->condition = expression(p);
        need(p,P1(';'),"expected ; after discard");
    } else s = simple_statement(p);
    --p->depth;
    return s;
}

static int same_type(const Type *a, const Type *b) {
    if (a == b) return 1;
    return a->base == BASE_ARRAY && b->base == BASE_ARRAY && a->count == b->count && same_type(a->element,b->element);
}

/* The function behind its result type. A method takes the object as its first parameter. */
static void function(Parser *p, const Type *result, Function **list, const Type *object) {
    Cg *cg = p->cg;
    Function *f = NEW(cg,Function);
    f->at = p->at;
    f->result = result;
    f->name = p->at++->name;
    Variable *mark = p->shadowed, **link = &f->parameters;
    if (object) {
        Variable *v = *link = NEW(cg,Variable);
        v->name = cg_name(cg,"this",4);
        v->type = object;
        v->at = f->at;
        v->flags = IS_IN|IS_OUT;
        link = &v->next;
    }
    ++p->at; /* ( */
    if (is_word(p,"void") && p->at[1].punctuator == P1(')')) ++p->at;
    if (!take(p,P1(')'))) {
        do {
            uint32_t q = qualifiers(p);
            const Token *at = p->at;
            const Type *t = type_name(p);
            if (!t) cg_fail(cg,at,"expected a parameter type");
            q |= qualifiers(p);
            Variable *v;
            if (p->at->name) v = variable(p,t,q);
            else {
                /* A prototype may leave out the name. */
                v = NEW(cg,Variable);
                v->at = at;
                v->flags = q;
                v->type = t;
                v->name = cg_name(cg,"",0);
            }
            if (take(p,P1('='))) v->init = assignment(p);
            *link = v;
            link = &v->next;
            declare(p,v);
        } while (take(p,P1(',')));
        need(p,P1(')'),"expected ) after the parameters");
    }
    Variable returned = {0};
    semantic(p,&returned);
    f->semantic = returned.semantic;
    /* A body completes an earlier prototype. */
    Function **slot = list;
    for (; *slot; slot = &(*slot)->next) {
        const Variable *a = (*slot)->parameters, *b = f->parameters;
        if ((*slot)->name != f->name) continue;
        while (a && b && same_type(a->type,b->type)) { a = a->next; b = b->next; }
        if (a || b) continue;
        if (((*slot)->body && is(p,P1('{'))) || object) cg_fail(cg,f->at,"the function is defined twice");
        break;
    }
    Function *earlier = *slot;
    if (object) {
        need(p,P1('{'),"a method needs a body");
        f->text = p->at;
        for (unsigned depth = 1; depth; ++p->at) {
            if (p->at->kind == TOKEN_END) cg_fail(cg,p->at,"expected }");
            if (is(p,P1('{'))) ++depth;
            if (is(p,P1('}'))) --depth;
        }
    } else if (take(p,P1('{'))) f->body = block(p);
    else need(p,P1(';'),"expected a function body");
    leave_scope(p,mark);
    if (earlier) {
        if (!f->body) return;
        for (Variable *a = f->parameters, *b = earlier->parameters; a; a = a->next, b = b->next) if (!a->init) a->init = b->init;
        Function *next = earlier->next;
        *earlier = *f;
        earlier->next = next;
    } else *slot = f;
}

Function *cg_parse_library(Cg *cg, const Tokens *tokens) {
    Parser state = {0}, *p = &state;
    Function *f = NULL;
    p->cg = cg;
    p->at = tokens->items;
    p->library = 1;
    const Type *t = type_name(p);
    function(p,t,&f,NULL);
    return f;
}

void cg_parse(Cg *cg) {
    Parser state = {0}, *p = &state;
    p->cg = cg;
    p->at = cg->syntax.tokens.items;
    Variable **link = &cg->syntax.globals;
    while (p->at->kind != TOKEN_END) {
        if (take(p,P1(';'))) continue;
        int alias = take_word(p,"typedef");
        uint32_t flags = qualifiers(p);
        const Token *at = p->at;
        if (is_word(p,"struct") && p->at[1].name && p->at[2].punctuator == P1('{')) {
            ++p->at;
            const Type *t;
            at = p->at;
            structure(p);
            t = at->name->type;
            if (take(p,P1(';'))) continue;
            if (alias) {
                if (!p->at->name) cg_fail(cg,p->at,"expected a type name");
                p->at++->name->type = t;
                need(p,P1(';'),"expected ;");
                continue;
            }
            for (*link = declarators(p,t,flags|IS_GLOBAL); *link; link = &(*link)->next) {}
            continue;
        }
        const Type *t = type_name(p);
        if (!t) cg_fail(cg,at,"expected a declaration");
        flags |= qualifiers(p);
        if (!p->at->name) cg_fail(cg,p->at,"expected a name");
        if (alias) {
            Name *name = p->at++->name;
            name->type = bounds(p,t);
            need(p,P1(';'),"expected ;");
        } else if (p->at[1].punctuator == P1('(')) {
            if (flags & IS_NATIVE) cg->native = 1;
            function(p,t,&p->at->name->functions,NULL);
        } else for (*link = declarators(p,t,flags|IS_GLOBAL); *link; link = &(*link)->next) {}
    }
}
