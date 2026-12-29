#include "cg.h"
#include <string.h>

/* Tokens and the preprocessor. Macro expansion follows the C rules: arguments
 * are expanded before substitution, except beside # and ##, and a macro is not
 * expanded inside its own expansion. */

struct Macro {
    Tokens body;
    LIST(Name *) parameters;
    int function, variadic, busy;
};

/* Tokens still to be read. A frame that came from a macro keeps it busy. */
typedef struct Frame {
    const Token *at, *end;
    Macro *macro;
    struct Frame *below;
} Frame;

typedef struct {
    Cg *cg;
    size_t at;
    int first;  /* at the start of a line */
    Token peek; /* the next source token */
    Frame *frame;
} Reader;

static int is_digit(char c) { return c >= '0' && c <= '9'; }
static int is_letter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }

void *cg_alloc(Cg *cg, size_t bytes) {
    enum { ALIGN = 8 };
    size_t start = (cg->used+ALIGN-1) & ~(size_t)(ALIGN-1);
    if (start > cg->capacity || bytes > cg->capacity-start) {
        cg->result = GXP_INSUFFICIENT_MEMORY;
        cg_fail(cg,NULL,"the source needs more working memory");
    }
    cg->used = start+bytes;
    return memset(cg->memory+start,0,bytes);
}

/* Room for one more item. Capacities are powers of two from 8 on. */
void *cg_grow(Cg *cg, void *items, uint32_t count, size_t size) {
    if (count ? count < 8 || (count & (count-1)) : items != NULL) return items;
    void *larger = cg_alloc(cg,(count ? 2*(size_t)count : 8)*size);
    if (count) memcpy(larger,items,count*size);
    return larger;
}

void cg_fail(Cg *cg, const Token *at, const char *message) {
    if (cg->result == GXP_SUCCESS) cg->result = GXP_UNSUPPORTED_SOURCE;
    cg->message = message;
    if (at) cg->error_offset = at->offset;
    longjmp(*cg->stop,1);
}
void cg_retry(Cg *cg) {
    cg->hints.changed = 1;
    longjmp(*cg->stop,1);
}

Name *cg_name(Cg *cg, const char *text, size_t length) {
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < length; ++i) hash = (hash ^ (uint8_t)text[i])*16777619u;
    Name **link = cg->syntax.names + (hash ^ hash>>8 ^ hash>>16)%COUNT(cg->syntax.names);
    for (; *link; link = &(*link)->next)
        if ((*link)->length == length && !memcmp((*link)->text,text,length)) return *link;
    Name *name = *link = NEW(cg,Name);
    name->text = text;
    name->length = (uint32_t)length;
    return name;
}

int cg_is(const Name *name, const char *text) {
    size_t n = strlen(text);
    return name && name->length == n && !memcmp(name->text,text,n);
}

/* One token from text, starting at *at. */
static Token scan(Cg *cg, const char *s, size_t n, size_t *at, int *first) {
    static const char *const operators[] = {
        "<<=",">>=","...","##","++","--","&&","||","==","!=","<=",">=","+=","-=","*=","/=","%=","&=","|=","^=","<<",">>","->"
    };
    Token t = {0};
    size_t i = *at;
    for (;;) {
        if (i >= n) break;
        char c = s[i];
        if (c == '\n') { *first = 1; ++i; }
        else if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') ++i;
        else if (c == '\\' && n-i > 1 && (s[i+1] == '\n' || (s[i+1] == '\r' && n-i > 2 && s[i+2] == '\n'))) i += s[i+1] == '\n' ? 2 : 3;
        else if (c == '/' && n-i > 1 && s[i+1] == '/') { while (i < n && s[i] != '\n') ++i; }
        else if (c == '/' && n-i > 1 && s[i+1] == '*') {
            t.offset = (uint32_t)i;
            for (i += 2; i+1 < n && !(s[i] == '*' && s[i+1] == '/'); ++i) if (s[i] == '\n') *first = 1;
            if (i+1 >= n) cg_fail(cg,&t,"unterminated comment");
            i += 2;
        } else break;
        t.spaced = 1;
    }
    t.first = (uint8_t)*first;
    *first = 0;
    t.offset = (uint32_t)i;
    t.text = s+i;
    if (i >= n) { *at = i; return t; }
    size_t start = i;
    char c = s[i];
    if (is_letter(c)) {
        while (i < n && (is_letter(s[i]) || is_digit(s[i]))) ++i;
        t.kind = TOKEN_NAME;
        t.name = cg_name(cg,s+start,i-start);
    } else if (is_digit(c) || (c == '.' && n-i > 1 && is_digit(s[i+1]))) {
        while (i < n && (is_letter(s[i]) || is_digit(s[i]) || s[i] == '.' ||
                         ((s[i] == '+' || s[i] == '-') && (s[i-1] == 'e' || s[i-1] == 'E') && s[start+1] != 'x' && s[start+1] != 'X'))) ++i;
        t.kind = TOKEN_NUMBER;
    } else if (c == '"') {
        for (++i; i < n && s[i] != '"' && s[i] != '\n'; ++i) if (s[i] == '\\' && i+1 < n) ++i;
        t.kind = i < n && s[i] == '"' ? TOKEN_STRING : TOKEN_OTHER;
        if (t.kind == TOKEN_STRING) ++i;
    } else {
        size_t size = 1;
        for (unsigned k = 0; k < COUNT(operators); ++k) {
            size_t m = strlen(operators[k]);
            if (n-i >= m && !memcmp(s+i,operators[k],m)) { size = m; break; }
        }
        t.kind = c > ' ' && c < 127 ? TOKEN_PUNCTUATOR : TOKEN_OTHER;
        for (size_t k = size; k-- > 0;) t.punctuator = t.punctuator<<8 | (uint8_t)s[i+k];
        i += size;
    }
    t.length = (uint32_t)(i-start);
    *at = i;
    return t;
}

void cg_scan_text(Cg *cg, const char *text, size_t length, const Token *at, Tokens *out) {
    size_t i = 0;
    int first = 0;
    Token t;
    do {
        t = scan(cg,text,length,&i,&first);
        t.offset = at ? at->offset : 0;
        *PUSH(cg,*out) = t;
    } while (t.kind != TOKEN_END);
}

static Token read_source(Reader *r) {
    Token t = r->peek;
    r->peek = scan(r->cg,r->cg->source,r->cg->length,&r->at,&r->first);
    return t;
}

static const Token *next_token(Reader *r) {
    while (r->frame && r->frame->at == r->frame->end) {
        if (r->frame->macro) r->frame->macro->busy = 0;
        r->frame = r->frame->below;
    }
    return r->frame ? r->frame->at : NULL;
}

static void push_frame(Reader *r, const Token *items, uint32_t count, Macro *macro) {
    Frame *f = NEW(r->cg,Frame);
    f->at = items;
    f->end = items ? items+count : items;
    f->macro = macro;
    f->below = r->frame;
    r->frame = f;
    if (macro) macro->busy = 1;
}

static void expand(Cg *cg, const Token *items, uint32_t count, Tokens *out);

/* Joins the spelling of two tokens, for ##. */
static Token paste(Cg *cg, const Token *a, const Token *b) {
    size_t n = (size_t)a->length+b->length;
    char *text = cg_alloc(cg,n+1);
    memcpy(text,a->text,a->length);
    memcpy(text+a->length,b->text,b->length);
    size_t at = 0;
    int first = 0;
    Token t = scan(cg,text,n,&at,&first);
    if (at != n) cg_fail(cg,a,"## does not form a token");
    t.offset = a->offset;
    t.spaced = a->spaced;
    return t;
}

static Token quote(Cg *cg, const Token *hash, const Token *items, uint32_t count) {
    size_t n = 2;
    for (uint32_t i = 0; i < count; ++i) n += 2*(size_t)items[i].length+1;
    char *text = cg_alloc(cg,n), *p = text;
    *p++ = '"';
    for (uint32_t i = 0; i < count; ++i) {
        if (i && items[i].spaced) *p++ = ' ';
        for (uint32_t k = 0; k < items[i].length; ++k) {
            char c = items[i].text[k];
            if (items[i].kind == TOKEN_STRING && (c == '"' || c == '\\')) *p++ = '\\';
            *p++ = c;
        }
    }
    *p++ = '"';
    Token t = *hash;
    t.kind = TOKEN_STRING;
    t.text = text;
    t.length = (uint32_t)(p-text);
    return t;
}

/* Reads the arguments of a macro call, the cursor is behind the name. */
static Tokens *arguments(Reader *r, const Macro *m, const Token *name) {
    Tokens *list = cg_alloc(r->cg,(m->parameters.count+1)*sizeof *list);
    uint32_t index = 0, depth = 0;
    ++r->frame->at; /* ( */
    for (;;) {
        const Token *t = next_token(r);
        if (!t) cg_fail(r->cg,name,"unterminated macro call");
        ++r->frame->at;
        uint32_t p = t->punctuator;
        if (p == P1(')') && !depth) break;
        if (p == P1('(')) ++depth;
        if (p == P1(')')) --depth;
        if (p == P1(',') && !depth && !(m->variadic && index+1 == m->parameters.count)) {
            if (++index >= m->parameters.count) cg_fail(r->cg,name,"too many macro arguments");
            continue;
        }
        *PUSH(r->cg,list[index]) = *t;
    }
    if (index+1 < m->parameters.count && !(m->variadic && index+2 == m->parameters.count)) cg_fail(r->cg,name,"too few macro arguments");
    if (!m->parameters.count && list[0].count) cg_fail(r->cg,name,"too many macro arguments");
    return list;
}

static int parameter_index(const Macro *m, const Token *t) {
    if (t->kind == TOKEN_NAME) for (uint32_t i = 0; i < m->parameters.count; ++i) if (m->parameters.items[i] == t->name) return (int)i;
    return -1;
}

static void substitute(Cg *cg, Macro *m, const Token *use, const Tokens *args, Tokens *out) {
    const Token *body = m->body.items;
    for (uint32_t i = 0; i < m->body.count; ++i) {
        const Token *t = body+i;
        uint32_t before = out->count;
        int joined = i && body[i-1].punctuator == P2('#','#');
        int joins = i+1 < m->body.count && body[i+1].punctuator == P2('#','#');
        int k = args ? parameter_index(m,t) : -1;
        if (t->punctuator == P2('#','#')) continue;
        if (args && t->punctuator == P1('#') && i+1 < m->body.count && (k = parameter_index(m,t+1)) >= 0) {
            *PUSH(cg,*out) = quote(cg,t,args[k].items,args[k].count);
            ++i;
        } else if (k >= 0 && (joined || joins)) {
            for (uint32_t j = 0; j < args[k].count; ++j) *PUSH(cg,*out) = args[k].items[j];
        } else if (k >= 0) expand(cg,args[k].items,args[k].count,out);
        else *PUSH(cg,*out) = *t;
        if (out->count > before) {
            out->items[before].spaced = t->spaced;
            if (joined && before) {
                /* The right side moves into the token on its left. */
                out->items[before-1] = paste(cg,out->items+before-1,out->items+before);
                memmove(out->items+before,out->items+before+1,(out->count-before-1)*sizeof *out->items);
                --out->count;
            }
        }
    }
    for (uint32_t i = 0; i < out->count; ++i) {
        out->items[i].offset = use->offset;
        out->items[i].first = 0;
    }
}

static void expand(Cg *cg, const Token *items, uint32_t count, Tokens *out) {
    Reader r = {0};
    r.cg = cg;
    push_frame(&r,items,count,NULL);
    for (const Token *t; (t = next_token(&r)) != NULL;) {
        ++r.frame->at;
        Macro *m = t->kind == TOKEN_NAME ? t->name->macro : NULL;
        if (m && !m->busy) {
            const Token *after = m->function ? next_token(&r) : NULL;
            if (!m->function || (after && after->punctuator == P1('('))) {
                Tokens result = {0};
                substitute(cg,m,t,m->function ? arguments(&r,m,t) : NULL,&result);
                push_frame(&r,result.items,result.count,m);
                continue;
            }
        }
        if (cg_is(t->name,"__LINE__")) {
            uint32_t line = 1, n = 0;
            for (uint32_t i = 0; i < t->offset; ++i) line += cg->source[i] == '\n';
            char digits[10], *text = cg_alloc(cg,sizeof digits);
            do digits[n++] = (char)('0'+line%10); while (line /= 10);
            for (uint32_t i = 0; i < n; ++i) text[i] = digits[n-1-i];
            Token number = *t;
            number.kind = TOKEN_NUMBER;
            number.name = NULL;
            number.text = text;
            number.length = n;
            *PUSH(cg,*out) = number;
        } else *PUSH(cg,*out) = *t;
    }
}

/* #if expressions, by precedence climbing over expanded tokens. */
typedef struct { Cg *cg; const Token *at, *end, *line; } Condition;

static int64_t condition(Condition *c, int level);

static int64_t condition_atom(Condition *c) {
    if (c->at == c->end) cg_fail(c->cg,c->line,"incomplete preprocessor expression");
    const Token *t = c->at++;
    if (t->punctuator == P1('!')) return !condition_atom(c);
    if (t->punctuator == P1('-')) return -condition_atom(c);
    if (t->punctuator == P1('+')) return condition_atom(c);
    if (t->punctuator == P1('~')) return ~condition_atom(c);
    if (t->punctuator == P1('(')) {
        int64_t v = condition(c,0);
        if (c->at == c->end || c->at++->punctuator != P1(')')) cg_fail(c->cg,c->line,"expected ) in preprocessor expression");
        return v;
    }
    if (t->kind == TOKEN_NAME) return 0;
    if (t->kind != TOKEN_NUMBER) cg_fail(c->cg,c->line,"invalid preprocessor expression");
    int64_t v = 0;
    uint32_t i = 0, radix = 10;
    if (t->length > 1 && t->text[0] == '0') { radix = (t->text[1]|32) == 'x' ? 16 : 8; i = radix == 16 ? 2 : 1; }
    for (; i < t->length; ++i) {
        char d = t->text[i];
        int x = is_digit(d) ? d-'0' : (d|32) >= 'a' && (d|32) <= 'f' ? (d|32)-'a'+10 : 99;
        if (x >= (int)radix) break;
        if (v > INT64_MAX/32) cg_fail(c->cg,t,"number out of range");
        v = v*radix+x;
    }
    for (; i < t->length; ++i) if (!strchr("uUlL",t->text[i])) cg_fail(c->cg,t,"invalid integer in preprocessor expression");
    return v;
}

static int64_t condition(Condition *c, int level) {
    static const struct { uint32_t op; int level; } table[] = {
        {P2('|','|'),1},{P2('&','&'),2},{P1('|'),3},{P1('^'),4},{P1('&'),5},{P2('=','='),6},{P2('!','='),6},
        {P1('<'),7},{P1('>'),7},{P2('<','='),7},{P2('>','='),7},{P2('<','<'),8},{P2('>','>'),8},
        {P1('+'),9},{P1('-'),9},{P1('*'),10},{P1('/'),10},{P1('%'),10}
    };
    int64_t a = condition_atom(c);
    while (c->at != c->end) {
        uint32_t op = c->at->punctuator;
        if (op == P1('?') && level == 0) {
            ++c->at;
            int64_t yes = condition(c,0);
            if (c->at == c->end || c->at++->punctuator != P1(':')) cg_fail(c->cg,c->line,"expected : in preprocessor expression");
            int64_t no = condition(c,0);
            return a ? yes : no;
        }
        int found = 0;
        for (unsigned i = 0; i < COUNT(table); ++i) if (table[i].op == op) found = table[i].level;
        if (!found || found <= level) break;
        ++c->at;
        int64_t b = condition(c,found);
        if ((op == P1('/') || op == P1('%')) && (!b || (b == -1 && a == INT64_MIN))) cg_fail(c->cg,c->line,"division by zero in preprocessor expression");
        uint64_t x = (uint64_t)a, y = (uint64_t)b;
        switch (op) {
        case P2('|','|'): a = a || b; break;
        case P2('&','&'): a = a && b; break;
        case P1('|'): a |= b; break;
        case P1('^'): a ^= b; break;
        case P1('&'): a &= b; break;
        case P2('=','='): a = a == b; break;
        case P2('!','='): a = a != b; break;
        case P1('<'): a = a < b; break;
        case P1('>'): a = a > b; break;
        case P2('<','='): a = a <= b; break;
        case P2('>','='): a = a >= b; break;
        case P2('<','<'): a = (int64_t)(x << (y&63)); break;
        case P2('>','>'): a = (int64_t)(x >> (y&63)); break;
        case P1('+'): a = (int64_t)(x+y); break;
        case P1('-'): a = (int64_t)(x-y); break;
        case P1('*'): a = (int64_t)(x*y); break;
        case P1('/'): a /= b; break;
        default: a %= b; break;
        }
    }
    return a;
}

static int evaluate(Cg *cg, const Tokens *line, const Token *directive) {
    Tokens raw = {0}, expanded = {0};
    for (uint32_t i = 1; i < line->count; ++i) {
        Token t = line->items[i];
        if (cg_is(t.name,"defined")) {
            int parenthesis = i+1 < line->count && line->items[i+1].punctuator == P1('(');
            uint32_t at = i+1+(uint32_t)parenthesis;
            if (at+(uint32_t)parenthesis >= line->count || !line->items[at].name) cg_fail(cg,directive,"defined needs a name");
            t.kind = TOKEN_NUMBER;
            t.text = line->items[at].name->macro ? "1" : "0";
            t.length = 1;
            t.name = NULL;
            i = at+(uint32_t)parenthesis;
        }
        *PUSH(cg,raw) = t;
    }
    expand(cg,raw.items,raw.count,&expanded);
    Condition c = {cg,expanded.items,expanded.items ? expanded.items+expanded.count : NULL,directive};
    int value = condition(&c,0) != 0;
    if (c.at != c.end) cg_fail(cg,directive,"unexpected text in preprocessor expression");
    return value;
}

static void define(Cg *cg, const Tokens *line, const Token *directive) {
    if (line->count < 2 || !line->items[1].name) cg_fail(cg,directive,"#define needs a name");
    Macro *m = NEW(cg,Macro);
    uint32_t i = 2;
    if (i < line->count && line->items[i].punctuator == P1('(') && !line->items[i].spaced) {
        m->function = 1;
        for (++i; i < line->count && line->items[i].punctuator != P1(')'); ++i) {
            const Token *t = line->items+i;
            if (t->punctuator == P3('.','.','.')) {
                m->variadic = 1;
                *PUSH(cg,m->parameters) = cg_name(cg,"__VA_ARGS__",11);
            } else if (t->name) *PUSH(cg,m->parameters) = t->name;
            else cg_fail(cg,t,"invalid macro parameter");
            if (i+1 < line->count && line->items[i+1].punctuator == P1(',')) ++i;
        }
        if (i++ >= line->count) cg_fail(cg,directive,"expected ) after macro parameters");
    }
    for (; i < line->count; ++i) *PUSH(cg,m->body) = line->items[i];
    line->items[1].name->macro = m;
}

void cg_tokenize(Cg *cg) {
    enum { MAX_NESTING = 64 };
    /* For each open #if: whether this branch is read, and whether one was. */
    uint8_t reading[MAX_NESTING+1] = {1}, taken[MAX_NESTING+1] = {0}, last[MAX_NESTING+1] = {0};
    unsigned depth = 0;
    Tokens text = {0};
    Reader r = {0};
    r.cg = cg;
    r.first = 1;
    read_source(&r);
    for (;;) {
        int directive = r.peek.first && r.peek.punctuator == P1('#');
        if (directive || r.peek.kind == TOKEN_END) {
            expand(cg,text.items,text.count,&cg->syntax.tokens);
            text.count = 0;
            text.items = NULL;
        }
        if (r.peek.kind == TOKEN_END) break;
        if (!directive) {
            Token t = read_source(&r);
            if (reading[depth]) *PUSH(cg,text) = t;
            continue;
        }
        Token hash = read_source(&r);
        Tokens line = {0};
        while (r.peek.kind != TOKEN_END && !r.peek.first) *PUSH(cg,line) = read_source(&r);
        if (!line.count) continue;
        const Name *name = line.items[0].name;
        int is_if = cg_is(name,"if"), is_def = cg_is(name,"ifdef"), is_not = cg_is(name,"ifndef");
        if (is_if || is_def || is_not) {
            if (depth == MAX_NESTING) cg_fail(cg,&hash,"#if nesting is too deep");
            int value = 0;
            if (reading[depth]) {
                if (!is_if && (line.count < 2 || !line.items[1].name)) cg_fail(cg,&hash,"#ifdef needs a name");
                value = is_if ? evaluate(cg,&line,&hash) : (line.items[1].name->macro != NULL) == is_def;
            }
            ++depth;
            reading[depth] = (uint8_t)value;
            /* A skipped group counts as taken, so none of its branches is read. */
            taken[depth] = (uint8_t)(value || !reading[depth-1]);
            last[depth] = 0;
        } else if (cg_is(name,"elif") || cg_is(name,"else")) {
            int is_else = cg_is(name,"else");
            if (!depth || last[depth]) cg_fail(cg,&hash,"unexpected #else or #elif");
            reading[depth] = (uint8_t)(!taken[depth] && (is_else || evaluate(cg,&line,&hash)));
            taken[depth] |= reading[depth];
            last[depth] = (uint8_t)is_else;
        } else if (cg_is(name,"endif")) {
            if (!depth) cg_fail(cg,&hash,"unexpected #endif");
            --depth;
        } else if (reading[depth]) {
            if (cg_is(name,"define")) define(cg,&line,&hash);
            else if (cg_is(name,"undef")) {
                if (line.count < 2 || !line.items[1].name) cg_fail(cg,&hash,"#undef needs a name");
                line.items[1].name->macro = NULL;
            } else if (cg_is(name,"include")) cg_fail(cg,&hash,"#include is not supported");
            else if (cg_is(name,"error")) cg_fail(cg,&hash,"#error");
            else if (!cg_is(name,"pragma") && !cg_is(name,"line") && !cg_is(name,"warning")) cg_fail(cg,&hash,"unknown preprocessor directive");
        }
    }
    if (depth) cg_fail(cg,&r.peek,"#endif is missing");
    *PUSH(cg,cg->syntax.tokens) = r.peek;
}
