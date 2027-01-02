#include "terms.h"
#include <string.h>

/* Joins steps into pairs, places the virtual registers and writes machine
 * instructions. Vectors take their internal registers first. Single lanes that
 * may lie anywhere follow when the pairs are known. */

enum { NEVER = 0x7fffffff, WINDOW = 5, MAX_WORDS = 128 };

typedef struct {
    Program *p;
    Cg *cg;
    Steps *steps;
    int secondary;
    Web *color;        /* its register is kept free for it, as long as others are */
    unsigned reserved;
    const Web *sum;    /* the first value that keeps out of it, also when a pair places it */
    struct { Web *web; const Web *of, *until; } ghosts[4]; /* registers that vectors had before they gave way to others: numbers stay out of them so long */
    unsigned haunted;
    unsigned avoided;  /* internal registers that the other half of a pair reads */
} Assign;

static int reads_web(const Step *s, const Web *w) {
    for (unsigned k = 0; k < 3; ++k) if (s->in[k].used && s->in[k].web == w) return 1;
    return 0;
}
static int is_function(unsigned op) { return op >= MOP_RCP && op <= MOP_EXP; }
static unsigned lane_count(unsigned mask) { return (mask & 1)+(mask>>1 & 1)+(mask>>2 & 1)+(mask>>3 & 1); }
static int is_inside(const Web *w) { return w && w->bank == BANK_INTERNAL; }

/* When the last part of a vector of three lanes is computed that lies in unified registers because all internal ones were needed
 * later. Its register is chosen as if one operation computed all of it. */
static uint32_t last_part(const Assign *a, const Web *w) {
    uint32_t last = w->born;
    if (!a->p->cg->fragment || a->secondary || w->bank != BANK_NONE || w->words < 3 || !w->term || w->term->width != 3) return last;
    for (uint32_t i = 0; i < a->steps->count; ++i) if (a->steps->items[i].web == w && a->steps->items[i].term == w->term) last = a->steps->items[i].time;
    return last;
}
/* The time runs in issues. Both halves of a pair have the same time. */
static void find_lives(Assign *a) {
    uint32_t time = 0;
    for (uint32_t i = 0; i < a->p->webs.count; ++i) {
        Web *w = a->p->webs.items[i];
        w->born = NEVER;
        w->dies = 0;
        w->used = 0;
    }
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        Step *s = a->steps->items+i;
        s->time = time;
        for (unsigned k = 0; k < 3; ++k) {
            Web *w = s->in[k].used ? s->in[k].web : NULL;
            if (w) { w->used = 1; if (w->dies < time) w->dies = time; }
            if (w && (w = s->in[k].beside) != NULL) { w->used = 1; if (w->dies < time) w->dies = time; }
        }
        for (unsigned k = 0; k < 2; ++k) if (s->ends[k] && s->ends[k]->dies < time) s->ends[k]->dies = time;
        if (s->web) {
            s->web->used = 1;
            if (s->web->born == NEVER) s->web->born = time;
            if (s->web->dies < time) s->web->dies = time;
        }
        time += !s->dual;
    }
    for (unsigned k = 0; k < a->haunted; ++k) {
        Web *w = a->ghosts[k].web;
        w->used = 1;
        w->born = last_part(a,a->ghosts[k].of);
        w->dies = a->ghosts[k].until ? a->ghosts[k].until->born : a->ghosts[k].of->dies;
        if (w->dies < w->born) w->dies = w->born;
    }
    if (!a->secondary) return;
    /* What the main program reads stays. */
    for (uint32_t i = 0; i < a->p->main.count; ++i) for (unsigned k = 0; k < 3; ++k) {
        const Read *r = a->p->main.items[i].in+k;
        if (r->used && r->web) r->web->dies = NEVER;
    }
}

static int overlap(const Web *a, const Web *b) { return (a->born < b->dies && b->born < a->dies) || a->born == b->born; }

/* A single value takes a lane of a vector that is not written before the value has been read. */
static unsigned read_mask(const Read *r);
/* Whether t is computed from x by operations on single lanes. */
static int is_part_of(const Term *t, const Term *x, unsigned depth) {
    if (t == x) return 1;
    if (!depth || term_is_leaf(t) || t->width != 1) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (is_part_of(t->in[k].of,x,depth-1)) return 1;
    return 0;
}
/* Whether a number that is computed from x is a factor of all three lanes of the product t. */
static int is_factor_of(const Term *t, const Term *x) {
    if (term_is_leaf(t) || t->width != 3 || t->kind != TERM_MUL) return 0;
    for (unsigned k = 0; k < 2; ++k) if (t->in[k].of->width == 1 && is_part_of(t->in[k].of,x,8)) return 1;
    return 0;
}
/* Whether t is one factor of the last operation x, which adds a vector to the product. */
static int scales_sum(const Term *t, const Term *x) { return x->kind == TERM_MAD && x->width == 3 && (x->in[0].of == t) != (x->in[1].of == t); }
/* The square of a length. */
static int is_norm(const Term *t) {
    return t->kind == TERM_DOT && t->in[0].of == t->in[1].of;
}
/* Whether one factor of the product t has the first lanes of the color x, whose last one the other factor keeps. */
static int is_taken_apart(const Term *t, const Term *x) {
    for (unsigned k = 0; k < 2 && t->kind == TERM_MUL; ++k) {
        const Term *row = t->in[k].of, *other = t->in[!k].of;
        if (row->kind == TERM_JOIN && row->width == 4 && row->in[0].of == x && row->in[2].of == x && row->in[3].of != x && other->kind == TERM_JOIN && other->width == 4 && other->in[3].of == x) return 1;
    }
    return 0;
}
/* A number that leads to the gray of a color, or is a factor of its other lanes when nothing else is done with it, takes the first lane of the vector that keeps the alpha, as soon as nothing reads this lane. */
static int lies_in_front(const Assign *a, const Web *w, const Web *x) {
    if (!a->p->cg->fragment || a->steps != &a->p->main || !x->term || x->words != 4 || x->half || !w->term || w->term->width != 1 || w->half || w->words != 1 || w->term->kind == TERM_COPY || term_is_leaf(w->term) || w->born <= x->born || w->flag) return 0;
    int leads = 0;
    for (uint32_t i = 0; i < a->p->webs.count && !leads; ++i) {
        const Web *y = a->p->webs.items[i];
        const Term *t = y->host == x ? y->term : NULL;
        if (!t || t->kind != TERM_JOIN || t->width != 4 || t->in[0].of != t->in[2].of) continue;
        leads = t->in[2].lane[0] == LANE_NONE ? is_part_of(t->in[0].of,w->term,8) : t->users.count == 1 && ((is_taken_apart(t->users.items[0],x->term) && !is_norm(w->term) && !scales_sum(w->term,t->in[0].of)) || (t->users.items[0]->kind == TERM_COPY && t->users.items[0]->color && is_factor_of(t->in[0].of,w->term)));
    }
    if (!leads) return 0;
    uint32_t again = NEVER; /* when the lane gets its next value */
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *s = a->steps->items+i;
        if (s->web == w && s->mask != 1) return 0;
        if (s->web == x && s->mask & 1 && s->time > w->born && s->time < again) again = s->time;
    }
    if (again < w->dies) return 0;
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *s = a->steps->items+i;
        for (unsigned k = 0; k < 3; ++k) if (s->in[k].used && s->in[k].web == x && read_mask(s->in+k) & 1 && s->time > w->born && s->time <= again) return 0;
    }
    return 1;
}
static int ends_block(const Step *s);
/* The first lanes of such a register are free as soon as the other factor of the color has them. */
static int follows_loan(const Assign *a, const Web *w, const Web *x) {
    if (!x->term || x->term->lent != 1 || x->term->web != x || !w->term || w->term->width != 1 || w->half || w->words != 1 || w->flag || w->term->kind == TERM_COPY || term_is_leaf(w->term) || w->born <= x->born || scales_sum(w->term,x->term->in[0].of)) return 0;
    uint32_t again = NEVER;
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *s = a->steps->items+i;
        if (s->web == w && s->mask != 1) return 0;
        if (s->web == x && s->mask & 1 && s->time > w->born && s->time < again) again = s->time;
    }
    if (again < w->dies) return 0;
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *s = a->steps->items+i;
        for (unsigned k = 0; k < 3; ++k) if (s->in[k].used && s->in[k].web == x && read_mask(s->in+k) & 1 && s->time > w->born && s->time <= again) return 0;
    }
    return 1;
}
static int lies_beside(const Assign *a, const Web *w, const Web *x) {
    unsigned lanes = 0;
    if (lies_in_front(a,w,x) || follows_loan(a,w,x)) return 1;
    if (!a->p->cg->fragment || a->steps != &a->p->main || !x->term || x->term->kind != TERM_JOIN || !x->term->opened || !w->term || w->term->width != 1 || w->term->kind == TERM_COPY || term_is_leaf(w->term) || w->born <= x->born) return 0;
    for (uint32_t i = 0; i < a->steps->count; ++i) if (a->steps->items[i].web == w) lanes |= a->steps->items[i].mask;
    if (lanes != 1) return 0;
    for (uint32_t i = 0; i < a->steps->count; ++i) if (a->steps->items[i].web == x && a->steps->items[i].mask & lanes && a->steps->items[i].time < w->dies) return 0;
    return 1;
}
/* A variable that is only held for the load which takes its register gives it to the number that is computed from it last, and in vertex
 * programs to any number behind its last reader. */
static int takes_over(const Assign *a, const Web *w, const Web *x) {
    if (a->secondary || !w->term || w->term->width != 1 || w->words != 1 || x->dies <= w->born || (!a->p->cg->fragment && (!x->term || !term_is_leaf(x->term)))) return 0;
    int reads = 0;
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *s = a->steps->items+i;
        if (s->web == x && s->op != MOP_MOVE) return 0;
        if (!reads_web(s,x)) continue;
        if (s->time > w->born) return 0;
        reads |= !a->p->cg->fragment || (s->web == w && s->time == w->born && !s->dual && !(i && s[-1].dual));
    }
    return reads;
}
/* Internal registers that w cannot take. */
/* Whether x is the register of a color of which another factor has the first lanes. */
static int shares_color(const Assign *a, const Web *x) {
    if (x->term && x->term->lent == 1 && x->term->web == x) return 1;
    for (uint32_t i = 0; i < a->p->webs.count; ++i) {
        const Web *y = a->p->webs.items[i];
        if (y->host == x && y->term && y->term->kind == TERM_JOIN && y->term->users.count == 1 && is_taken_apart(y->term->users.items[0],x->term)) return 1;
    }
    return 0;
}
static unsigned taken_with(const Assign *a, const Web *w, int apart) {
    unsigned taken = 0;
    for (uint32_t k = 0; k < a->p->webs.count; ++k) {
        const Web *x = a->p->webs.items[k];
        if (x != w && x->used && x->placed && is_inside(x) && overlap(w,x) && (!lies_beside(a,w,x) || (apart && shares_color(a,x))) && !takes_over(a,w,x)) taken |= 1u<<x->index;
    }
    return taken;
}
/* The registers that the operands of a number leave when it is computed, and the one of a second factor. */
static unsigned left_by_operands(const Assign *a, const Web *w, int *second) {
    unsigned left = 0;
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *s = a->steps->items+i;
        if (s->web != w) continue;
        for (unsigned k = 0; k < 3; ++k) if (s->in[k].used && s->in[k].web && is_inside(s->in[k].web) && s->in[k].web->placed) {
            left |= 1u<<s->in[k].web->index;
            if (k == 1 && s->op == MOP_MUL) *second = s->in[k].web->index;
        }
        break;
    }
    return left;
}
/* Whether t belongs to the series of a sine whose value other operations read, such as the one of a position. */
static int is_in_series(const Term *t) {
    for (unsigned n = 0; n < 16 && t->kind != TERM_DOT; ++n) {
        if (!t->users.count || t->width != 1 || (t->kind != TERM_MAD && t->kind != TERM_MUL)) return 0;
        t = t->users.items[0];
    }
    return t->kind == TERM_DOT && t->lanes == 2 && !t->rooted;
}
/* The argument, the sine and the cosine in such a series take a register that no operand leaves. Without one the product gets that of its second
 * factor. */
static int stands_alone(const Assign *a, const Web *w) {
    const Term *t = w->term;
    if (a->p->cg->fragment || a->secondary || w->words != 1 || !t || t->width != 1 || !t->users.count || !is_in_series(t)) return 0;
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if (y->kind == TERM_DOT || (y->kind == TERM_MUL && y->in[0].of == t && y->in[1].of == t)) return 1;
    }
    return 0;
}
/* A number that several operations read, or that one multiplies by itself, rather has a register of its own. */
static unsigned taken_inside(const Assign *a, const Web *w) {
    const Term *t = w->term;
    int shared = 0;
    for (uint32_t i = 0; t && t->width == 1 && i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        shared = shared || y != t->users.items[0] || (y->kind == TERM_MUL && y->in[0].of == t && y->in[1].of == t);
    }
    if (stands_alone(a,w)) {
        int second = -1;
        unsigned others = taken_with(a,w,0), left = left_by_operands(a,w,&second);
        if ((others|left) != 7) return others|left;
        if (second >= 0 && !(others>>second & 1)) return 7u & ~(1u<<second);
    }
    unsigned taken = shared ? taken_with(a,w,1) : 7;
    if (shared && t->users.items[0]->kind == TERM_MUL && t->users.items[0]->width == 1 && taken != 7) { /* nor that of its square */
        const Web *y = t->users.items[0]->web;
        if (y && y->placed && is_inside(y) && taken_with(a,w,1) != taken_with(a,w,0)) taken |= 1u<<y->index;
    }
    return taken != 7 ? taken : taken_with(a,w,0);
}
/* The register that a pair needs the vector w in, or 3. */
static unsigned steered_to(const Assign *a, const Web *w) {
    const Hints *h = &a->cg->hints;
    for (unsigned k = 0; k < h->steered && w->term && w->words > 1; ++k) if (h->steers[k].key == term_key(w->term)) return h->steers[k].at;
    return 3;
}
/* The registers that an instruction issued together with the one that computes w reads. */
static unsigned read_beside(const Assign *a, const Web *w) {
    unsigned taken = 0;
    for (uint32_t i = 0; i+1 < a->steps->count; ++i) {
        const Step *x = a->steps->items+i;
        if (x->web != w || !x->dual) continue;
        for (unsigned k = 0; k < 3; ++k) {
            const Web *y = x[1].in[k].used ? x[1].in[k].web : NULL;
            if (y && y != w && y->placed && is_inside(y)) taken |= 1u<<y->index;
        }
        break;
    }
    return taken;
}
static int place_inside(const Assign *a, Web *w) {
    unsigned taken = taken_inside(a,w), r = 0, at = steered_to(a,w);
    if (a->p->cg->fragment && !a->secondary && !a->cg->hints.single) { unsigned beside = read_beside(a,w); if ((taken | beside) != 7) taken |= beside; }
    if (a->color && w != a->color && w->born < a->color->born && (taken | 1u<<a->reserved) != 7) taken |= 1u<<a->reserved; /* it is taken when nothing else is left */
    if ((taken | a->avoided) != 7) taken |= a->avoided;
    while (taken>>r & 1) ++r;
    if (at < 3 && !(taken>>at & 1)) r = at;
    if (w->host && w->host->placed && is_inside(w->host)) r = w->host->index;
    if (r > 2) return 0;
    w->bank = BANK_INTERNAL;
    w->index = (uint16_t)r;
    w->placed = 1;
    return 1;
}

static int is_function_term(const Term *t) { return t->kind >= TERM_RCP && t->kind <= TERM_EXP; }
/* Lanes that functions compute one by one and that another operation reads. */
static int is_map(const Term *t) {
    int good = t->kind == TERM_JOIN && t->count > 2, read = 0;
    for (unsigned l = 0; good && l < t->count; ++l) good = is_function_term(t->in[l].of);
    for (uint32_t i = 0; good && i < t->users.count; ++i) read = read || !is_function_term(t->users.items[i]);
    return read;
}
/* Two dot products side by side, of which the first one is there before the vector of the second. */
static int is_dot_pair(const Term *t) {
    if (t->kind != TERM_JOIN || t->width != 2 || t->base != BASE_FLOAT || t->secondary) return 0;
    for (unsigned k = 0; k < 2; ++k) if (t->in[k].of->kind != TERM_DOT && t->in[k].of->kind != TERM_MIN) return 0;
    return 1;
}
/* The length of a vector or its reciprocal. */
static int is_scale(const Web *w) { return w->term && w->term->width == 1 && (w->term->kind == TERM_RSQ || (w->term->kind == TERM_DOT && w->term->in[0].of == w->term->in[1].of)); }
/* Whether another operation computes one number for three lanes at once from t. */
static int feeds_spread(const Term *t) {
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        int even = y->width == 3 && (y->kind == TERM_MUL || y->kind == TERM_ADD || y->kind == TERM_MIN || y->kind == TERM_MAX || y->kind == TERM_MAD);
        for (unsigned k = 0; k < y->count && even; ++k) even = y->in[k].lane[0] == y->in[k].lane[1] && y->in[k].lane[0] == y->in[k].lane[2];
        if (even) return 1;
    }
    return 0;
}
/* A half value in unified registers keeps an internal one from the vectors. */
static int is_shadow(const Web *w) {
    if (w && w->phantom) return !w->placed;
    if (w && w->bank == BANK_NONE && !w->half && !w->placed && w->words == 2 && w->term && w->term->kind == TERM_JOIN && w->term->abreast) return 1; /* two numbers that are clamped together */
    if (w && w->bank == BANK_ANY && !w->half && !w->result && !w->placed && w->term && w->term->kind == TERM_DOT && w->term->width == 1 && w->term->in[0].of == w->term->in[1].of && w->term->users.count == 1 && w->term->users.items[0]->kind == TERM_RSQ) return 1; /* the length of a vector */
    if (w && w->bank == BANK_ANY && !w->half && !w->result && !w->placed && w->words == 1 && w->term && w->term->width == 1 && w->term->base == BASE_FLOAT && !w->term->bytes && !term_is_choice(w->term) && !term_is_mask(w->term) &&
        w->term->kind != TERM_COPY && w->term->kind != TERM_FRACTION && w->term->users.count > 1 && !feeds_spread(w->term)) return 1; /* a number that several operations read */
    if (w && w->term && w->term->ahead == 1 && w->bank == BANK_ANY && !w->half && !w->result && !w->placed) return 1;
    if (w && w->bank == BANK_ANY && !w->half && !w->result && !w->placed && w->term && term_is_choice(w->term) && w->term->width == 1 && !w->term->alone_at) return 1;
    if (w && w->term && w->term->bytes) return 0;
    if (w && w->term && w->term->kind == TERM_FRACTION && w->words == 1 && !w->half && !w->result && !w->placed && w->bank != BANK_INTERNAL && w->bank != BANK_PA) return 1;
    if (w && w->term && (w->term->doubled || w->term->shadow) && w->bank != BANK_INTERNAL && !w->half && !w->result && !w->placed) return 1;
    if (w && w->bank == BANK_ANY && !w->half && w->words == 2 && w->term && term_is_mask(w->term) && !w->result && !w->placed) return 1;
    return w && !w->result && !w->placed && !(w->term && w->term->stored) && ((w->half && (w->bank == BANK_NONE || w->bank == BANK_ANY)) || (!w->half && w->bank == BANK_NONE && w->words >= 2 && w->term && !term_is_leaf(w->term) && (w->term->kind != TERM_JOIN || is_map(w->term) || is_dot_pair(w->term))));
}
/* The step that brings the value of step i to the lane of a selection. Other lanes of the color may be computed in between. */
static Step *lane_copy(const Assign *a, uint32_t i) {
    const Web *w = a->steps->items[i].web;
    if (w && w->term && w->term->users.count > 1 && (w->term->shadow || !w->term->secondary)) return NULL; /* others read it as well */
    for (uint32_t k = i+1; w && k < a->steps->count; ++k) {
        Step *x = a->steps->items+k;
        if (x->op == MOP_MOVE && x->term && x->term->moves == 1 && !x->term->half && x->web && is_inside(x->web) && !x->web->placed && x->in[0].web == w && !(x->term->live & (x->term->live-1))) return k > i+1 ? x : NULL;
    }
    return NULL;
}
static void drop_phantoms(Steps *steps) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < steps->count; ++i) {
        Step x = steps->items[i];
        for (unsigned k = 0; k < 2; ++k) if (x.ends[k] && x.ends[k]->phantom) x.ends[k] = NULL;
        if (!x.web || !x.web->phantom) steps->items[n++] = x;
    }
    steps->count = n;
}
/* The lanes that the copy of a varying gives to the color which takes its register. */
static void drop_hosted(Steps *steps) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < steps->count; ++i) {
        const Step *x = steps->items+i;
        const Web *w = x->web, *from = x->in[0].web;
        int same = x->op == MOP_MOVE && !x->when && w && from && w != from && is_inside(w) && is_inside(from) && w->placed && from->placed && w->index == from->index && !from->moved && (w->host == from || from->dies == x->time);
        for (unsigned l = 0; l < 4 && same; ++l) if (x->mask>>l & 1) same = x->in[0].lane[l] == l && !x->in[0].negative && !x->in[0].absolute;
        if (!same) { steps->items[n++] = *x; continue; }
        Web *old = x->web, *kept = x->in[0].web; /* both are one value from now on */
        for (uint32_t k = 0; k < steps->count; ++k) {
            Step *y = steps->items+k;
            if (y->web == old) y->web = kept;
            for (unsigned m = 0; m < 3; ++m) if (y->in[m].web == old) y->in[m].web = kept;
            for (unsigned m = 0; m < 2; ++m) if (y->ends[m] == old) y->ends[m] = kept;
        }
    }
    steps->count = n;
}
/* Gives back an internal register. A value over a varying returns to that place. */
static void take_back(Web *w, uint8_t bank) {
    w->bank = bank;
    w->index = w->over ? (uint16_t)(w->over->index+w->apart) : 0;
    w->placed = 0;
}
/* Whether a step can be encoded, where the value that it reads lies in a unified register. */
static int encodes_with(const Assign *a, const Step *s, Web *of) {
    uint8_t bank = of->bank;
    uint16_t index = of->index;
    if (bank == BANK_NONE) { of->bank = BANK_TEMP; of->index = 0; }
    Web *open[4];
    uint8_t banks[4];
    unsigned n = 0;
    for (unsigned k = 0; k < 4; ++k) { /* the others may lie in any register so far */
        Web *w = k == 3 ? s->web : s->in[k].used ? s->in[k].web : NULL;
        if (!w || w == of || w->placed || (w->bank != BANK_ANY && w->bank != BANK_NONE)) continue;
        banks[n] = w->bank;
        w->bank = BANK_TEMP;
        open[n++] = w;
    }
    Instruction form = cg_form(s,0);
    int good = cg_encodes(a->cg,&form,a->secondary);
    while (n-- > 0) open[n]->bank = banks[n];
    of->bank = bank;
    of->index = index;
    return good;
}
/* A single value that is needed behind step i moves to a register pair in front of it when all internal registers are taken. */
static int put_aside(Assign *a, uint32_t i, Web *w) {
    if (!a->p->cg->fragment || a->secondary || !i || a->steps->items[i-1].dual) return 0;
    for (uint32_t m = 0; m < i; ++m) {
        Step *s = a->steps->items;
        Web *x = s[m].web;
        int good = x && x != w && is_inside(x) && x->placed && s[m].mask == 1 && overlap(x,w), later = 0;
        for (uint32_t n = 0; n < a->steps->count && good; ++n) good = (n == m || s[n].web != x) && !(n > m && (s[n].op == MOP_BRANCH || s[n].op == MOP_LABEL));
        for (uint32_t n = i+1; n < a->steps->count && good; ++n) for (unsigned k = 0; k < 3; ++k) later |= s[n].in[k].used && s[n].in[k].web == x;
        if (!good || !later) continue;
        Web *y = NEW(a->cg,Web);
        y->bank = BANK_NONE;
        y->words = 2;
        y->used = 1;
        *PUSH(a->cg,a->p->webs) = y;
        Step *saved = cg_alloc(a->cg,(a->steps->count+1)*sizeof *saved);
        memcpy(saved,s,a->steps->count*sizeof *saved);
        for (uint32_t n = i+1; n < a->steps->count && good; ++n) {
            int changed = 0;
            for (unsigned k = 0; k < 3; ++k) if (s[n].in[k].used && s[n].in[k].web == x) { s[n].in[k].web = y; changed = 1; }
            if (changed) good = !s[n].ends[0] && !s[n].ends[1] && encodes_with(a,s+n,y);
        }
        if (good) {
            Step move = {0};
            move.op = MOP_MOVE;
            move.to = move.from = FORMAT_F32;
            move.mask = 3;
            move.web = y;
            for (unsigned k = 0; k < 3; ++k) memset(move.in[k].lane,LANE_NONE,4);
            move.in[0].used = 1;
            move.in[0].web = x;
            move.in[0].lane[0] = move.in[0].lane[1] = LANE_X;
            (void)PUSH(a->cg,*a->steps);
            s = a->steps->items;
            memmove(s+i+1,s+i,(a->steps->count-1-i)*sizeof *s);
            s[i] = move;
            find_lives(a);
            if (place_inside(a,w)) return 1;
            memmove(s+i,s+i+1,(a->steps->count-1-i)*sizeof *s);
            --a->steps->count;
        }
        memcpy(s,saved,a->steps->count*sizeof *saved);
        find_lives(a);
    }
    return 0;
}
/* When all internal registers are taken behind step i, a copy of a variable gives its own back, and what still needs it reads the variable. */
static int give_back(Assign *a, uint32_t i, Web *w, int inputs, const Web *kept) {
    Step *s = a->steps->items;
    if (!a->p->cg->fragment || a->secondary) return 0;
    for (uint32_t m = 0; m < i; ++m) {
        const Step *copy = s+m;
        const Read *from = copy->in;
        Web *of = from->used ? from->web : NULL;
        int good = copy->op == MOP_MOVE && !copy->when && copy->web && copy->web != kept && is_inside(copy->web) && copy->web->placed && overlap(copy->web,w) && of && (!inputs || of->bank == BANK_PA) && (of->bank == BANK_PA || of->bank == BANK_SA || of->bank == BANK_NONE) && !of->half && !of->parted && !from->negative && !from->absolute;
        for (uint32_t n = 0; n < a->steps->count && good; ++n) { /* nothing else writes the copy, or the variable behind it */
            const Web *x = s[n].web;
            good = n == m || x != copy->web;
            for (; x && n > m && good; x = x->over) good = x != of;
            good = good && !(n > m && (s[n].op == MOP_BRANCH || s[n].op == MOP_LABEL));
        }
        if (!good) continue;
        Step *saved = cg_alloc(a->cg,(a->steps->count+1)*sizeof *saved);
        memcpy(saved,s,a->steps->count*sizeof *saved);
        for (uint32_t n = i+1; n < a->steps->count && good; ++n) {
            int changed = 0;
            for (unsigned k = 0; k < 3; ++k) {
                Read *r = s[n].in+k;
                if (!r->used || r->web != copy->web) continue;
                r->web = from->web;
                r->uniform = of->bank == BANK_SA;
                for (unsigned l = 0; l < 4; ++l) if (r->lane[l] <= LANE_W) r->lane[l] = from->lane[r->lane[l]];
                for (unsigned l = 0; l < 3; ++l) if (r->behind[l] <= LANE_W && from->lane[r->behind[l]] <= LANE_W) r->behind[l] = from->lane[r->behind[l]];
                changed = 1;
            }
            if (!changed) continue;
            good = !s[n].ends[0] && !s[n].ends[1] && encodes_with(a,s+n,of);
        }
        if (good) {
            find_lives(a);
            if (place_inside(a,w)) return 1;
        }
        memcpy(s,saved,a->steps->count*sizeof *saved);
        find_lives(a);
    }
    return 0;
}
/* Reads the variable of a copy instead of the copy. */
static int read_variable(const Assign *a, Step *s, const Step *copy) {
    const Read *from = copy->in;
    int changed = 0;
    for (unsigned k = 0; k < 3; ++k) {
        Read *r = s->in+k;
        if (!r->used || r->web != copy->web) continue;
        r->web = from->web;
        r->uniform = from->web->bank == BANK_SA;
        for (unsigned l = 0; l < 4; ++l) if (r->lane[l] <= LANE_W) r->lane[l] = from->lane[r->lane[l]];
        for (unsigned l = 0; l < 3; ++l) if (r->behind[l] <= LANE_W && from->lane[r->behind[l]] <= LANE_W) r->behind[l] = from->lane[r->behind[l]];
        changed = 1;
    }
    return !changed || (!s->ends[0] && !s->ends[1] && encodes_with(a,s,from->web));
}
/* A number finds no internal register while a varying is loaded that is only read in front of it and behind it: the varying is loaded for what comes behind. */
static int load_later(Assign *a, uint32_t i, const Web *w) {
    Step *s = a->steps->items;
    if (!a->p->cg->fragment || a->secondary || taken_inside(a,w) != 7) return 0;
    for (uint32_t m = 0; m < i; ++m) {
        Step copy = s[m];
        const Web *of = copy.in[0].used ? copy.in[0].web : NULL;
        int good = copy.op == MOP_MOVE && !copy.when && copy.web && is_inside(copy.web) && copy.web->placed && !copy.web->host && overlap(copy.web,w) && of && of->bank == BANK_PA && !of->half && !of->parted && !copy.in[0].negative && !copy.in[0].absolute;
        uint32_t next = 0, reads = 0;
        for (uint32_t n = 0; n < a->steps->count && good; ++n) {
            const Web *x = s[n].web;
            good = n == m || x != copy.web;
            for (; x && n > m && good; x = x->over) good = x != of;
            good = good && !(n > m && (ends_block(s+n) || s[n].dual));
            if (n <= m || !reads_web(s+n,copy.web)) continue;
            if (n <= i) ++reads;
            else if (!next) next = n;
        }
        if (!good || !next || !reads || reads_web(s+i,copy.web)) continue;
        Step *saved = cg_alloc(a->cg,(a->steps->count+1)*sizeof *saved);
        memcpy(saved,s,a->steps->count*sizeof *saved);
        for (uint32_t n = m+1; n < i && good; ++n) good = read_variable(a,s+n,&copy);
        if (good) {
            memmove(s+m,s+m+1,(next-1-m)*sizeof *s);
            s[next-1] = copy;
            copy.web->placed = 0;
            find_lives(a);
            return 1;
        }
        memcpy(s,saved,a->steps->count*sizeof *saved);
    }
    return 0;
}
/* Whether t is a color whose other lanes are written over it. */
static int is_written_over(const Term *t) {
    for (uint32_t i = 0; i < t->users.count && t->width == 4; ++i) {
        const Term *join = t->users.items[i];
        if (join->kind == TERM_JOIN && join->width == 4 && join->in[3].of == t && join->in[3].lane[0] == LANE_W && !join->in[3].negative && !join->in[3].absolute && join->in[0].of != t) return 1;
    }
    return 0;
}
/* A loaded attribute gives its register back when only the copy of its last lane still needs it: the copy reads the attribute. */
static int shorten_load(Assign *a, Web *w) {
    Step *s = a->steps->items;
    if (a->p->cg->fragment || a->secondary) return 0;
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        Web *x = s[i].web;
        uint32_t copy = NEVER;
        int good = x && is_inside(x) && s[i].op == MOP_MOVE && s[i].mask == 15 && !s[i].dual && !s[i].when && (x == w || (x->placed && overlap(w,x))) &&
            s[i].in[0].web && s[i].in[0].web->bank == BANK_PA && !s[i].in[0].negative && !s[i].in[0].absolute && s[i].in[0].lane[3] == LANE_W;
        for (uint32_t m = 0; m < a->steps->count && good; ++m) {
            if (m != i && s[m].web == x) good = 0;
            for (unsigned k = 0; k < 3 && good; ++k) {
                if (!s[m].in[k].used || s[m].in[k].web != x || !(read_mask(s[m].in+k) & 8)) continue;
                good = copy == NEVER && m > i && !k && s[m].op == MOP_MOVE && s[m].mask == 8 && !s[m].dual && !s[m].when && is_inside(s[m].web) && s[m].in[0].lane[3] == LANE_W;
                copy = m;
            }
        }
        if (!good || copy == NEVER) continue;
        Step load = s[i], last = s[copy];
        s[copy].in[0].web = s[i].in[0].web;
        s[i].mask = 7;
        find_lives(a);
        if (place_inside(a,w)) return 1;
        s[i] = load;
        s[copy] = last;
        find_lives(a);
    }
    return 0;
}
/* When nothing gives a register back, the vector that is needed longest, a color last, is computed in unified registers by the next attempt. */
static void leave_vector(Assign *a, const Web *w) {
    Hints *h = &a->cg->hints;
    const Web *best = NULL;
    if (!a->secondary && !h->settled && h->outside < 8) for (uint32_t i = 0; i < a->p->webs.count; ++i) {
        const Web *x = a->p->webs.items[i];
        int known = 0;
        if (!x->used || !is_inside(x) || (x != w && !(x->placed && overlap(w,x))) || !x->term || term_is_leaf(x->term) || x->term->width < 2) continue;
        for (unsigned k = 0; k < h->outside; ++k) known |= h->outs[k] == term_key(x->term);
        if (!known && (!best || (!h->loose && is_written_over(x->term) != is_written_over(best->term) ? is_written_over(best->term) : x->dies > best->dies))) best = x;
    }
    if (!best && !h->settled && !h->loose && h->outside) {
        h->loose = 1;
        h->outside = h->numbers = 0;
        cg_retry(a->cg);
    }
    if (best) {
        int held = 0; /* a loaded variable keeps its register for the next one that is loaded: the number takes it, and that one the register of the vector */
        for (uint32_t i = 0; i < a->steps->count && w->words == 1; ++i) for (unsigned k = 0; k < 2; ++k) {
            const Web *x = a->steps->items[i].ends[k];
            held = held || (x && x->placed && overlap(w,x));
        }
        h->until[h->outside] = best != w && best->placed && w->term ? term_key(w->term) : 0;
        h->from[h->outside] = (uint8_t)(h->until[h->outside] && !h->loose ? best->index+1+4*held : 0);
        h->outs[h->outside++] = term_key(best->term);
        cg_retry(a->cg);
    }
    cg_fail(a->cg,NULL,"the expression needs too many registers");
}
/* A variable of several lanes that is only copied. */
static int is_loaded_web(const Assign *a, const Web *w) {
    for (uint32_t i = 0; i < a->steps->count; ++i) if (a->steps->items[i].web == w) return a->steps->items[i].op == MOP_MOVE && a->steps->items[i].mask & (a->steps->items[i].mask-1);
    return 0;
}
/* Whether three values are in use at once between two steps. */
static int is_crowded(const Assign *a, uint32_t begin, uint32_t end) {
    for (uint32_t time = begin; time < end; ++time) {
        unsigned n = 0;
        for (uint32_t i = 0; i < a->p->webs.count; ++i) {
            const Web *x = a->p->webs.items[i];
            n += x->used && x->born <= time && x->dies > time && (is_inside(x) || is_shadow(x)) && !(x->term && term_is_leaf(x->term) && x->term->width > 1) && !is_loaded_web(a,x);
        }
        if (n > 2) return 1;
    }
    return 0;
}
/* The color that gets its last lane from the product of which w adds something to the other lanes. */
static Web *color_beside(const Assign *a, const Step *s) {
    if (!a->p->cg->fragment || a->secondary || s->op != MOP_MAD || !s->term || s->term->kind != TERM_MAD || !s->term->product || !s->web || s->web->words < 3) return NULL;
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *z = a->steps->items+i;
        if (z->op == MOP_MUL && z->mask == 8 && z->web && z->web != s->web && is_inside(z->web) && !z->web->placed && z->web->born > s->web->born && z->term && z->term->place == s->term->product) return is_crowded(a,s->web->born,z->web->born) ? z->web : NULL;
    }
    return NULL;
}
/* Keeps the register of a vector that gives way at the birth of another one from numbers. */
static void haunt(Assign *a, const Web *w, uint8_t bank, const Web *until) {
    if (bank != BANK_NONE || !a->p->cg->fragment || a->secondary || w->half || w->words < 3 || !w->term || w->term->width != 3 || w->phantom || !w->placed || (w->term->in[0].of->kind != TERM_RSQ && w->term->in[1].of->kind != TERM_RSQ) || a->haunted == COUNT(a->ghosts)) return;
    Web *x = NEW(a->cg,Web);
    x->bank = BANK_INTERNAL;
    x->index = w->index;
    x->words = 4;
    x->lanes = 15;
    x->placed = 1;
    *PUSH(a->cg,a->p->webs) = x;
    a->ghosts[a->haunted].web = x;
    a->ghosts[a->haunted].of = w;
    a->ghosts[a->haunted++].until = until;
}
/* The vector whose length the step i computes or takes the root of. */
static const Web *loaded_beside(const Assign *a, uint32_t i) {
    const Step *s = a->steps->items+i;
    for (uint32_t k = i; s->op == MOP_RSQ && k-- > 0;) if (a->steps->items[k].web == s->in[0].web) { s = a->steps->items+k; break; }
    return s->op == MOP_DOT ? s->in[0].web : NULL;
}
/* The next time that w is read behind the step i. */
static uint32_t next_read(const Assign *a, const Web *w, uint32_t i) {
    for (uint32_t k = i+1; w && k < a->steps->count; ++k) if (reads_web(a->steps->items+k,w)) return a->steps->items[k].time;
    return w ? 0 : NEVER;
}
/* Whether all that reads the number t multiplies three lanes of floats by it. */
static int scales_lanes(const Term *t) {
    for (uint32_t i = 0; i < t->users.count; ++i) {
        const Term *y = t->users.items[i];
        if (y->width != 3 || !(!y->half && !y->color && y->kind == TERM_MUL)) return 0;
    }
    return t->users.count > 0;
}
/* The reciprocals of three lanes one after the other. */
static int is_reciprocals(const Web *w) { return !w->half && w->words > 2 && w->term && w->term->kind == TERM_JOIN && w->term->width == 3 && w->term->in[0].of->kind == TERM_RCP; }
static int is_length(const Assign *a, const Step *s);
/* A vector that lies outside because another value needed its register keeps that one until then. */
static void reserve_registers(Assign *a) {
    const Hints *h = &a->cg->hints;
    for (unsigned k = 0; k < h->outside && a->p->cg->fragment && !a->secondary; ++k) {
        const Web *of = NULL, *until = NULL;
        if (!h->from[k] || a->haunted == COUNT(a->ghosts)) continue;
        for (uint32_t i = 0; i < a->steps->count; ++i) {
            const Web *w = a->steps->items[i].web;
            if (!w || !w->term) continue;
            if (!of && term_key(w->term) == h->outs[k]) of = w;
            else if (of && !until && term_key(w->term) == h->until[k]) {
                for (until = w; h->from[k] > 3 && until->words < 3 && ++i < a->steps->count;) if (a->steps->items[i].web && is_inside(a->steps->items[i].web)) until = a->steps->items[i].web;
            }
        }
        if (!of || !until || of->bank != BANK_NONE || of->half || of->words < 3) continue;
        Web *x = NEW(a->cg,Web);
        x->bank = BANK_INTERNAL;
        x->index = (uint16_t)((h->from[k]-1) & 3);
        x->words = 4;
        x->lanes = 15;
        x->placed = 1;
        *PUSH(a->cg,a->p->webs) = x;
        a->ghosts[a->haunted].web = x;
        a->ghosts[a->haunted].of = of;
        a->ghosts[a->haunted++].until = until;
    }
    find_lives(a);
}
/* The third lane of a vector that is computed by parts takes its register behind the vectors. */
static int is_late(const Web *w) { return w->third && w->term && w->term->torn == 1; }
static void place_vectors(Assign *a) {
    LIST(Web *) shadows = {0};
    LIST(uint8_t) banks = {0};
    LIST(Web *) own = {0};
    LIST(uint8_t) before = {0};
    find_lives(a);
    reserve_registers(a);
again:
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        Web *w = a->steps->items[i].web;
        Step *copy = a->p->cg->fragment ? lane_copy(a,i) : NULL;
        if (!a->color && w && !w->placed && (a->color = color_beside(a,a->steps->items+i)) != NULL) { /* it has its register before them */
            unsigned taken = taken_inside(a,w);
            a->sum = w;
            for (a->reserved = 0; a->reserved < 2 && taken>>a->reserved & 1;) ++a->reserved;
        }
        if (copy) { /* its register is chosen as if it followed at once */
            copy->web->born = w->born;
            *PUSH(a->cg,own) = copy->web;
            *PUSH(a->cg,before) = copy->web->bank;
            if (!place_inside(a,copy->web)) cg_fail(a->cg,NULL,"the expression needs too many registers");
            if (is_shadow(w) && w->bank == BANK_ANY && w->term && term_is_mask(w->term)) continue; /* both share it */
        }
        int often = !a->p->cg->fragment && w && w->words == 1 && w->term && w->term->width == 1 && w->term->users.count > 7 && is_in_series(w->term); /* the square in such a series stays outside */
        if (is_shadow(w) && !often && !(a->secondary && w->dies == NEVER)) { /* what the main program reads lies in uniform registers from the start */
            uint8_t bank = w->bank;
            uint32_t born = w->born;
            w->born = last_part(a,w);
            int good = place_inside(a,w);
            w->born = born;
            for (uint32_t k = 0; k < shadows.count && a->p->cg->fragment && !w->half && w->words == 1 && !good; ++k) if (shadows.items[k]->placed && shadows.items[k]->half && overlap(w,shadows.items[k])) { /* a half gives way */
                take_back(shadows.items[k],banks.items[k]);
                good = place_inside(a,w);
            }
            for (uint32_t k = 0; k < shadows.count && !a->p->cg->fragment && !a->secondary && is_scale(w) && !good; ++k) if (shadows.items[k]->placed && shadows.items[k]->bank == BANK_INTERNAL && shadows.items[k]->term && shadows.items[k]->term->shadow && overlap(w,shadows.items[k])) { /* rows of the position give way */
                take_back(shadows.items[k],banks.items[k]);
                good = place_inside(a,w);
            }
            if (!good && a->p->cg->fragment && !w->half && is_scale(w) && loaded_beside(a,i)) good = give_back(a,i,w,1,loaded_beside(a,i));
            for (uint32_t k = 0; k < shadows.count && a->p->cg->fragment && !w->half && is_scale(w) && !good; ++k) { /* numbers that are read later than the vector give way first */
                Web *x = shadows.items[k];
                if (!x->placed || x->half || x == w || !overlap(w,x) || x->words > 2 || next_read(a,x,i) <= next_read(a,loaded_beside(a,i),i)) continue;
                take_back(x,banks.items[k]);
                good = place_inside(a,w);
            }
            for (uint32_t k = 0; k < shadows.count && a->p->cg->fragment && is_reciprocals(w) && !good; ++k) { /* a single number gives way to three reciprocals */
                Web *x = shadows.items[k];
                if (!x->placed || x->half || x == w || !overlap(w,x) || x->words != 1) continue;
                take_back(x,banks.items[k]);
                good = place_inside(a,w);
            }
            if (!good && a->p->cg->fragment && !w->half && is_scale(w)) good = give_back(a,i,w,1,NULL);
            if (good) { *PUSH(a->cg,shadows) = w; *PUSH(a->cg,banks) = bank; }
        }
        else if (is_inside(w) && !w->placed && !is_late(w)) {
            int good = 0;
            *PUSH(a->cg,own) = w;
            *PUSH(a->cg,before) = w->bank;
            for (uint32_t k = 0; k < shadows.count && a->p->cg->fragment && w->third && !good; ++k) if (shadows.items[k]->term == w->term && shadows.items[k]->placed) { /* the number that the whole value would have */
                w->bank = BANK_INTERNAL;
                w->index = shadows.items[k]->index;
                w->placed = 1;
                good = 1;
            }
            if (!good) good = place_inside(a,w);
            for (uint32_t k = 0; k < shadows.count && a->p->cg->fragment && !good; ++k) if (shadows.items[k]->placed && shadows.items[k]->half && overlap(w,shadows.items[k])) { /* a vector of halves gives way before them */
                take_back(shadows.items[k],banks.items[k]);
                good = place_inside(a,w);
            }
            for (uint32_t k = 0; k < shadows.count && a->p->cg->fragment && !good; ++k) { /* a number that is read later gives way before a varying that is loaded for the product with a scale */
                const Web *scale = shadows.items[k];
                if (!scale->placed || !is_scale(scale) || !overlap(w,scale)) continue;
                for (uint32_t m = 0; m < shadows.count && !good; ++m) {
                    Web *x = shadows.items[m];
                    if (!x->placed || x->half || x->words != 1 || is_scale(x) || !overlap(w,x)) continue;
                    take_back(x,banks.items[m]);
                    good = place_inside(a,w);
                }
                break;
            }
            for (uint32_t k = 0; k < shadows.count && !good; ++k) if (shadows.items[k]->placed && is_scale(shadows.items[k]) && overlap(w,shadows.items[k])) { good = give_back(a,i,w,1,NULL); break; } /* a varying gives way to it */
            for (uint32_t k = 0; k < shadows.count && !good; ++k) if (shadows.items[k]->placed && shadows.items[k]->term->ahead == 1 && overlap(w,shadows.items[k])) { /* once more without it */
                ((Term *)shadows.items[k]->term)->ahead = 2;
                for (uint32_t m = 0; m < shadows.count; ++m) take_back(shadows.items[m],banks.items[m]);
                for (uint32_t m = 0; m < own.count; ++m) take_back(own.items[m],before.items[m]);
                shadows.count = banks.count = own.count = before.count = 0;
                goto again;
            }
            for (unsigned turn = 0; turn < 2; ++turn) for (uint32_t k = 0; k < shadows.count && !good; ++k) if (shadows.items[k]->half != turn && overlap(w,shadows.items[k])) { /* a half gives way first */
                haunt(a,shadows.items[k],banks.items[k],w);
                take_back(shadows.items[k],banks.items[k]);
                good = place_inside(a,w);
            }
            if (!good && !give_back(a,i,w,0,NULL) && !put_aside(a,i,w) && !shorten_load(a,w)) leave_vector(a,w);
        }
        else if (w && w->bank == BANK_ANY && !w->placed && !w->half && !w->result && w->words == 1 && w->term && w->term->width == 1 && w->term->base == BASE_FLOAT && load_later(a,i,w)) --i; /* the steps in front of it have moved up */
    }
    for (uint32_t i = 0; i < shadows.count; ++i) {
        take_back(shadows.items[i],banks.items[i]);
    }
    a->color = NULL;
    drop_phantoms(a->steps);
    drop_hosted(a->steps);
    find_lives(a);
    for (uint32_t i = 0; i < a->steps->count && a->p->cg->fragment && !a->secondary; ++i) { /* a single number takes the first register that is free by now */
        Web *w = a->steps->items[i].web;
        if (!w || w->born != a->steps->items[i].time || !is_inside(w) || !w->placed || w->words != 1 || !w->term || w->term->width != 1 || w->host || !w->index || !scales_lanes(w->term)) continue;
        int beside = 0; /* of the alpha, which is a half that waits */
        for (uint32_t k = 0; k < shadows.count; ++k) beside = beside || (shadows.items[k]->half && overlap(w,shadows.items[k]));
        if (!beside) continue;
        uint16_t index = w->index;
        w->placed = 0;
        if (!place_inside(a,w)) { w->index = index; w->placed = 1; }
    }
}

/* The length of a loaded varying lies in an internal register. When all are taken what is left to read the copy reads the variable. */
static void release_varyings(Assign *a) {
    Step *s = a->steps->items;
    for (uint32_t i = 0; i < a->steps->count && a->p->cg->fragment && !a->secondary; ++i) {
        const Web *w = s[i].web, *x = s[i].in[0].web;
        uint32_t m = i;
        if (s[i].op != MOP_DOT || !w || w->bank != BANK_ANY || w->words != 1 || !x || x != s[i].in[1].web || !is_inside(x) || !x->placed || x->dies == w->born || !is_length(a,s+i) || taken_with(a,w,0) != 7) continue;
        while (m > 0 && s[m].web != x) --m;
        const Web *of = s[m].in[0].used ? s[m].in[0].web : NULL;
        int good = s[m].op == MOP_MOVE && !s[m].when && s[m].web == x && of && of->bank == BANK_PA && !of->half && !of->parted && !s[m].in[0].negative && !s[m].in[0].absolute;
        for (uint32_t n = m+1; n < a->steps->count && good; ++n) {
            good = s[n].web != x && s[n].op != MOP_BRANCH && s[n].op != MOP_LABEL;
            for (const Web *y = s[n].web; y && good; y = y->over) good = y != of;
        }
        if (!good) continue;
        Step *saved = cg_alloc(a->cg,(a->steps->count+1)*sizeof *saved);
        memcpy(saved,s,a->steps->count*sizeof *saved);
        for (uint32_t n = i+1; n < a->steps->count && good; ++n) good = read_variable(a,s+n,s+m);
        if (!good) memcpy(s,saved,a->steps->count*sizeof *saved);
        find_lives(a);
    }
}

/* Pairs -------------------------------------------------------------------- */

/* Halves that stay in unified registers. */
static int is_soft(const Web *w) { return w && w->half && w->bank != BANK_INTERNAL && w->bank != BANK_ANY; }
static unsigned lowest_lane(unsigned mask) { unsigned l = 0; while (l < 3 && !(mask>>l & 1)) ++l; return l; }
static int can_pair(const Step *s) {
    if (s->web && s->web->term && s->web->term->spilled && s->web == s->web->term->web) return 0;
    if (s->when || s->alone || (s->edge && !(s->in[0].web && s->in[0].web->bank == BANK_INTERNAL)) || s->single || s->to == FORMAT_F16 || s->from == FORMAT_F16 || (is_function(s->op) && s->to != s->from)) return 0;
    if (s->op == MOP_DOT && s->detail == 3 && s->padded) return 0; /* two lanes */
    if (s->op == MOP_FRACTION ? s->mask != 1 : s->op != MOP_MUL && s->op != MOP_ADD && s->op != MOP_MAD && s->op != MOP_MOVE && s->op != MOP_DOT && !is_function(s->op)) return 0;
    for (unsigned k = 0; k < 3; ++k) if (s->in[k].used && (!s->in[k].web || is_soft(s->in[k].web))) return 0;
    return !is_soft(s->web);
}

/* The squares of three lanes beside a sum of two or three lanes, which vertex programs have. */
static int is_length_beside_sum(const Step *a, const Step *b) {
    const Step *dot = a->op == MOP_DOT ? a : b, *sum = dot == a ? b : a;
    return dot->op == MOP_DOT && dot->detail == 3 && dot->in[0].web == dot->in[1].web && lane_count(dot->mask) == 1 && sum->op == MOP_ADD && (sum->mask == 7 || sum->mask == 3);
}
/* A pair has four multipliers and four adders. */
static int overloads(const Step *a, const Step *b) {
    unsigned use[2][2];
    const Step *s[2] = {a,b};
    for (unsigned i = 0; i < 2; ++i) {
        unsigned n = s[i]->op == MOP_DOT ? s[i]->detail : lane_count(s[i]->mask);
        use[i][0] = s[i]->op == MOP_MUL || s[i]->op == MOP_MAD || s[i]->op == MOP_DOT ? n : 0;
        use[i][1] = s[i]->op == MOP_DOT ? n-1 : s[i]->op == MOP_ADD || s[i]->op == MOP_MAD ? n : 0;
    }
    for (unsigned k = 0; k < 2; ++k) if (use[0][k]+use[1][k] > 4 || (use[0][k] > 1 && use[1][k] > 1)) return 1;
    return 0;
}

/* Registers that a pair needs besides the order of its halves. */
typedef struct { Step first, second; Web *inside[8]; unsigned count; } Pair;

/* A move beside a function of one lane writes the lanes that the word has no choice about. */
/* Whether only steps behind this one write a lane of its result, which it can fill until then. */
static int is_open_lane(const Assign *a, const Step *step, unsigned lane) {
    for (uint32_t i = 0; i < a->steps->count; ++i) if (a->steps->items+i <= step && a->steps->items[i].web == step->web && a->steps->items[i].mask>>lane & 1) return 0;
    return 1;
}
/* Whether a step copies the last lane of a variable or a texel to the last one of an internal color. */
static int copies_last(const Assign *a, const Step *s) { return a->p->cg->fragment && !a->secondary && s->op == MOP_MOVE && s->mask == 8 && is_inside(s->web) && s->in[0].web && !is_inside(s->in[0].web) && s->in[0].web->bank != BANK_SA && s->in[0].lane[3] == LANE_W; }
/* Whether such a copy cannot move over the step z. Another value may lie in the lanes before it. */
static int crosses_copy(const Step *z, const Step *copy) {
    const Web *w = copy->web, *from = copy->in[0].web;
    if (z->web == from && z->mask & read_mask(copy->in)) return 1;
    if (z->mask & 8 && z->web && (z->web == w || (is_inside(z->web) && z->web->placed && w->placed && z->web->index == w->index))) return 1;
    for (unsigned k = 0; k < 3; ++k) {
        const Web *in = z->in[k].used ? z->in[k].web : NULL;
        if (in && read_mask(z->in+k) & 8 && (in == w || (is_inside(in) && in->placed && w->placed && in->index == w->index))) return 1;
    }
    return 0;
}
/* A dot product names what it reads outside of the internal registers first. */
static void turn_dots(Instruction *pair, int vertex) {
    for (unsigned n = 0; n < 2; ++n) {
        Source *s = pair[n].src;
        int negative = vertex && pair[n].op == MOP_DOT && s[0].bank == BANK_INTERNAL && s[1].bank == BANK_INTERNAL && s[1].negative && !s[0].negative; /* or the one with a sign */
        if (!negative && (pair[n].op != MOP_DOT || s[0].bank != BANK_INTERNAL || s[1].bank == BANK_INTERNAL || s[1].bank == BANK_CONSTANT)) continue;
        Source x = s[0];
        s[0] = s[1];
        s[1] = x;
    }
}
static void complete_pair(Assign *a, const Step *const *step, Instruction *pair) {
    int whole = 0; /* beside an operation on four lanes a copy fills its register */
    for (unsigned n = 0; n < 2 && a->p->cg->fragment && !a->secondary; ++n) whole |= (pair[n].op == MOP_MUL || pair[n].op == MOP_ADD || pair[n].op == MOP_MAD) && pair[n].dst.mask == 15 && pair[1-n].op == MOP_MOVE && (pair[1-n].src[0].bank != BANK_INTERNAL || !n);
    /* A function beside the copy of a last lane writes all lanes when nothing has written the others. */
    for (unsigned n = 0; n < 2 && !cg_encodes(a->cg,pair,a->secondary); ++n) {
        Destination *d = &pair[1-n].dst;
        if (step[0]->web == step[1]->web || !copies_last(a,step[n]) || pair[n].dst.mask != 8 || !is_function(pair[1-n].op) || d->bank != BANK_INTERNAL || d->mask != 1) continue;
        if (!is_open_lane(a,step[1-n],1) || !is_open_lane(a,step[1-n],2) || !is_open_lane(a,step[1-n],3)) continue;
        d->mask = 15;
        if (!cg_encodes(a->cg,pair,a->secondary)) d->mask = 1;
    }
    for (unsigned lanes = 2; lanes <= 4 && (whole || !cg_encodes(a->cg,pair,a->secondary)); ++lanes) for (unsigned k = 0; k < 2; ++k) {
        Instruction *x = pair+k;
        if (x->op == MOP_MOVE && x->dst.bank == BANK_INTERNAL && x->dst.mask == 2 && !(step[k]->web->lanes & ~2u)) { /* a constant in the second lane */
            memset(x->src[0].lane,x->src[0].lane[1],4);
            x->dst.mask = 7;
            continue;
        }
        unsigned last = lanes-2, from = x->src[0].lane[last];
        if (x->op != MOP_MOVE || x->dst.bank != BANK_INTERNAL || x->dst.mask != (1u<<(lanes-1))-1 || from > LANE_W || (step[k]->web->lanes & ~(unsigned)step[k]->mask && !(a->p->cg->fragment && !a->secondary && lanes < 4 && is_open_lane(a,step[k],lanes-1)))) continue;
        x->src[0].lane[lanes-1] = (uint8_t)(!last || from == x->src[0].lane[last-1] || from == LANE_W ? from : from+1);
        x->dst.mask = (uint8_t)((1u<<lanes)-1);
    }
    if (!a->secondary) turn_dots(pair,!a->p->cg->fragment);
    /* The factor with the sign of a product is the first one when it is read where it lies. */
    for (unsigned n = 0; n < 2; ++n) {
        Source *s = pair[n].src;
        if (pair[n].op != MOP_MAD || !s[1].negative || s[0].negative || s[0].bank != BANK_INTERNAL || s[1].bank == BANK_INTERNAL || s[1].bank == BANK_CONSTANT) continue;
        Source x = s[0];
        s[0] = s[1];
        s[1] = x;
    }
    /* A move beside an operation, both of one lane, writes the lanes before its own as well. */
    for (unsigned n = 0; n < 2 && !cg_encodes(a->cg,pair,a->secondary); ++n) {
        Instruction *x = pair+n;
        unsigned lane = lowest_lane(x->dst.mask);
        if (x->op != MOP_MOVE || x->dst.bank != BANK_INTERNAL || lane != 2 || x->dst.mask != 4 || step[n]->web->lanes != 4) continue;
        memset(x->src[0].lane,x->src[0].lane[lane],4);
        x->dst.mask = 7;
        if (!cg_encodes(a->cg,pair,a->secondary)) x->dst.mask = 4;
    }
    /* One of two internal results has all lanes of the word. */
    for (unsigned n = 0; n < 2 && !cg_encodes(a->cg,pair,a->secondary); ++n) {
        Destination *d = &pair[1-n].dst;
        if (pair[1-n].op != MOP_MUL && pair[1-n].op != MOP_ADD && pair[1-n].op != MOP_MAD && pair[1-n].op != MOP_FRACTION && !(is_function(pair[1-n].op) && ((pair[n].op == MOP_DOT && pair[n].dst.mask == 7) || (!n && a->p->cg->fragment && !a->secondary && (pair[0].op == MOP_MUL || pair[0].op == MOP_ADD) && pair[0].dst.mask == 1)))) continue;
        if (pair[0].dst.bank != BANK_INTERNAL || pair[1].dst.bank != BANK_INTERNAL || d->mask != 1 || step[1-n]->web->lanes != 1) continue;
        d->mask = 7;
        if (!cg_encodes(a->cg,pair,a->secondary)) d->mask = 1;
    }
}

/* Whether x and y encode, where the webs of the mask lie in unified registers. */
static int encodes(Assign *a, const Step *x, const Step *y, Web **loose, unsigned count, unsigned outside) {
    uint8_t bank[8];
    uint16_t index[8];
    Web *fixed[8];
    unsigned n = 0;
    const Step *s[2] = {x,y};
    for (unsigned i = 0; i < 2; ++i) for (unsigned k = 0; k < 4; ++k) {
        Web *w = k == 3 ? s[i]->web : s[i]->in[k].used ? s[i]->in[k].web : NULL;
        if (!w || (w->bank != BANK_NONE && w->bank != BANK_ANY && w->bank != BANK_INTERNAL)) continue;
        fixed[n] = w;
        bank[n] = w->bank;
        index[n++] = w->index;
    }
    for (unsigned i = 0; i < n; ++i) {
        unsigned k = 0;
        while (k < count && loose[k] != fixed[i]) ++k;
        fixed[i]->bank = k < count ? (outside>>k & 1 ? BANK_TEMP : BANK_INTERNAL) : bank[i] == BANK_NONE || (!count && bank[i] == BANK_ANY) ? BANK_TEMP : bank[i];
        if (a->p->cg->fragment || fixed[i]->bank != BANK_INTERNAL || bank[i] != BANK_INTERNAL || !fixed[i]->placed) fixed[i]->index = fixed[i]->bank == BANK_INTERNAL ? 2 : 0;
    }
    Instruction pair[2] = {cg_form(x,1),cg_form(y,1)};
    pair[0].dual = 1;
    for (unsigned i = n; i-- > 0;) { fixed[i]->bank = bank[i]; fixed[i]->index = index[i]; }
    if (a->p->cg->fragment) complete_pair(a,s,pair);
    else if (!a->secondary) turn_dots(pair,1);
    return cg_encodes(a->cg,pair,a->secondary);
}

static void add_loose(Web **list, unsigned *n, Web *w) {
    if (!w || (w->bank != BANK_ANY && !(w->bank == BANK_NONE && w->either))) return;
    for (unsigned i = 0; i < *n; ++i) if (list[i] == w) return;
    list[(*n)++] = w;
}

/* A unified result that reads the upper lanes of an internal register keeps the word for itself. */
static int is_upper_half(const Step *s) {
    if (is_inside(s->web) || s->web->bank == BANK_ANY || lane_count(s->mask) != 2 || is_function(s->op) || s->op == MOP_DOT) return 0;
    for (unsigned k = 0; k < 3; ++k) {
        const Read *r = s->in+k;
        if (!r->used || !is_inside(r->web)) continue;
        unsigned l = 0;
        while (!(s->mask>>l & 1)) ++l;
        if (r->lane[l] == LANE_Z && l < 3 && r->lane[l+1] == LANE_W) return 1;
    }
    return 0;
}

/* Orders two steps as one word. */
/* Whether a unified vector that is written lane by lane is read behind a lookup or a discard. */
static int crosses_block(const Assign *a, const Web *w) {
    int written = 0, crossed = 0;
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *s = a->steps->items+i;
        if (crossed && reads_web(s,w)) return 1;
        written |= s->web == w;
        crossed |= written && (s->op == MOP_SAMPLE || s->op == MOP_KILL);
    }
    return 0;
}
/* The first one of three reciprocals goes to a unified register beside a product that reads only internal ones. */
static int leaves_slot(const Step *x, const Step *y, Web *const *loose, unsigned n, unsigned outside) {
    if (x->op != MOP_RCP || x->mask != 1) return 0;
    if (y->op == MOP_MOVE) return 1;
    if (y->op != MOP_MUL || y->mask != 7) return 0;
    for (unsigned k = 0; k < 2; ++k) {
        const Web *w = y->in[k].web;
        unsigned m = 0;
        while (m < n && loose[m] != w) ++m;
        if (!w || !(m < n ? !(outside>>m & 1) : is_inside(w))) return 0;
    }
    return 1;
}
static int joined_as(Assign *a, const Step *x, const Step *y, Pair *out) {
    if (!can_pair(x) || !can_pair(y) || (is_function(x->op) && is_function(y->op)) || is_upper_half(x) || is_upper_half(y) || (overloads(x,y) && !(!a->p->cg->fragment && !a->secondary && is_length_beside_sum(x,y)))) return 0;
    if (!is_inside(x->web) && !is_inside(y->web) && x->web->bank != BANK_ANY && y->web->bank != BANK_ANY && (a->p->cg->fragment || (!x->web->either && !y->web->either))) return 0;
    if (a->p->cg->fragment && !a->secondary) for (unsigned k = 0; k < 2; ++k) { /* the last lane of such a vector is computed on its own */
        const Step *part = k ? y : x, *load = k ? x : y;
        if (part->op != MOP_MOVE && part->op != MOP_DOT && !is_inside(part->web) && part->web->bank != BANK_ANY && part->mask == 4 && part->web->lanes == 7 && (!is_function(part->op) || (part->op == MOP_RCP && !part->web->either) || (load->op == MOP_MOVE && crosses_block(a,part->web)))) return 0;
    }
    for (unsigned turn = 0; turn < 2; ++turn) {
        const Step *f = turn ? y : x, *g = turn ? x : y;
        Web *loose[8];
        unsigned n = 0;
        for (unsigned k = 0; k < 3; ++k) {
            if (f->in[k].used) add_loose(loose,&n,f->in[k].web);
        }
        for (unsigned k = 0; k < 3; ++k) if (g->in[k].used) add_loose(loose,&n,g->in[k].web);
        add_loose(loose,&n,f->web);
        add_loose(loose,&n,g->web);
        for (unsigned k = 0; k+1 < n; ++k) if (loose[k] == a->steps->items[0].web && loose[k]->term && term_is_mask(loose[k]->term)) { /* the first instruction rather writes a unified register */
            Web *w = loose[k];
            for (; k+1 < n; ++k) loose[k] = loose[k+1];
            loose[n-1] = w;
        }
        /* Fewest demands first: a set bit leaves a web in any register. */
        for (unsigned demand = 0; demand <= n; ++demand) for (unsigned outside = 1u<<n; outside-- > 0;) {
            unsigned bits = 0;
            int half = 0;
            for (unsigned k = 0; k < n; ++k) {
                bits += !(outside>>k & 1);
                half = half || (outside>>k & 1 && loose[k]->half);
                half = half || (outside>>k & 1 && (loose[k]->row == 1 || (loose[k]->row && loose[k] == x->web && !leaves_slot(x,y,loose,n,outside)))); /* a pair does not write a unified vector lane by lane, three lanes only behind the other step */
            }
            if (half || bits != demand || !encodes(a,f,g,loose,n,outside)) continue;
            out->first = *f;
            out->second = *g;
            out->count = 0;
            for (unsigned k = 0; k < n; ++k) if (!(outside>>k & 1)) out->inside[out->count++] = loose[k];
            if (turn && out->count > 1 && out->inside[out->count-1] == x->web && out->inside[out->count-2] == y->web) { out->inside[out->count-1] = y->web; out->inside[out->count-2] = x->web; }
            return 1;
        }
    }
    return 0;
}
/* Beside a sum a product also names its number first when there is no other way. */
static int joined(Assign *a, const Step *x, const Step *y, Pair *out) {
    if (joined_as(a,x,y,out)) return 1;
    const Step *product = x->op == MOP_MUL ? x : y, *sum = product == x ? y : x;
    if (a->p->cg->fragment || a->secondary || product->op != MOP_MUL || sum->op != MOP_ADD || product->mask != 7 || sum->mask != 7) return 0;
    Step turned = *product;
    turned.in[0] = product->in[1];
    turned.in[1] = product->in[0];
    return product == x ? joined_as(a,&turned,y,out) : joined_as(a,x,&turned,out);
}

static int cells_meet(const Web *a, unsigned p, const Web *b, unsigned q) { return a == b ? (p & q) != 0 : is_inside(a) && is_inside(b) && a->placed && b->placed && a->index == b->index; }
static unsigned read_mask(const Read *r) {
    unsigned mask = 0;
    for (unsigned k = 0; k < 4; ++k) if (r->lane[k] <= LANE_W) mask |= 1u<<r->lane[k];
    return mask;
}

/* b has to stay behind a. The internal registers are already shared. */
static int depends(const Step *a, const Step *b) {
    if (a->web && b->web && cells_meet(a->web,a->mask,b->web,b->mask)) return 1;
    for (unsigned k = 0; k < 3; ++k) {
        if (a->web && b->in[k].used && b->in[k].web && cells_meet(a->web,a->mask,b->in[k].web,a->web == b->in[k].web ? 15 : read_mask(b->in+k))) return 1;
        if (b->web && a->in[k].used && a->in[k].web && cells_meet(a->in[k].web,read_mask(a->in+k),b->web,b->mask)) return 1;
    }
    return 0;
}
/* A pair reads before it writes. */
static int blocks_pair(const Step *a, const Step *b, int lanes) {
    if (a->op == MOP_MOVE && b->op == MOP_MOVE) return 1;
    if (a->web && b->web && cells_meet(a->web,a->mask,b->web,b->mask)) return 1;
    for (unsigned k = 0; k < 3; ++k) if (a->web && b->in[k].used && b->in[k].web && cells_meet(a->web,a->mask,b->in[k].web,a->web == b->in[k].web && !lanes ? 15 : read_mask(b->in+k))) return 1;
    return 0;
}
static int is_part(const Step *s) { return s->web && lane_count(s->web->lanes) > lane_count(s->mask); }
/* Whether z copies the last lane of a loaded attribute to another vector, and y writes the first three lanes of its register. */
static int reads_last(const Assign *a, const Step *z, const Step *y) {
    return !a->p->cg->fragment && !a->secondary && z->op == MOP_MOVE && z->mask == 8 && z->web && is_inside(z->web) && y->mask == 7 && y->web && z->in[0].web && is_inside(z->in[0].web) && z->in[0].web != y->web && read_mask(z->in) == 8 &&
        !cells_meet(z->web,15,y->web,15) && !(y->in[0].web == z->web) && !(y->in[1].web == z->web) && !(y->in[2].web == z->web);
}
/* Whether z, which copies the last lanes of a vector to an output, leaves the lane alone that y writes into the same register. */
static int reads_others(const Step *z, const Step *y) {
    return z->op == MOP_MOVE && z->web && z->web->bank == BANK_OUTPUT && y->op == MOP_DOT && y->web && z->in[0].web && is_inside(y->web) && is_inside(z->in[0].web) && z->in[0].web != y->web && !(read_mask(z->in) & y->mask);
}

static void move_step(Steps *s, uint32_t from, uint32_t to) {
    Step x = s->items[from];
    if (from > to) memmove(s->items+to+1,s->items+to,(from-to)*sizeof x);
    else memmove(s->items+from,s->items+from+1,(to-from)*sizeof x);
    s->items[to] = x;
}

static void settle(Web *w) {
    w->bank = w->home ? BANK_OUTPUT : BANK_NONE;
    if (w->home) w->index = (uint16_t)(w->home-1);
}
/* The four rows of a matrix product stay together. */
static int is_matrix(const Steps *s, uint32_t i) {
    const Step *x = s->items+i;
    if (x->op != MOP_DOT || !x->vector) return 0;
    for (unsigned row = x->row; row > 0;) {
        if (!i) return 0;
        const Step *y = s->items+--i;
        if (y->kept) continue;
        if (y->op != MOP_DOT || y->vector != x->vector || y->row != --row || y->dual) return 0;
    }
    for (unsigned row = 0; row < 4; ++i) {
        if (i >= s->count) return 0;
        const Step *y = s->items+i;
        if (y->kept) continue;
        if (y->op != MOP_DOT || y->vector != x->vector || y->row != row++ || y->dual) return 0;
    }
    return 1;
}

/* Results of functions that only functions read are values of their own in every lane. */
static void split_results(Assign *a) {
    Steps *s = a->steps;
    for (uint32_t i = 0; i < s->count; ++i) {
        Web *w = s->items[i].web, *part[4] = {NULL};
        int good = w && w->bank == BANK_NONE && w->words > 2 && !w->half && !w->result && !w->home && !w->over && is_function(s->items[i].op);
        unsigned readers = 0, written = 0;
        for (uint32_t k = 0; k < s->count; ++k) if (s->items[k].web == w) written |= s->items[k].mask;
        for (uint32_t k = 0; k < s->count && good; ++k) {
            const Step *x = s->items+k;
            if (x->web == w) good = is_function(x->op) && !(x->mask & (x->mask-1));
            for (unsigned n = 0; n < 3 && good; ++n) if (x->in[n].used && x->in[n].web == w) { ++readers; good = is_function(x->op) && !(x->mask & (x->mask-1)); }
        }
        if (w && !good && is_function(s->items[i].op) && w->bank == BANK_NONE && (written == 15 || written == 7) && !w->half && !w->result && !w->home && !w->over && !(s->items[i].mask & (s->items[i].mask-1))) {
            w->either = 1;
            w->row = written == 15 ? 1 : 2;
        }
        if (!good || !readers) continue;
        for (uint32_t k = 0; k < s->count; ++k) {
            Step *x = s->items+k;
            unsigned l = lowest_lane(x->mask);
            Read *r = x->in;
            if (r->used && r->web == w && part[r->lane[l]]) {
                r->web = part[r->lane[l]];
                r->lane[l] = LANE_X;
            }
            if (x->web != w) continue;
            if (!part[l]) {
                part[l] = NEW(a->cg,Web);
                *part[l] = *w;
                part[l]->words = part[l]->lanes = 1;
                part[l]->chained = 3;
                part[l]->whole = w;
                part[l]->either = 1;
                *PUSH(a->cg,a->p->webs) = part[l];
            }
            x->web = part[l];
            x->mask = 1;
            r->lane[0] = r->lane[l];
            if (l) r->lane[l] = LANE_NONE;
        }
    }
}
/* The load of a hardware constant as it is when the constant comes from the literal pool. */
static int from_pool(const Assign *a, const Step *x, Web *pool, Step *out) {
    if (!a->p->cg->fragment || a->secondary || a->cg->hints.settled || a->cg->hints.pooled == COUNT(a->cg->hints.pool) || a->cg->hints.joined == COUNT(a->cg->hints.joins)) return 0;
    if ((x->op == MOP_MUL || x->op == MOP_ADD) && x->term && x->web && !(x->mask & (x->mask-1))) {
        unsigned l = lowest_lane(x->mask), k = 0;
        while (k < 2 && (x->in[k].web || x->in[k].immediate || !x->in[k].value[l] || x->in[k].value[l]>>31)) ++k;
        if (k == 2 || !x->in[1-k].web || (!is_inside(x->in[1-k].web) && x->in[1-k].web->bank != BANK_ANY)) return 0;
        *out = *x;
        memset(pool,0,sizeof *pool);
        pool->bank = BANK_SA;
        pool->index = (uint16_t)((a->p->secondary_words+1)/2*2);
        pool->words = 2;
        pool->literal = 1;
        out->in[k].web = pool;
        memset(out->in[k].lane,LANE_NONE,4);
        out->in[k].lane[l] = LANE_X;
        return 1;
    }
    if (x->op != MOP_MOVE || !x->term || x->term->kind != TERM_LITERAL || x->term->width != 1 || x->in[0].web || !x->web || !is_inside(x->web) || x->mask & (x->mask-1)) return 0;
    *out = *x;
    memset(pool,0,sizeof *pool);
    pool->bank = BANK_SA;
    pool->index = (uint16_t)((a->p->secondary_words+1)/2*2);
    pool->words = 2;
    pool->literal = 1;
    out->in[0].web = pool;
    for (unsigned l = 0; l < 4; ++l) if (x->mask>>l & 1) out->in[0].lane[l] = x->mask == 2 ? LANE_Y : LANE_X;
    return 1;
}
/* Whether step m may load its lane into the internal register from which the function of step n has just read it, while
 * the next functions still read the other lanes. The first result of the functions is written in three lanes then. */
static int reuses_lane(const Steps *s, uint32_t n, uint32_t m, const Step *y) {
    const Step *x = s->items+n;
    if (y->op != MOP_MOVE || y->mask != 1 || !is_inside(y->web) || !y->web->placed || y->web->lanes != 1) return 0;
    if (!is_function(x->op) || x->mask != 1 || !is_inside(x->web) || x->web->index == y->web->index || !is_inside(x->in[0].web) || x->in[0].web->index != y->web->index || x->in[0].lane[0] != LANE_X) return 0;
    if (x->web->lanes == 1) return 0;
    for (uint32_t i = 0; i < n; ++i) if (s->items[i].web == x->web) return 0;
    for (uint32_t i = n+1; i < m; ++i) {
        const Step *z = s->items+i;
        if (is_inside(z->web) && z->web->index == y->web->index && z->mask & 1) return 0;
        for (unsigned k = 0; k < 3; ++k) if (z->in[k].used && is_inside(z->in[k].web) && z->in[k].web->index == y->web->index && read_mask(z->in+k) & 1) return 0;
    }
    return 1;
}
/* An operation of three lanes beside a move of the last one is computed with four when nothing reads its last lane. */
static int widens(const Assign *a, const Step *x, const Step *y, uint32_t m, Step *out) {
    const Steps *s = a->steps;
    if (!a->p->cg->fragment || a->secondary || (x->op != MOP_MOVE && !is_function(x->op)) || x->mask != 8 || !is_inside(x->web) || !is_inside(y->web) || y->mask != 7 || y->when) return 0;
    if (y->op != MOP_MUL && y->op != MOP_ADD && (y->op != MOP_MOVE || x->op == MOP_MOVE)) return 0;
    for (uint32_t i = 0; i < m; ++i) if (s->items[i].web == y->web && s->items[i].mask & 8) return 0;
    for (uint32_t i = m+1; i < s->count; ++i) {
        const Step *z = s->items+i;
        for (unsigned k = 0; k < 3; ++k) if (z->in[k].used && z->in[k].web == y->web && read_mask(z->in+k) & 8) return 0;
        if (z->web == y->web && z->mask & 8) break;
    }
    out->mask = 15;
    for (unsigned k = 0; k < (y->op == MOP_MOVE ? 1u : 2u); ++k) {
        uint8_t *lane = out->in[k].lane;
        if (!y->in[k].web) return 0;
        if (lane[0] == LANE_X && lane[1] == LANE_Y && lane[2] == LANE_Z) lane[3] = LANE_W;
        else if (lane[0] == lane[1] && lane[0] == lane[2]) lane[3] = lane[0];
        else return 0;
    }
    out->broad = 1;
    return 1;
}
static int is_open_lane(const Assign *a, const Step *step, unsigned lane);
/* The copy of one lane to the last one of a register is a copy to all lanes beside a product or a sum of three lanes. The others may be written later. */
static int spreads(const Assign *a, const Step *x, const Step *y, Step *out) {
    if (!a->p->cg->fragment || a->secondary || y->op != MOP_MOVE || y->mask != 8 || !is_inside(y->web) || !y->in[0].web) return 0;
    for (unsigned l = 0; l < 3 && y->web->lanes != 8; ++l) if (!is_open_lane(a,y,l)) return 0;
    if ((x->op != MOP_MUL && x->op != MOP_ADD && ((x->op != MOP_MAD && !is_function(x->op)) || y->web->lanes == 8)) || (x->mask != 7 && (x->mask != 1 || y->web->lanes == 8) && !(x->mask == 4 && is_function(x->op))) || (!is_inside(x->web) && !(x->op == MOP_RSQ && x->web && x->web->bank == BANK_ANY)) || y->in[0].lane[3] > LANE_W) return 0;
    out->mask = 15;
    memset(out->in[0].lane,y->in[0].lane[3],4);
    return 1;
}
/* The result of a step that moves up to another one leaves the registers of its operands alone. */
static int place_beside(const Assign *a, const Step *s, uint32_t time) {
    if (!a->p->cg->fragment && !a->secondary) return place_inside(a,s->web);
    unsigned longer = 0;
    for (unsigned k = 0; k < 3; ++k) if (s->in[k].used && is_inside(s->in[k].web) && s->in[k].web->dies == time) { ++s->in[k].web->dies; longer |= 1u<<k; }
    int good = place_inside(a,s->web);
    for (unsigned k = 0; k < 3; ++k) if (longer>>k & 1) --s->in[k].web->dies;
    return good;
}
/* Whether a step reads lanes of an internal register that another value has taken since they were written. */
static int reads_replaced(const Assign *a) {
    const Web *owner[3][4] = {{NULL}};
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *s = a->steps->items+i;
        unsigned n = s->dual && i+1 < a->steps->count ? 2 : 1;
        for (unsigned d = 0; d < n; ++d) for (unsigned k = 0; k < 3; ++k) {
            const Web *w = s[d].in[k].used ? s[d].in[k].web : NULL;
            unsigned lanes = w && is_inside(w) && w->placed && w->index < 3 ? read_mask(s[d].in+k) : 0;
            for (unsigned l = 0; l < 4; ++l) if (lanes>>l & 1 && owner[w->index][l] && owner[w->index][l] != w) return 1;
        }
        for (unsigned d = 0; d < n; ++d) if (s[d].web && is_inside(s[d].web) && s[d].web->placed && s[d].web->index < 3) for (unsigned l = 0; l < 4; ++l) if (s[d].mask>>l & 1) owner[s[d].web->index][l] = s[d].web;
        i += n-1;
    }
    return 0;
}
/* Whether z writes the first of two numbers in unified registers and y the second one, which cannot come before it. */
static int writes_before(const Step *z, const Step *y) {
    return z->web && z->web == y->web && !is_inside(y->web) && y->web->bank != BANK_ANY && y->web->term && is_dot_pair(y->web->term) && z->mask < y->mask;
}
/* A reciprocal root that scales the vector of a pair was there before the number that has to lie inside, and takes its register first. */
static Web *earlier_root(const Assign *a, const Pair *pair) {
    if (a->p->cg->fragment || a->secondary || !pair->count) return NULL;
    for (unsigned d = 0; d < 2; ++d) {
        const Step *s = d ? &pair->second : &pair->first;
        if (s->op != MOP_MUL || lane_count(s->mask) != 3) continue;
        for (unsigned k = 0; k < 2; ++k) {
            Web *w = s->in[k].used ? s->in[k].web : NULL;
            if (!w || w->bank != BANK_ANY || w->placed || w->words != 1 || !w->term || w->term->kind != TERM_RSQ || w->born >= pair->inside[0]->born) continue;
            for (unsigned i = 0; i < pair->count; ++i) if (pair->inside[i] == w) return NULL;
            return w;
        }
    }
    return NULL;
}
/* Beside the square of a vector a function reads its operand from an internal register only when that lies behind the one of the vector. */
static void settle_operand(const Assign *a, const Pair *pair) {
    const Step *f = &pair->first, *g = &pair->second;
    if (a->p->cg->fragment || a->secondary || !is_function(f->op) || g->op != MOP_DOT || g->in[0].web != g->in[1].web) return;
    Web *own = f->in[0].used ? f->in[0].web : NULL;
    const Web *of = g->in[0].web;
    if (!own || own->bank != BANK_ANY || own->placed || own->words != 1 || !f->web || !of || !of->placed || !is_inside(of)) return;
    for (uint32_t i = 0; i < a->steps->count; ++i) if (a->steps->items[i].web == own && (a->steps->items[i].dual || (i && a->steps->items[i-1].dual))) return; /* nor when another pair computes it */
    unsigned taken = taken_inside(a,own), r = 0;
    while (taken>>r & 1) ++r;
    if ((is_inside(f->web) && f->web->placed ? f->web->index : r) < of->index) own->bank = BANK_NONE;
}
/* The product x of two numbers beside the load y of four lanes, which moves to it, is written to two lanes of unified registers. */
static int joined_twice(Assign *a, const Step *x, const Step *y, Pair *pair) {
    Step wide = *x;
    if (a->p->cg->fragment || a->secondary || x->op != MOP_MUL || x->mask != 1 || !x->web || x->web->bank != BANK_ANY || x->web->words != 1 || y->op != MOP_MOVE || y->mask != 15 || !is_inside(y->web)) return 0;
    wide.mask = 3;
    for (unsigned k = 0; k < 2; ++k) {
        if (!x->in[k].used || !x->in[k].web) return 0;
        wide.in[k].lane[1] = wide.in[k].lane[0];
    }
    if (!joined(a,&wide,y,pair) || pair->first.op != MOP_MUL) return 0;
    for (unsigned k = 0; k < pair->count; ++k) if (pair->inside[k] == x->web) return 0;
    return 1;
}
/* Joins every step with one of the next steps, which moves up, or else moves down to it. */
static int ends_block(const Step *s) { return s->op == MOP_SAMPLE || s->op == MOP_KILL || s->op == MOP_BRANCH || s->op == MOP_LABEL; }
/* The product with 1/length that gives a normalized vector of halves to its only reader, or to several that read it from an internal register. */
static int ends_normalize(const Step *s) {
    const Term *t = s->term;
    if (s->op != MOP_MUL || !term_is_pair(t) || (t->users.count != 1 && !is_inside(s->web))) return 0;
    return t->in[0].of->kind == TERM_RSQ || t->in[1].of->kind == TERM_RSQ;
}
/* The length of an internal vector of halves is a float when it can be issued with a product or a sum of the color beside it, and so is
 * the product with it. */
static void learn_length(Assign *a, uint32_t n) {
    const Steps *s = a->steps;
    const Step *of = s->items+n;
    Hints *h = &a->cg->hints;
    if (h->plain || !a->p->cg->fragment || a->secondary || h->settled || h->floated == COUNT(h->floats) || of->op != MOP_RSQ || of->dual || (n && of[-1].dual) || !of->term || !of->web || of->term->users.count != 1) return;
    const Term *t = of->term->users.items[0];
    if (t->kind != TERM_MUL || t->width != 3) return;
    for (unsigned k = 0; k < h->floated; ++k) if (h->floats[k] == term_key(t)) return;
    for (uint32_t i = 0; i < s->count; ++i) if (s->items[i].term == t && !(s->items[i].from == FORMAT_F16 && s->items[i].in[0].web && s->items[i].in[1].web && (is_inside(s->items[i].in[0].web) || is_inside(s->items[i].in[1].web)) && (of->web->half || is_inside(s->items[i].web)))) return;
    Web result, source;
    Step x = *of;
    if (!of->in[0].web) return;
    source = *of->in[0].web; /* in any register as well */
    if (source.bank == BANK_NONE && !source.half) source.bank = BANK_ANY;
    x.in[0].web = &source;
    memset(&result,0,sizeof result);
    result.bank = BANK_ANY;
    result.words = 1;
    result.lanes = 1;
    x.web = &result;
    x.from = x.to = FORMAT_F32;
    for (unsigned down = 0; down < 2; ++down) for (uint32_t m = n, seen = 0; seen < WINDOW && (down ? m+1 < s->count : m > 0); ++seen) {
        m = down ? m+1 : m-1;
        const Step *y = s->items+m;
        Pair pair;
        if (ends_block(y) || depends(down ? of : y,down ? y : of)) break;
        if ((y->op != MOP_MUL && y->op != MOP_ADD && y->op != MOP_MAD) || y->mask != 7 || y->from != FORMAT_F32 || y->dual || (m && y[-1].dual) || !joined(a,y,&x,&pair)) continue;
        h->sure |= (uint8_t)(1u<<h->floated);
        h->floats[h->floated++] = term_key(t);
        cg_retry(a->cg);
    }
}
/* An operation on halves that one of the next steps could be issued with if it read internal registers is a float in the next attempt. */
static void learn_floats(Assign *a, uint32_t n) {
    const Steps *s = a->steps;
    const Step *of = s->items+n;
    Hints *h = &a->cg->hints;
    if (h->plain || !a->p->cg->fragment || a->secondary || h->settled || h->floated == COUNT(h->floats) || !of->term || of->dual || of->when || of->from != FORMAT_F16 || !of->web) return;
    for (unsigned k = 0; k < 2; ++k) if (of->in[k].used && of->in[k].web && of->in[k].web->half && of->in[k].web->term && of->in[k].web->term->stored) return; /* halves that are kept over a lookup are read where they lie */
    int product = of->op == MOP_MUL && (of->mask == 7 || (of->mask == 15 && of->term->base == BASE_FLOAT)) && of->in[0].web && of->in[1].web && (is_soft(of->in[0].web) || is_soft(of->in[1].web) || of->in[0].web->half || of->in[1].web->half); /* the last step of a normalization */
    int sum = of->op == MOP_MAD && of->mask == 7 && of->term->base == BASE_FLOAT && of->in[0].web && of->in[1].web && of->in[2].web && of->in[0].web->half != of->in[1].web->half && !of->in[2].web->half && (is_soft(of->in[2].web) || is_inside(of->in[2].web)) &&
        (is_soft(of->in[of->in[0].web->half != 0].web) || is_inside(of->in[of->in[0].web->half != 0].web)); /* a light map that scales a color beside a sum */
    product = product || sum;
    if (product && !ends_normalize(of) && of->in[0].web->half && of->in[1].web->half) return; /* both would have to be loaded for it */
    if (of->web->result || (!product && (of->op != MOP_DOT || of->mask & (of->mask-1) || !of->in[0].web || !of->in[1].web || (of->in[0].web != of->in[1].web ? !of->in[0].web->half == !of->in[1].web->half || !is_inside(of->in[of->in[0].web->half != 0].web) : !of->in[0].web->half)))) return;
    for (unsigned k = 0; k < h->floated; ++k) if (h->floats[k] == term_key(of->term)) return;
    Web fake, result;
    Step x = *of;
    memset(&fake,0,sizeof fake);
    fake.bank = BANK_INTERNAL;
    fake.words = 4;
    fake.lanes = 7;
    result = fake;
    x.from = x.to = FORMAT_F32;
    if (!product) x.detail = 3;
    x.padded = 0;
    for (unsigned k = 0; k < (sum ? 3u : 2u); ++k) {
        if ((product || of->in[0].web != of->in[1].web) && !is_soft(x.in[k].web) && !x.in[k].web->half) continue;
        x.in[k].web = &fake;
        for (unsigned l = 0; l < 4 && !product; ++l) x.in[k].lane[l] = l < 3 ? (uint8_t)l : (uint8_t)LANE_NONE;
    }
    for (uint32_t m = n+1, seen = 0; m < s->count && seen < WINDOW; ++m) {
        const Step *y = s->items+m;
        Pair pair;
        if (ends_block(y)) break;
        if (y->dual) { ++m; ++seen; continue; }
        if (y->kept && !is_inside(y->in[0].web)) continue;
        ++seen;
        int length = product && y->op == MOP_RSQ && ends_normalize(of); /* that of the next vector */
        x.web = length ? &result : of->web;
        if ((y->op != MOP_MOVE && !length) || blocks_pair(of,y,0) || is_matrix(s,m) || !joined(a,&x,y,&pair)) continue;
        int blocked = 0;
        for (uint32_t z = n+1; z < m && !blocked; ++z) blocked = depends(s->items+z,y);
        if (blocked) continue;
        h->floats[h->floated++] = term_key(of->term);
        cg_retry(a->cg);
    }
    for (uint32_t m = n; m-- > 0 && m+WINDOW > n && product && !ends_normalize(of) && of->term->base == BASE_FLOAT && of->in[0].web->half != of->in[1].web->half;) { /* a function of one lane moves down to it */
        const Step *y = s->items+m;
        Pair pair;
        if (ends_block(y)) break;
        if (!is_function(y->op) || depends(y,of) || y->dual || (m && y[-1].dual) || y->kept || lane_count(y->mask) != 1) continue;
        int blocked = 0;
        for (uint32_t z = m+1; z < n && !blocked; ++z) blocked = depends(y,s->items+z);
        x.web = of->web;
        if (blocked || !joined(a,y,&x,&pair)) continue;
        h->floats[h->floated++] = term_key(of->term);
        cg_retry(a->cg);
    }
    for (uint32_t m = n; m-- > 0 && m+WINDOW > n && !product;) { /* or that it could have joined */
        const Step *y = s->items+m;
        Pair pair;
        if (ends_block(y) || depends(y,of)) break;
        if (y->op != MOP_MOVE || y->dual || (m && y[-1].dual) || y->kept || is_matrix(s,m) || !joined(a,y,&x,&pair)) continue;
        h->floats[h->floated++] = term_key(of->term);
        cg_retry(a->cg);
    }
}
/* It stays one of halves when that did not come true. */
static void check_floats(Assign *a) {
    Hints *h = &a->cg->hints;
    for (uint32_t i = 0; i < a->steps->count && !a->secondary; ++i) { /* an internal register takes three lanes as they are */
        Step *x = a->steps->items+i;
        if (x->op != MOP_MAD || x->from != FORMAT_F16 || x->mask != 15 || !x->term || !x->term->within || x->term->width != 3 || !is_inside(x->web)) continue;
        x->mask = 7;
        x->web->lanes = 7;
        for (unsigned k = 0; k < 3; ++k) x->in[k].lane[3] = LANE_NONE;
    }
    for (uint32_t i = 0; i < a->steps->count && !a->secondary && !h->settled && !h->plain; ++i) {
        const Step *x = a->steps->items+i;
        if (x->op == MOP_DOT && x->from == FORMAT_F16 && x->term && x->in[0].web == x->in[1].web && is_inside(x->in[0].web) && is_inside(x->web) && h->floated < COUNT(h->floats)) { /* its operands and its result have become floats */
            h->sure |= (uint8_t)(1u<<h->floated);
            h->floats[h->floated++] = term_key(x->term);
            cg_retry(a->cg);
        }
        if (x->op == MOP_MUL && x->from == FORMAT_F16 && x->mask == 7 && x->term && ends_normalize(x) && is_inside(x->web) && x->in[0].web && is_inside(x->in[0].web) && x->in[1].web && is_inside(x->in[1].web) && h->floated < COUNT(h->floats)) { /* so have both factors */
            int known = 0;
            for (unsigned k = 0; k < h->floated; ++k) known = known || h->floats[k] == term_key(x->term);
            if (!known) {
                h->sure |= (uint8_t)(1u<<h->floated);
                h->floats[h->floated++] = term_key(x->term);
                cg_retry(a->cg);
            }
        }
        for (unsigned k = 0; k < h->floated; ++k) if (x->term && !((h->refused | h->sure)>>k & 1) && (x->op == MOP_DOT || x->op == MOP_MUL || (x->op == MOP_MAD && x->mask == 7)) && x->term->floated == k+1 && !x->dual && !(i && x[-1].dual)) {
            h->refused |= (uint8_t)(1u<<k);
            cg_retry(a->cg);
        }
    }
}
/* Whether the pair at first can be encoded with the registers that its values have by now. The others may lie anywhere. */
static int fits_registers(Assign *a, uint32_t first) {
    const Step *s[2] = {a->steps->items+first,a->steps->items+first+1};
    Web *open[8];
    uint8_t bank[8];
    uint16_t index[8];
    unsigned n = 0;
    for (unsigned i = 0; i < 2; ++i) for (unsigned k = 0; k < 4; ++k) {
        Web *w = k == 3 ? s[i]->web : s[i]->in[k].used ? s[i]->in[k].web : NULL;
        if (!w || w->placed || (w->bank != BANK_NONE && w->bank != BANK_ANY)) continue;
        open[n] = w;
        bank[n] = w->bank;
        index[n++] = w->index;
        w->bank = BANK_TEMP;
        w->index = 0;
    }
    Instruction pair[2] = {cg_form(s[0],1),cg_form(s[1],1)};
    pair[0].dual = 1;
    for (unsigned i = n; i-- > 0;) { open[i]->bank = bank[i]; open[i]->index = index[i]; }
    complete_pair(a,s,pair);
    return cg_encodes(a->cg,pair,a->secondary);
}
/* The internal registers that w cannot take, beside the operands of a step that moves up when it is its result. */
static unsigned taken_beside(const Assign *a, const Web *w, const Step *moved, uint32_t time, const Pair *pair) {
    unsigned longer = 0;
    if (!moved || w->born != time || (moved->op == MOP_DOT && moved->in[1].web && !is_inside(moved->in[1].web) && !is_function(pair->first.op) && !is_function(pair->second.op))) return taken_inside(a,w);
    for (unsigned k = 0; k < 3; ++k) if (moved->in[k].used && is_inside(moved->in[k].web) && moved->in[k].web->dies == time) { ++moved->in[k].web->dies; longer |= 1u<<k; }
    unsigned taken = taken_inside(a,w);
    for (unsigned k = 0; k < 3; ++k) if (longer>>k & 1) --moved->in[k].web->dies;
    return taken;
}
/* The lowest free registers of the values from k on with which the pair can be encoded. */
static int place_encoded(Assign *a, Pair *pair, unsigned k, const Step *moved, uint32_t first) {
    if (k == pair->count) return fits_registers(a,first);
    Web *w = pair->inside[k];
    uint8_t bank = w->bank;
    unsigned free = taken_beside(a,w,moved,a->steps->items[first].time,pair), taken = taken_inside(a,w);
    int host = w->host && w->host->placed && is_inside(w->host) ? w->host->index : -1, same = -1;
    if (w == a->sum && (free | 1u<<a->reserved) != 7) free |= 1u<<a->reserved;
    for (unsigned n = 0; n < 2; ++n) { /* a product or a sum of one lane writes the register of its second operand, one of three lanes when the function reads it as well */
        const Step *f = a->steps->items+first+n, *g = a->steps->items+first+!n;
        if ((f->op == MOP_MUL || f->op == MOP_ADD) && (f->mask == 1 || (f->mask == 7 && is_function(g->op) && reads_web(g,w))) && f->web != w && is_inside(f->web) && f->web->placed && f->in[1].used && f->in[1].web == w && !(f->op == MOP_MUL && f->in[0].web == w && g->op == MOP_MOVE) && !(free>>f->web->index & 1)) same = f->web->index;
    }
    for (unsigned n = 0; n < 7; ++n) { /* at last those of the operands */
        unsigned r = n ? (n-1)%3 : same < 0 ? 3 : (unsigned)same;
        if (host >= 0 ? n || (r = (unsigned)host) > 2 : r > 2 || (n < 4 ? free>>r & 1 : taken>>r & 1 || !(free>>r & 1))) continue;
        w->bank = BANK_INTERNAL;
        w->index = (uint16_t)r;
        w->placed = 1;
        if (place_encoded(a,pair,k+1,moved,first)) return 1;
        w->bank = bank;
        w->placed = 0;
    }
    return 0;
}
/* A pair that no registers of its loose values allow may be possible when a vector that it reads lies in another one. The next attempt puts it there. */
static int is_length(const Assign *a, const Step *s);
static void learn_register(Assign *a, Pair *pair, const Step *moved, uint32_t first) {
    Hints *h = &a->cg->hints;
    if (h->settled || h->steered == COUNT(h->steers)) return;
    for (unsigned n = 0; n < 2; ++n) for (unsigned k = 0; k < 3; ++k) {
        const Read *from = a->steps->items[first+n].in+k;
        Web *w = from->used ? from->web : NULL;
        if (!w || !is_inside(w) || !w->placed || w->words < 2 || !w->term || w->host || steered_to(a,w) < 3 || !is_length(a,a->steps->items+first+n)) continue;
        uint16_t index = w->index;
        for (unsigned r = 3; r-- > 0;) {
            if (r == index) continue;
            w->index = (uint16_t)r;
            int good = place_encoded(a,pair,0,moved,first);
            for (unsigned m = 0; m < pair->count; ++m) { pair->inside[m]->bank = pair->inside[m]->either ? BANK_NONE : BANK_ANY; pair->inside[m]->placed = 0; }
            w->index = index;
            if (!good) continue;
            h->steers[h->steered].key = term_key(w->term);
            h->steers[h->steered++].at = (uint8_t)r;
            cg_retry(a->cg);
        }
    }
}
/* The length of a vector for its reciprocal. */
static int is_length(const Assign *a, const Step *s) {
    if (!a->p->cg->fragment || a->secondary || s->op != MOP_DOT || s->in[0].web != s->in[1].web || !is_inside(s->in[0].web)) return 0;
    for (uint32_t i = 0; i < a->steps->count; ++i) if (reads_web(a->steps->items+i,s->web)) return a->steps->items[i].op == MOP_RSQ;
    return 0;
}
/* Whether a value that the pair wants in an internal register is still needed behind a lookup or a discard. */
static int outlasts_block(const Assign *a, const Pair *pair) {
    for (uint32_t i = 0; i < a->steps->count; ++i) if (ends_block(a->steps->items+i)) for (unsigned k = 0; k < pair->count; ++k) {
        int before = 0, behind = 0;
        for (uint32_t n = 0; n < a->steps->count; ++n) {
            before |= n < i && a->steps->items[n].web == pair->inside[k];
            behind |= n > i && reads_web(a->steps->items+n,pair->inside[k]);
        }
        if (before && behind) return 1;
    }
    return 0;
}
/* Whether the pairs that write these values can still be encoded now that they lie in internal registers. */
static int keeps_writers(Assign *a, const Pair *pair) {
    int loads = pair->first.op == MOP_MOVE || pair->second.op == MOP_MOVE;
    for (unsigned k = 0; k < pair->count; ++k) for (uint32_t i = 1; i < a->steps->count && pair->inside[k]->either; ++i)
        if (a->steps->items[i].web == pair->inside[k] && a->steps->items[i-1].dual && is_length(a,a->steps->items+i) && (loads || !fits_registers(a,i-1))) return 0;
    return 1;
}
/* Whether the only reader of a single value adds another one to its product with a varying that it reads where it lies: it takes the value from an internal register. */
static int joins_varying(const Assign *a, const Web *w) {
    const Step *reader = NULL;
    for (uint32_t i = 0; i < a->steps->count; ++i) if (reads_web(a->steps->items+i,w)) {
        if (reader) return 0;
        reader = a->steps->items+i;
    }
    if (!reader || reader->op != MOP_MAD || reader->mask != 7 || w->words != 1) return 0;
    int other = 0;
    for (unsigned k = 0; k < 2; ++k) other |= reader->in[k].used && reader->in[k].web && reader->in[k].web != w && reader->in[k].web->bank == BANK_PA;
    return other && reader->in[2].used && is_inside(reader->in[2].web) && taken_inside(a,w) != 7;
}
/* Whether a step can be encoded when what has no register yet lies in unified ones. */
static int encodes_open(const Assign *a, const Step *s) {
    Web *open[4];
    uint8_t bank[4];
    unsigned n = 0;
    for (unsigned k = 0; k < 4; ++k) {
        Web *w = k == 3 ? s->web : s->in[k].used ? s->in[k].web : NULL;
        if (!w || w->placed || (w->bank != BANK_ANY && w->bank != BANK_NONE)) continue;
        bank[n] = w->bank;
        w->bank = BANK_TEMP;
        open[n++] = w;
    }
    Instruction form = cg_form(s,0);
    int good = cg_encodes(a->cg,&form,a->secondary);
    while (n > 0) { --n; open[n]->bank = bank[n]; }
    return good;
}
/* Two dot products side by side, of which one is issued with a load, stay in an internal register. */
static void keep_dots(Assign *a, const Pair *pair) {
    Web *w = pair->first.web;
    if (!a->p->cg->fragment || a->secondary || pair->first.op != MOP_DOT || pair->second.op != MOP_MOVE || !w || w->bank != BANK_NONE || w->placed || w->half || w->result || w->words != 2 || !w->term || !is_dot_pair(w->term) ||
        !place_inside(a,w)) return;
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *s = a->steps->items+i;
        if (s->dual || (i && s[-1].dual) || (s->web != w && !reads_web(s,w)) || encodes_open(a,s)) continue;
        w->bank = BANK_NONE;
        w->placed = 0;
        return;
    }
    for (uint32_t i = 0; i < a->steps->count; ++i) { /* the lanes behind the second number keep their places */
        Step *s = a->steps->items+i;
        if (s->web != w || s->op != MOP_MIN || s->mask != 2 || s->in[0].negative) continue;
        s->in[0].behind[0] = LANE_Z;
        s->in[0].behind[1] = LANE_W;
    }
}
/* A sum of three lanes that goes to an internal register after all names a texel among its factors the other way round, see turns_third:
 * in its last lane, or in the other ones when it adds a uniform. */
static void turn_last(Assign *a, const Web *w) {
    const Term *t = w->term;
    if (!a->p->cg->fragment || a->secondary || !w->either || !is_inside(w) || !t || t->kind != TERM_MAD || t->width != 3 || t->half) return;
    for (unsigned k = 0; k < 2; ++k) if ((t->in[k].of->kind != TERM_INPUT && t->in[k].of->kind != TERM_QUERY) || t->in[k].negative) return;
    if (!term_is_leaf(t->in[2].of) || t->in[2].negative || (t->in[0].of->kind == TERM_QUERY) == (t->in[1].of->kind == TERM_QUERY)) return;
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        Step *s = a->steps->items+i;
        if (s->web != w || s->op != MOP_MAD || s->mask != (t->in[2].of->kind == TERM_UNIFORM ? 3 : 4)) continue;
        Read r = s->in[0];
        s->in[0] = s->in[1];
        s->in[1] = r;
    }
}
/* The copies of a texel behind a number that needs a register for every operand stay where they are. */
static int is_lent(const Step *y) {
    const Web *from = y->in[0].web, *row = from && is_inside(from) ? from : y->web;
    if (y->op != MOP_MOVE || !row || !from || !row->term || row->term->lent != 2) return 0;
    const Term *x = row->term->in[0].of;
    return (x->kind == TERM_QUERY || x->kind == TERM_SAMPLE) && (y->mask == 15 || (y->mask == 8 && row == from));
}
/* Whether the step m writes into a register whose last lane is copied from another color behind the step n. */
static int opened_between(const Assign *a, uint32_t n, uint32_t m) {
    const Step *y = a->steps->items+m;
    if (!y->web || y->mask != 1 || !y->web->term || y->web->term->kind != TERM_JOIN || !y->web->term->opened) return 0;
    for (uint32_t i = n+1; i < m; ++i) {
        const Step *z = a->steps->items+i;
        if (z->web == y->web && z->op == MOP_MOVE && z->mask == 8 && z->in[0].web && z->in[0].web->term && z->in[0].web->term->lent) return 1;
    }
    return 0;
}
/* The first lanes of a color that is put together from two variables stay in front of the last one. */
static int begins_row(const Assign *a, const Step *x) {
    const Term *t = x->web ? x->web->term : NULL;
    if (!a->p->cg->fragment || a->secondary || x->op != MOP_MOVE || x->mask != 7 || !is_inside(x->web) || !t || t->kind != TERM_JOIN || t->width != 4 || !x->in[0].web) return 0;
    for (unsigned k = 1; k < 3; ++k) if (t->in[k].of != t->in[0].of) return 0;
    return (term_is_leaf(t->in[0].of) ? !is_inside(x->in[0].web) : t->in[0].of->width == 4) && term_is_leaf(t->in[3].of) && t->in[3].of != t->in[0].of;
}
/* A copy of a computed number to several lanes, the only thing that stands beside a row of a matrix product. */
static int repeats_number(const Step *s) {
    const Web *from = s->in[0].web;
    return s->op == MOP_MOVE && s->in[0].used && from && from->words == 1 && from->term && !term_is_leaf(from->term) && is_inside(s->web) && lane_count(s->mask) > 1;
}
/* The result of the half that stays in its place does not take a register that the other one, which has moved to it, reads. */
static void avoid_other_half(Assign *a, const Pair *pair, const Web *w, const Web *stays) {
    const Step *half[2] = {&pair->first,&pair->second};
    a->avoided = 0;
    if (a->p->cg->fragment || a->secondary || w->words != 1 || w != stays) return;
    for (unsigned n = 0; n < 2; ++n) for (unsigned k = 0; k < 3 && half[n]->web == w; ++k) {
        const Web *x = half[1-n]->in[k].used ? half[1-n]->in[k].web : NULL;
        if (x && is_inside(x) && x->placed) a->avoided |= 1u<<x->index;
    }
}
/* One lane of an output that a vertex program multiplies or adds, as the last one of a vector, is never half of a pair. */
static int writes_lane(const Assign *a, const Step *s) {
    return !a->p->cg->fragment && !a->secondary && (s->op == MOP_MUL || s->op == MOP_ADD || s->op == MOP_MAD) && lane_count(s->mask) == 1 && s->web && (s->web->bank == BANK_OUTPUT || (s->web->home && !is_inside(s->web)));
}
/* The load of a variable whose length is computed beside the sum x. It stands in front of the sum then. */
static int is_load_for(const Assign *a, const Step *load, const Step *x, const Step *y) {
    return !a->p->cg->fragment && !a->secondary && x->op == MOP_ADD && y->op == MOP_DOT && is_length_beside_sum(x,y) && load->op == MOP_MOVE && load->term && term_is_leaf(load->term) && load->web == y->in[0].web && is_inside(load->web) &&
        load->in[0].web && !is_inside(load->in[0].web) && !depends(load,x) && !depends(x,load);
}
/* The other three rows of a matrix product whose first one has gone along with a function. */
static int follows_row(const Steps *s, uint32_t i) {
    const Step *x = s->items+i;
    if (x->op != MOP_DOT || !x->vector || !x->row) return 0;
    while (i-- > 0) if (s->items[i].op == MOP_DOT && s->items[i].vector == x->vector && !s->items[i].row) return s->items[i].dual || (i+1 < s->count && s->items[i+1].dual);
    return 0;
}
/* The last step of a copy of a vector to an output that begins with the second lane of a register pair, see split_copy. */
static int is_odd_copy(const Assign *a, const Steps *s, uint32_t m) {
    const Step *x = s->items+m, *first = x-1;
    return !a->p->cg->fragment && !a->secondary && m > 0 && x->op == MOP_MOVE && x->edge && x->mask == 6 && x->web->bank == BANK_OUTPUT && x->web->index & 1 && is_inside(x->in[0].web) &&
        first->op == MOP_MOVE && first->edge && first->mask == 1 && first->web == x->web && first->in[0].web == x->in[0].web && !first->dual && !x->in[0].negative;
}
/* Such a copy has no pair of lanes that an operation can take along. Its first two lanes wait in a register of their own, from which they go
 * to the output one by one, the second one first. The pair stands at n and the copy of the first lane at m. */
static void split_copy(Assign *a, Steps *s, uint32_t n, uint32_t m) {
    Step part[2], *last = s->items+m;
    for (unsigned l = 0; l < 2; ++l) {
        part[l] = *last;
        part[l].op = MOP_OR;
        part[l].mask = (uint8_t)(2u>>l);
        memset(part[l].in[0].lane,LANE_NONE,4);
        part[l].in[0].lane[1-l] = (uint8_t)(1-l);
        part[l].in[0].web = s->items[n+1].web;
    }
    last->mask = 4;
    last->in[0].lane[2] = last->in[0].lane[0] == LANE_X ? LANE_Z : last->in[0].lane[0];
    last->in[0].lane[0] = LANE_NONE;
    for (unsigned l = 0; l < 2; ++l) (void)PUSH(a->cg,*s);
    memmove(s->items+n+4,s->items+n+2,(s->count-n-4)*sizeof *s->items);
    s->items[n+2] = part[0];
    s->items[n+3] = part[1];
    find_lives(a);
}
/* The first step of an operation on a vector for such an output, which computes the last two lanes. */
static int is_odd_operation(const Assign *a, const Steps *s, uint32_t m) {
    const Step *x = s->items+m, *last = x+1;
    if (a->p->cg->fragment || a->secondary || m+1 >= s->count || (x->op != MOP_MUL && x->op != MOP_ADD && x->op != MOP_MAD) || x->mask != 6 || x->web->bank != BANK_OUTPUT || !(x->web->index & 1)) return 0;
    for (unsigned k = 0; k < 3; ++k) if (x->in[k].used != last->in[k].used || (x->in[k].used && x->in[k].web != last->in[k].web)) return 0;
    return last->op == x->op && last->web == x->web && last->mask == 1 && !x->dual && !last->dual;
}
/* The step for its first two lanes, which go to the register w. */
static Step first_lanes(const Step *s, Web *w) {
    Step x = *s;
    x.web = w;
    x.mask = 3;
    for (unsigned k = 0; k < 3; ++k) if (x.in[k].used) {
        x.in[k].lane[0] = s[1].in[k].lane[0];
        x.in[k].lane[2] = LANE_NONE;
    }
    return x;
}
/* They go to the output from there, and the other step computes the last lane. It stands at m and the pair at n, last is the one for two lanes. */
static void split_operation(Assign *a, Steps *s, uint32_t n, uint32_t m, const Step *last) {
    Step part[2];
    for (unsigned l = 0; l < 2; ++l) {
        part[l] = *last;
        part[l].op = MOP_OR;
        part[l].edge = 1;
        part[l].mask = (uint8_t)(2u>>l);
        for (unsigned k = 0; k < 3; ++k) part[l].in[k].used = k == 0;
        memset(part[l].in[0].lane,LANE_NONE,4);
        part[l].in[0].lane[1-l] = (uint8_t)(1-l);
        part[l].in[0].negative = part[l].in[0].absolute = 0;
        part[l].in[0].web = s->items[n+1].web;
    }
    s->items[m].mask = 4;
    s->items[m].remains = 1;
    for (unsigned k = 0; k < 3; ++k) if (last->in[k].used) {
        s->items[m].in[k].lane[2] = last->in[k].lane[2];
        s->items[m].in[k].lane[0] = LANE_NONE;
    }
    for (unsigned l = 0; l < 2; ++l) (void)PUSH(a->cg,*s);
    memmove(s->items+n+4,s->items+n+2,(s->count-n-4)*sizeof *s->items);
    s->items[n+2] = part[0];
    s->items[n+3] = part[1];
    find_lives(a);
}
/* The copies of a vector to an output follow the last operation that reads it. When that is a dot product for which no register is left they
 * come in front of it, and the number takes the register of the vector. */
static void lead_copies(Assign *a) {
    Steps *s = a->steps;
    if (a->secondary || a->p->cg->fragment) return;
    for (uint32_t n = 0; n+1 < s->count; ++n) {
        const Step x = s->items[n];
        Web *v = NULL;
        for (unsigned k = 0; k < 2; ++k) if (x.in[k].used && x.in[k].web && is_inside(x.in[k].web) && s->items[n+1].in[0].web == x.in[k].web) v = x.in[k].web;
        uint32_t m = n+1;
        if (x.op != MOP_DOT || lane_count(x.mask) != 1 || x.dual || (n && s->items[n-1].dual) || !x.web || x.web->words != 1 || x.web->bank != BANK_ANY || x.web->placed || !v || !v->placed || v->words < 3) continue;
        while (m < s->count && s->items[m].op == MOP_MOVE && s->items[m].in[0].web == v && s->items[m].web && s->items[m].web->bank == BANK_OUTPUT && !s->items[m].dual) ++m;
        if (m == n+1) continue;
        int good = taken_with(a,x.web,0) == 7;
        for (uint32_t i = m; i < s->count && good; ++i) good = !reads_web(s->items+i,v);
        if (!good) continue;
        for (uint32_t i = n; i+1 < m; ++i) s->items[i] = s->items[i+1];
        s->items[m-1] = x;
        find_lives(a);
        n = m-1;
    }
}
/* The single numbers of a vertex program get their internal registers again when all vectors have theirs, one after the other. */
static void rename_numbers(Assign *a) {
    LIST(Web *) list = {0};
    LIST(uint16_t) index = {0};
    int torn = 0;
    if (a->secondary || a->p->cg->fragment) return;
    for (uint32_t i = 0; i < a->steps->count; ++i) torn = torn || (a->steps->items[i].web && a->steps->items[i].web->term && a->steps->items[i].web->term->torn == 1);
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        Web *w = a->steps->items[i].web;
        if (!w || (!w->placed && !is_late(w)) || !is_inside(w) || w->host || w->phantom || !(w->words == 1 || w->third) || w->born != a->steps->items[i].time) continue;
        if (!torn && (!w->term || w->term->kind == TERM_MUL)) continue; /* a product keeps its register except beside a divided vector */
        uint32_t k = 0;
        while (k < list.count && list.items[k] != w) ++k;
        if (k < list.count) continue;
        *PUSH(a->cg,list) = w;
        *PUSH(a->cg,index) = w->index;
    }
    for (uint32_t i = 0; i < list.count; ++i) list.items[i]->placed = 0;
    uint32_t done = 0;
    while (done < list.count && place_inside(a,list.items[done])) ++done;
    if (done == list.count) return;
    for (uint32_t i = 0; i < list.count; ++i) list.items[i]->placed = 0;
    for (uint32_t i = 0; i < list.count; ++i) if (!is_late(list.items[i])) { list.items[i]->index = index.items[i]; list.items[i]->placed = 1; }
    for (uint32_t i = 0; i < list.count; ++i) if (is_late(list.items[i]) && !place_inside(a,list.items[i])) {
        list.items[i]->bank = BANK_NONE;
        list.items[i]->words = 1;
    }
}
static void find_pairs(Assign *a) {
    Steps *s = a->steps;
    for (uint32_t i = 0; i < a->p->webs.count; ++i) if (!is_inside(a->p->webs.items[i]) || !a->p->webs.items[i]->lanes) a->p->webs.items[i]->lanes = 0;
    for (uint32_t i = 0; i < s->count; ++i) if (s->items[i].web) s->items[i].web->lanes |= s->items[i].mask;
    Step *saved = cg_alloc(a->cg,(s->count+1)*sizeof *saved);
    uint32_t room = s->count+1;
    for (uint32_t n = 0; n < s->count; ++n) {
        if (s->count >= room) { room = s->count+1; saved = cg_alloc(a->cg,room*sizeof *saved); }
        if (s->items[n].dual) { ++n; continue; } /* a pair that a step has moved down to */
        int found = 0;
        Web pool;
        Step load;
        int loads = from_pool(a,s->items+n,&pool,&load);
        learn_floats(a,n);
        learn_length(a,n);
        int row = is_matrix(s,n);
        if (row && s->items[n].row) continue;
        if (!can_pair(loads ? &load : s->items+n) || (row && (a->p->cg->fragment || a->secondary))) continue;
        int takes_row = !a->p->cg->fragment && !a->secondary && !loads && (is_function(s->items[n].op) || (s->items[n].op == MOP_MOVE && s->items[n].web && s->items[n].web->bank == BANK_OUTPUT && s->items[n].in[0].web && is_inside(s->items[n].in[0].web))); /* a function takes the first of four rows along, and so does the copy of a color whose register the row overwrites */
        int stays = row || (!a->p->cg->fragment && !a->secondary && s->items[n].op == MOP_DOT && s->items[n].vector && s->items[n].web && s->items[n].web->bank == BANK_OUTPUT && s->items[n].web->index < 4); /* a row of the position does not move down */
        int nearest = !a->p->cg->fragment && !a->secondary; /* in vertex programs the next step that fits is taken, whichever of the two moves */
        for (uint32_t span = 1; span < (nearest ? 3*WINDOW : 2u) && !found; ++span) for (int down = 0; down < 2 - stays && !found; ++down) {
            for (uint32_t m = n+1, seen = 0; m < s->count && seen < WINDOW && !found; ++m) {
                if (ends_block(s->items+m)) break; /* internal registers do not outlast it */
                if (s->items[m].dual) { ++m; ++seen; continue; }
                if (s->items[m].kept && !is_inside(s->items[m].in[0].web)) continue;
                if (m+1 < s->count && is_odd_copy(a,s,m+1)) continue; /* it counts as one step with the next one */
                if (!a->p->cg->fragment && !a->secondary && s->items[m].op == MOP_MOVE && !s->items[m].edge && s->items[m].web->bank == BANK_NONE && s->items[m].in[0].web && s->items[m].in[0].web->bank == BANK_OUTPUT) continue; /* nor does the copy of two lanes for the next one, see emit_sum */
                if (!a->p->cg->fragment && !a->secondary && s->items[m].op == MOP_PACK && s->items[m].web->bank == BANK_OUTPUT && m > 0 && s->items[m].in[0].web == s->items[m-1].web) continue; /* an output that takes a changed lane beside another one counts as one step with the change */
                seen += a->p->cg->fragment || a->secondary || m < n+3 || !s->items[m].term || s->items[m].term != s->items[m-1].term || s->items[m].term != s->items[m-2].term; /* three lanes of one operation count as two steps */
                if (nearest && m != n+span) continue;
                Pair pair;
                const Step *x = loads ? &load : s->items+n, *y = s->items+m;
                Step other;
                if (!loads && from_pool(a,y,&pool,&other)) y = &other;
                Web *held = NULL;
                Step apart, whole;
                int odd = down ? 0 : is_odd_copy(a,s,m) && y->in[0].lane[1] == LANE_Y && y->in[0].lane[2] == LANE_Z ? 1 : is_function(x->op) && is_odd_operation(a,s,m) ? 2 : 0;
                if (odd) {
                    held = NEW(a->cg,Web);
                    held->bank = BANK_NONE;
                    held->words = 2;
                    held->used = 1;
                    held->lanes = 3;
                    *PUSH(a->cg,a->p->webs) = held;
                    whole = *y;
                    apart = first_lanes(y,held);
                    if (odd == 1) { /* the copy of its first lane stands in front of it */
                        apart.edge = 0;
                        apart.in[0].lane[0] = LANE_X;
                    }
                    y = &apart;
                }
                Step wide = *x, moved = *y;
                int reuses = !down && reuses_lane(s,n,m,y);
                if (reuses) { wide.mask = 7; x = &wide; }
                if (row && !repeats_number(y)) continue;
                if (writes_lane(a,x) || writes_lane(a,y)) continue;
                if (down && !a->p->cg->fragment && !a->secondary && x->op == MOP_ADD && x->mask == 7 && is_function(y->op)) continue; /* a vector does not wait for a function */
                if (blocks_pair(x,y,!a->p->cg->fragment && !a->secondary) || (is_matrix(s,m) && !(takes_row && !down && !s->items[m].row)) || (takes_row && follows_row(s,m)) || (down && begins_row(a,x)) || (!down && (opened_between(a,n,m) || is_lent(y)))) continue;
                for (int form = 0; form < 2 && !found; ++form) { /* two ways to write the copy of an alpha */
                Step all = *y;
                if (!form) { /* a reciprocal root rather stands in an internal register beside a copy to all lanes */
                    int inside = 0;
                    if (down || x->op != MOP_RSQ || !x->web || x->web->lanes != 1 || !copies_last(a,y) || !spreads(a,x,y,&all) || !joined(a,x,&all,&pair)) continue;
                    for (unsigned k = 0; k < pair.count; ++k) inside = inside || pair.inside[k] == x->web;
                    if (!inside && !is_inside(x->web) && pair.count < 8) pair.inside[pair.count++] = x->web;
                }
                else if (!down && joined_twice(a,x,y,&pair)) ;
                else if (!joined(a,x,y,&pair)) {
                    Step whole = *y, wider = *x;
                    if (!((widens(a,x,y,m,&whole) || spreads(a,x,y,&whole)) && joined(a,x,&whole,&pair)) && !(!down && !reuses && copies_last(a,y) && x->op == MOP_MUL && x->web != y->web && widens(a,y,x,n,&wider) && joined(a,&wider,y,&pair))) continue;
                }
                if (a->p->cg->fragment && !a->secondary && outlasts_block(a,&pair)) continue;
                int last = !a->p->cg->fragment && !a->secondary && x->op == MOP_DOT && y->op == MOP_FRACTION && x->mask == 4 && x->web->lanes == 7; /* the last row of a rotated vector may wait */
                int blocked = down && !last && is_part(x) && !(!a->secondary && is_function(y->op) && ((a->p->cg->fragment && x->op == MOP_MOVE) || (x->op == MOP_DOT && y->op == MOP_RSQ && (a->p->cg->fragment || x->detail == 4))));
                if (!down && !reuses && !blocked && m == n+2 && is_load_for(a,s->items+n+1,x,y)) { /* it is tried in the next turn */
                    move_step(s,n+1,n);
                    find_lives(a);
                    found = 3;
                    continue;
                }
                for (uint32_t z = n+1; z < m && !blocked && !reuses; ++z) blocked = down ? depends(x,s->items+z) : copies_last(a,y) ? crosses_copy(s->items+z,y) : (depends(s->items+z,y) && !reads_last(a,s->items+z,y) && !(takes_row && reads_others(s->items+z,y))) || writes_before(s->items+z,y);
                if (blocked) continue;
                memcpy(saved,s->items,s->count*sizeof *saved);
                uint32_t first = n;
                if (down) { move_step(s,n,m-1); first = m-1; }
                else move_step(s,m,n+1);
                s->items[first] = pair.first;
                s->items[first+1] = pair.second;
                s->items[first].dual = 1;
                find_lives(a);
                if (reads_replaced(a)) { /* a step that has moved needs a value for longer */
                    memcpy(s->items,saved,s->count*sizeof *saved);
                    continue;
                }
                unsigned done = a->p->cg->fragment && !a->secondary && place_encoded(a,&pair,0,down ? NULL : &moved,first) ? pair.count : 0;
                if (!done && a->p->cg->fragment && !a->secondary && !fits_registers(a,first)) learn_register(a,&pair,down ? NULL : &moved,first);
                Web *root = earlier_root(a,&pair);
                if (root && !place_inside(a,root)) root = NULL;
                while (done < pair.count && (avoid_other_half(a,&pair,pair.inside[done],down ? NULL : x->web), (!down && pair.inside[done] == moved.web && place_beside(a,&moved,s->items[first].time)) || place_inside(a,pair.inside[done]))) ++done;
                a->avoided = 0;
                if (root && done < pair.count) { root->bank = BANK_ANY; root->placed = 0; }
                if (done == pair.count && (!keeps_writers(a,&pair) || (!a->p->cg->fragment && !a->secondary && !encodes(a,s->items+first,s->items+first+1,NULL,0,0)))) { /* also with the registers it has got */
                    while (done > 0) { --done; pair.inside[done]->bank = pair.inside[done]->either ? BANK_NONE : BANK_ANY; pair.inside[done]->placed = 0; }
                    memcpy(s->items,saved,s->count*sizeof *saved);
                    continue;
                }
                if (done == pair.count && (loads || y == &other)) { /* the constant is better loaded from the pool */
                    const Step *z = loads ? &load : &other;
                    if (z->op == MOP_MOVE) a->cg->hints.pool[a->cg->hints.pooled++] = z->term->bits[0];
                    else a->cg->hints.joins[a->cg->hints.joined++] = term_key(z->term);
                    cg_retry(a->cg);
                }
                if (done == pair.count) {
                    /* The second result goes to a unified register unless it has to be internal. */
                    if (pair.second.web->bank == BANK_ANY && a->p->cg->fragment && !a->secondary && joins_varying(a,pair.second.web) && place_inside(a,pair.second.web)) ;
                    else if (pair.second.web->bank == BANK_ANY) {
                        settle(pair.second.web);
                        if (pair.first.op == MOP_MOVE && is_length(a,&pair.second)) pair.second.web->either = pair.second.web->bank == BANK_NONE; /* until another pair needs it */
                    }
                    settle_operand(a,&pair);
                    if (pair.first.op == MOP_MUL && pair.first.mask == 3 && pair.first.web && pair.first.web->words == 1 && !a->p->cg->fragment) { pair.first.web->words = 2; pair.first.web->lanes |= 2; }
                    if (!a->p->cg->fragment && !a->secondary && pair.first.web && pair.second.web && pair.first.web->bank == BANK_ANY && is_inside(pair.second.web)) { /* not both results lie inside in every pair */
                        Web *own = pair.first.web;
                        int inside = place_inside(a,own) && encodes(a,s->items+first,s->items+first+1,NULL,0,0);
                        own->bank = BANK_ANY;
                        own->placed = 0;
                        if (!inside) settle(own);
                    }
                    if (pair.first.op == MOP_RCP && pair.first.web->row && pair.first.web->bank == BANK_NONE) pair.first.web->either = 0; /* the others follow it */
                    keep_dots(a,&pair);
                    for (unsigned k = 0; k < pair.count; ++k) turn_last(a,pair.inside[k]);
                    if (odd == 1) split_copy(a,s,n,m);
                    if (odd == 2) split_operation(a,s,n,m+1,&whole);
                    found = 1+down;
                    continue;
                }
                while (done-- > 0) { pair.inside[done]->bank = pair.inside[done]->either ? BANK_NONE : BANK_ANY; pair.inside[done]->placed = 0; }
                memcpy(s->items,saved,s->count*sizeof *saved);
                }
            }
        }
        if (found == 1) ++n;
        else if (found >= 2) --n;
    }
    find_lives(a);
    check_floats(a);
}

/* Single lanes ------------------------------------------------------------- */

typedef struct { Web *web; uint32_t special, degree; } Scalar;

/* Values that read an input for its only reader come first, then those with few neighbours. The rest goes to unified registers. */
/* A fraction in a unified register. */
static int is_loose_fraction(const Web *w) { return w->used && w->term && w->term->kind == TERM_FRACTION && w->words == 1 && !w->half && !is_inside(w); }
/* Single lanes take the internal registers that vectors kept free for fractions. */
static void lower_scalars(Assign *a) {
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        Web *w = a->steps->items[i].web;
        int free = 0;
        if (!w || !is_inside(w) || w->words != 1 || !w->index || !w->placed || w->host) continue;
        for (uint32_t k = 0; k < a->p->webs.count && !free; ++k) free = is_loose_fraction(a->p->webs.items[k]) && overlap(w,a->p->webs.items[k]);
        for (uint32_t k = 0; k < a->steps->count && free; ++k) if (a->steps->items[k].dual || (k && a->steps->items[k-1].dual)) free = a->steps->items[k].web != w && !reads_web(a->steps->items+k,w);
        if (free) place_inside(a,w);
    }
}
static uint32_t first_write(const Assign *a, const Web *w, unsigned lanes);
/* Whether t is computed from x, through values of any width. */
static int is_computed_from(const Term *t, const Term *x, unsigned depth) {
    if (t == x) return 1;
    if (!depth || term_is_leaf(t)) return 0;
    for (unsigned k = 0; k < t->count; ++k) if (is_computed_from(t->in[k].of,x,depth-1)) return 1;
    return 0;
}
/* The exponent of a power reads a logarithm. */
static int reads_log(const Term *t) {
    for (unsigned k = 0; k < t->count; ++k) if (t->in[k].of->kind == TERM_LOG) return 1;
    return 0;
}
/* The step that reads w when no other one does. */
static const Step *only_reader(const Assign *a, const Web *w) {
    const Step *reader = NULL;
    for (uint32_t i = 0; i < a->steps->count; ++i) if (reads_web(a->steps->items+i,w)) {
        if (reader) return NULL;
        reader = a->steps->items+i;
    }
    return reader;
}
/* A dot product that is clamped into one lane of a pair takes the first register whose next value is not computed from it. */
static int avoid_result(const Assign *a, Web *w) {
    if (!a->p->cg->fragment || a->secondary || !w->term || w->term->kind != TERM_DOT || w->words != 1 || w->host) return 0;
    const Step *first = only_reader(a,w), *last;
    if (!first || (first->op != MOP_MIN && first->op != MOP_MAX) || !first->web || is_inside(first->web)) return 0;
    last = only_reader(a,first->web);
    if (!last || (last->op != MOP_MIN && last->op != MOP_MAX) || last->mask != 3 || !last->web || !is_inside(last->web)) return 0;
    unsigned taken = taken_inside(a,w);
    int refused = 0;
    for (unsigned r = 0; r < 3; ++r) if (!(taken>>r & 1)) {
        const Step *next = NULL;
        for (const Step *x = first; x < a->steps->items+a->steps->count && !next; ++x) if (x->web && x->web->placed && is_inside(x->web) && x->web->index == r) next = x;
        if (next && next != last && next->web->term && next->web->words == 1 && reads_log(next->web->term) && is_computed_from(next->web->term,w->term,12)) { refused = 1; continue; }
        if (!refused) return 0;
        for (unsigned k = 0; k < 2 && taken; ++k) { /* not the one of the vector it reads while a third one is in use */
            const Step *own = a->steps->items+first_write(a,w,15);
            if (own->in[k].used && own->in[k].web && is_inside(own->in[k].web) && own->in[k].web->index == r) return 0;
        }
        w->bank = BANK_INTERNAL;
        w->index = (uint16_t)r;
        w->placed = 1;
        return 1;
    }
    return 0;
}
/* Whether a number is a factor of a sum of three lanes. */
static int scales_color(const Term *t) {
    for (uint32_t i = 0; t && i < t->users.count; ++i) if (scales_sum(t,t->users.items[i])) return 1;
    return 0;
}
/* A number that would lie beside the alpha of a color rather has the register that its reader writes. */
static int joins_reader(const Assign *a, Web *w) {
    const Step *y = only_reader(a,w);
    unsigned own = taken_with(a,w,1), r = 0;
    if (!y || !y->web || y->web == w || !y->web->placed || !is_inside(y->web) || y->mask != 1 || scales_color(y->web->term) || own == taken_with(a,w,0) || own>>y->web->index & 1) return 0;
    for (uint32_t i = 0; i < a->steps->count; ++i) for (unsigned k = 0; k < 3; ++k) if (a->steps->items[i].web == w && a->steps->items[i].in[k].web && is_inside(a->steps->items[i].in[k].web) && a->steps->items[i].in[k].web->index == y->web->index) return 0;
    for (unsigned taken = taken_with(a,w,0); taken>>r & 1;) ++r;
    if (r > 2 || !(own>>r & 1)) return 0;
    w->bank = BANK_INTERNAL;
    w->index = y->web->index;
    w->placed = 1;
    return 1;
}
/* A zero for which no internal register is left is part of the clamps that read it, and a vector loads it on its own. */
static int part_zero(Assign *a, Web *w) {
    Steps *s = a->steps;
    uint32_t load = 0, first = NEVER;
    while (load < s->count && s->items[load].web != w) ++load;
    if (!a->p->cg->fragment || a->secondary || load == s->count || s->items[load].op != MOP_MOVE || !s->items[load].term || s->items[load].term->kind != TERM_LITERAL || s->items[load].in[0].web || s->items[load].term->bits[0] || s->items[load].dual) return 0;
    for (uint32_t i = load+1; i < s->count; ++i) for (unsigned k = 0; k < 3; ++k) {
        Step *x = s->items+i;
        if (!x->in[k].used || x->in[k].web != w) continue;
        if (k != 1 || x->op != MOP_MAX || x->mask & (x->mask-1)) { if (first == NEVER) first = i; continue; }
        x->in[k].web = NULL;
        memset(x->in[k].lane,LANE_NONE,4);
        memset(x->in[k].value,0,sizeof x->in[k].value);
    }
    if (first == NEVER) return 0;
    w->bank = BANK_INTERNAL;
    move_step(s,load,first-1);
    find_lives(a);
    return place_inside(a,w);
}
static void place_scalars(Assign *a) {
    LIST(Scalar) list = {0};
    if (a->p->cg->fragment) lower_scalars(a);
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        Step *s = a->steps->items+i;
        Web *w = s->web;
        if (w && w->bank == BANK_ANY && (w->home || w->half)) settle(w);
        if (!w || w->bank != BANK_ANY) continue;
        Scalar x = {w,NEVER,0};
        for (unsigned k = 0; k < 3; ++k) {
            const Web *in = s->in[k].used ? s->in[k].web : NULL;
            unsigned reads = 0;
            if (!in || in->bank != BANK_PA) continue;
            unsigned lane = 0;
            while (!(read_mask(s->in+k)>>lane & 1) && lane < 3) ++lane;
            for (uint32_t j = 0; j < a->steps->count; ++j) for (unsigned m = 0; m < 3; ++m) {
                const Read *r = a->steps->items[j].in+m;
                reads += r->used && r->web == in && read_mask(r)>>lane & 1;
            }
            if (reads == 1 && in->index+lane < x.special) x.special = in->index+lane;
        }
        for (uint32_t k = 0; k < a->p->webs.count; ++k) {
            const Web *y = a->p->webs.items[k];
            if (y == w || !y->used || y->bank == BANK_SA || y->bank == BANK_OUTPUT) continue;
            uint32_t born = y->bank == BANK_PA ? 0 : y->born;
            x.degree += w->born < y->dies && born < w->dies;
        }
        *PUSH(a->cg,list) = x;
    }
    for (uint32_t i = 0; i < a->steps->count; ++i) { /* the first instruction of a block does not write an internal register when it need not */
        const Step *s = a->steps->items+i;
        if ((!i || s[-1].op == MOP_BRANCH || s[-1].op == MOP_LABEL || s[-1].op == MOP_KILL || (i > 1 && s[-1].op == MOP_NOP && s[-2].op == MOP_KILL)) && s->web && s->web->bank == BANK_ANY && !s->dual) s->web->bank = BANK_NONE;
    }
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        Web *w = a->steps->items[i].web;
        if (w && w->bank == BANK_ANY && !w->half && w->words == 2 && w->term && w->term->mask_lane == 2 && term_is_mask(w->term)) w->bank = BANK_NONE;
    }
    /* Copies between even unified registers move integers. */
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        Step *s = a->steps->items+i;
        if (s->kept && s->mask == 1 && !(s->web->index & 1) && !is_inside(s->in[0].web) && !((s->in[0].web->index+s->in[0].lane[0]) & 1)) s->op = MOP_OR;
    }
    for (;;) {
        Scalar *best = NULL;
        for (uint32_t i = 0; i < list.count; ++i) {
            Scalar *x = list.items+i;
            if (x->web->bank != BANK_ANY) continue;
            if (!best || x->special < best->special || (x->special == best->special && x->special == NEVER &&
                (x->degree < best->degree || (x->degree == best->degree && x->web->born > best->web->born)))) best = x;
        }
        if (!best) return;
        if (!avoid_result(a,best->web) && !joins_reader(a,best->web) && !place_inside(a,best->web) && !part_zero(a,best->web)) best->web->bank = BANK_NONE;
    }
}

/* Unified registers -------------------------------------------------------- */

typedef struct { uint32_t born[4], dies[4], from[4], to[4], early; unsigned read; } Span; /* a lane has no value between from and to when to is not zero. All of them count as there until early */
/* The parts of a copy with modifiers read and write at once. */
static uint32_t copy_edge(const Assign *a, uint32_t i, int last) {
    const Step *s = a->steps->items;
    if (!s[i].single || !s[i].term || s[i].term->sides) return i;
    if (last) while (i+1 < a->steps->count && s[i+1].single && s[i+1].term == s[i].term) ++i;
    else while (i > 0 && s[i-1].single && s[i-1].term == s[i].term) --i;
    return i;
}
/* The lane that the second half of a swapped pair reads after the first half has been written. */
static unsigned late_lane(const Assign *a, const Step *x) {
    if (!a->secondary || x->op != MOP_MOVE || (x->web && (x->web->part || (x->web->words > 2 && x->web->term && x->web->term->kind == TERM_JOIN)))) return LANE_NONE;
    for (unsigned l = 0; l < 4; l += 2) if (x->mask == 3u<<l && x->in[0].lane[l+1] <= LANE_W && x->in[0].lane[l] == x->in[0].lane[l+1]+1 && !(x->in[0].lane[l+1] & 1)) return x->in[0].lane[l+1];
    return LANE_NONE;
}
/* Whether a literal is copied for the main program. Only operations write over their literals. */
static int is_literal_copied(const Assign *a, const Web *w) {
    for (uint32_t i = 0; i < a->steps->count; ++i) for (unsigned k = 0; k < 3; ++k) {
        const Step *x = a->steps->items+i;
        if (x->in[k].used && x->in[k].web == w && (!x->term || x->term->kind == TERM_COPY || x->term->kind == TERM_ONE)) return 1;
    }
    return 0;
}
/* The lanes of w that the main program reads there, also as a half of a row. */
static unsigned lanes_read(const Read *r, const Web *w) {
    unsigned lanes = 0;
    if (!r->used || !r->web) return 0;
    if (r->web == w) return read_mask(r);
    for (unsigned h = 0; h < 2; ++h) if (r->web->twin[h] == w) lanes |= (read_mask(r)>>(2*h) & 3)<<r->web->twin_at[h];
    return lanes;
}
/* A value that only the second one of two blocks reads is not there in the first one, nor is the result of the first one in the second. */
static void leave_blocks(const Assign *a, const Web *w, Span *s) {
    const Steps *x = a->steps;
    for (uint32_t i = 1; i < x->count; ++i) {
        const Step *leave = x->items+i-1;
        uint32_t begin = i, end = i;
        if (x->items[i].op != MOP_LABEL || leave->op != MOP_BRANCH || leave->when) continue;
        while (begin && !(x->items[begin].op == MOP_BRANCH && x->items[begin].exit == x->items[i].term)) --begin;
        while (end < x->count && !(x->items[end].op == MOP_LABEL && x->items[end].term == leave->exit)) ++end;
        if (end == x->count || x->items[begin].op != MOP_BRANCH) continue;
        for (unsigned l = 0; l < 4; ++l) {
            uint32_t first = NEVER, last = 0; /* the first write of the second block, unless that reads it before, and the last read of the first one */
            unsigned read[2] = {0,0}, written = 0, later = 0;
            for (uint32_t n = begin; n < x->count; ++n) {
                const Step *y = x->items+n;
                for (unsigned k = 0; k < 3; ++k) if (y->in[k].used && ((y->in[k].web == w && read_mask(y->in+k)>>l & 1) || y->in[k].beside == w)) {
                    if (n > end) later = 1;
                    else read[n > i] |= n < i || first == NEVER;
                    if (n < i) last = y->time;
                }
                if (y->web != w || !(y->mask>>l & 1)) continue;
                if (n < i) written = 1;
                else if (n < end && first == NEVER) first = y->time;
            }
            if (!written && read[1] && !later) { s->from[l] = read[0] ? last : x->items[begin].time; s->to[l] = x->items[i].time; }
            else if (written && first != NEVER && !read[1]) { s->from[l] = x->items[i].time; s->to[l] = first; }
        }
    }
}
/* A value that a block replaces as a whole is not there between its last read in the block and the new value. */
static void leave_replaced(const Assign *a, const Web *w, Span *s) {
    const Steps *x = a->steps;
    for (uint32_t i = 0; i < x->count; ++i) {
        uint32_t end = i+1;
        if (x->items[i].op != MOP_BRANCH || !x->items[i].when) continue;
        while (end < x->count && x->items[end].op != MOP_LABEL && x->items[end].op != MOP_BRANCH) ++end;
        if (end == x->count || x->items[end].op != MOP_LABEL || x->items[end].term != x->items[i].exit) continue;
        for (unsigned l = 0; l < 4; ++l) {
            uint32_t last = x->items[i].time, first = NEVER;
            for (uint32_t n = i+1; n < end && first == NEVER; ++n) {
                const Step *y = x->items+n;
                for (unsigned k = 0; k < 3; ++k) if (y->in[k].used && ((y->in[k].web == w && read_mask(y->in+k)>>l & 1) || y->in[k].beside == w)) last = y->time;
                if (y->web == w && y->mask>>l & 1) first = y->time;
            }
            int there = s->born[l] < x->items[i].time || (w->bank == BANK_PA && w->term && (w->term->kind == TERM_INPUT || w->term->kind == TERM_QUERY));
            if (first != NEVER && there && last < first && !s->to[l]) { s->from[l] = last; s->to[l] = first; }
        }
    }
}
/* Where the ways of two blocks with derivatives meet, the value is not there on one of them, and its register is taken from the
 * beginning to the condition. */
static int is_from_start(const Web *w) { return w->term && w->term->kind == TERM_GUARD && w->term->relays && w->term->relays[RELAY_FALSE]; }
static Span lane_span(const Assign *a, const Web *w) {
    Span s;
    s.read = 0;
    s.early = 0;
    for (unsigned l = 0; l < 4; ++l) { s.born[l] = NEVER; s.dies[l] = s.from[l] = s.to[l] = 0; }
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *x = a->steps->items+i;
        unsigned written = x->mask;
        if (x->op == MOP_OR && w->half) written |= (written & 3 ? 3u : 0u) | (written & 12 ? 12u : 0u); /* it copies a word of two lanes */
        if (x->web && x->web->tail == w) written = 15;
        if (x->web == w || (x->web && x->web->tail == w)) for (unsigned l = 0; l < 4; ++l) if (written>>l & 1) {
            if (s.born[l] == NEVER) s.born[l] = a->steps->items[copy_edge(a,i,0)].time;
            if (s.dies[l] <= x->time) s.dies[l] = x->time+1;
        }
        for (unsigned k = 0; k < 3; ++k) if (x->in[k].used && x->in[k].beside == w) {
            s.read |= 1u<<x->in[k].beside_lane;
            if (s.dies[x->in[k].beside_lane] < x->time) s.dies[x->in[k].beside_lane] = x->time;
        }
        for (unsigned k = 0; k < 3; ++k) if (x->in[k].used && x->in[k].web == w) {
            unsigned mask = read_mask(x->in+k);
            s.read |= mask;
            uint32_t edge = copy_edge(a,i,1);
            int filled = a->secondary && !w->bank && x->term && x->term->kind == TERM_ONE && !x->term->half && !x->term->sides; /* a computed value beside constants */
            int spreads = a->secondary && w->bank == BANK_SA && !w->literal && x->term && x->term->kind == TERM_ONE && x->term->half && x->in[k].lane[0] <= LANE_W && x->in[k].lane[0] == x->in[k].lane[1]; /* one half for several lanes is written elsewhere */
            uint32_t end = (a->secondary && x->term && x->term->aside == 2) || spreads ? x->time+1 : x->single && (filled || x->apart || edge != copy_edge(a,i,0)) ? a->steps->items[edge].time+(x->apart > 1 ? 2 : 1) : x->time;
            if (a->secondary && x->term && x->term->target && x->term->target->kind == TERM_JOIN && x->term->target->apart) /* it keeps its registers until the pair is complete */
                for (uint32_t j = i+1; j < a->steps->count; ++j) if (a->steps->items[j].web == x->web) end = a->steps->items[j].time+1;
            for (unsigned l = 0; l < 4; ++l) if (mask>>l & 1 && s.dies[l] < end+(l == late_lane(a,x))) s.dies[l] = end+(l == late_lane(a,x));
        }
    }
    if (w->term && term_is_mask(w->term) && w->words == 2 && s.born[1] == NEVER) { /* a mask of one byte takes a register pair */
        s.born[1] = s.born[0];
        s.dies[1] = s.dies[0];
    }
    if (a->secondary && w->bank == BANK_SA) for (uint32_t i = 0; i < a->steps->count; ++i) { /* arranging copies keep the whole uniform */
        const Step *x = a->steps->items+i;
        int arranges = 0;
        for (uint32_t k = 0; x->web && x->web->settled && k < a->steps->count; ++k) {
            const Web *y = a->steps->items[k].web;
            arranges |= y && (y == x->web || (y->choice && y->choice == x->web->choice)) && a->steps->items[k].in[0].web == w;
        }
        if (arranges) for (unsigned l = 0; l < 4; ++l) if (s.read>>l & 1 && s.dies[l] < x->time+1) s.dies[l] = x->time+1;
    }
    for (unsigned l = 1; l < 4 && w->raw > 1; ++l) if (s.dies[l] > s.dies[0]) s.dies[0] = s.dies[1] = s.dies[l]; /* four lanes lie in one register */
    if (a->secondary && w->bank == BANK_SA && !w->literal && !w->half) for (uint32_t i = 0; i < a->steps->count; ++i) { /* nor is a uniform whose sign changes in a copy */
        const Step *x = a->steps->items+i;
        if (x->web && x->web->term && x->web->term->kind == TERM_JOIN && x->web->term->secondary && x->term != x->web->term && !x->term->target) continue; /* a lane among others that lie there */
        if (!x->term || x->term->kind != TERM_ONE || x->term->half || x->op != MOP_MUL || x->term->aligned || (x->term->target && x->term->target->secondary && x->term->target->width == 2)) continue;
        int kept = !x->in[0].absolute && !x->in[1].absolute;
        for (uint32_t k = 0; k < x->term->users.count && !kept; ++k) { /* unless a selection compares its size */
            const Term *y = x->term->users.items[k];
            kept = y->kind == TERM_TEST || (y->kind == TERM_ONE && y->secondary && y->taken) || (term_is_choice(y) && (y->in[1].of == x->term || y->in[2].of == x->term));
        }
        if (!kept) continue;
        for (unsigned k = 0; k < 2; ++k) if (x->in[k].used && x->in[k].web == w && (x->in[k].negative || x->in[k].absolute))
            for (unsigned l = 0; l < 4; ++l) if (read_mask(x->in+k)>>l & 1) s.dies[l] = NEVER;
    }
    if (a->secondary && (w->sampler || (w->literal && w->half && a->p->cg->fragment && is_literal_copied(a,w)))) for (unsigned l = 0; l < 4; ++l) if (s.read>>l & 1) s.dies[l] = NEVER;
    if (a->secondary && w->half) for (uint32_t i = 0; i < a->steps->count; ++i) { /* halves are not made floats in the same register */
        const Step *x = a->steps->items+i;
        if (x->op != MOP_PACK || !x->web || x->web->half) continue;
        for (unsigned l = 0; l < 4; ++l) if (lanes_read(x->in,w)>>l & 1 && s.dies[l] < i+1) s.dies[l] = i+1;
    }
    if (a->secondary) for (uint32_t i = 0; i < a->p->main.count; ++i) for (unsigned k = 0; k < 3; ++k) {
        const Read *r = a->p->main.items[i].in+k;
        for (unsigned l = 0; l < 4; ++l) if (lanes_read(r,w)>>l & 1) s.dies[l] = NEVER;
    }
    if (!a->secondary) leave_blocks(a,w,&s);
    if (!a->secondary) leave_replaced(a,w,&s);
    if (!a->secondary && is_from_start(w)) for (uint32_t i = 0; i < a->steps->count && !s.early; ++i) if (a->steps->items[i].op == MOP_BRANCH) s.early = a->steps->items[i].time;
    return s;
}
/* The lane in half c of word k. */
static unsigned cell(const Web *w, unsigned k, unsigned c) { return w->half ? 2*k+c : k; }
static unsigned word_read(const Web *w, const Span *s, unsigned k) { return w->half ? s->read>>(2*k) & 3 : s->read>>k & 1; }

/* Halves of a value that no instruction reads or writes together lie apart. The results of a function
 * do so only between its operands in unified registers and other operations. */
static int crosses(unsigned mask) { return (mask & 3) && (mask & 12); }
static int is_separable(const Assign *a, Web *w) {
    int mapped = 0;
    if (w->words <= 2 || (w->term && w->term->spread)) return 0;
    for (uint32_t i = 0; i < a->steps->count; ++i) if (a->steps->items[i].web == w && is_function(a->steps->items[i].op)) {
        mapped = 1;
        if (is_inside(a->steps->items[i].in[0].web)) return 0;
    }
    for (unsigned n = 0; n < 2; ++n) {
        const Steps *s = n ? &a->p->main : a->steps;
        if (n && !a->secondary) break;
        for (uint32_t i = 0; i < s->count; ++i) {
            const Step *x = s->items+i;
            if (x->web == w && crosses(x->mask)) return 0;
            for (unsigned k = 0; k < 3; ++k) if (x->in[k].used && x->in[k].web == w) {
                if (mapped && is_function(x->op)) w->chained = 1;
                if (w->chained || crosses(read_mask(x->in+k))) return 0;
            }
        }
    }
    for (uint32_t i = 0; i < a->steps->count && !a->p->cg->fragment && !a->secondary && w->words == 4; ++i) { /* a whole uniform in the last lane */
        const Step *x = a->steps->items+i;
        if (x->web == w && w->term && w->term->beside_last) break;
        if (x->web == w && x->op == MOP_MOVE && x->mask == 8 && x->in[0].web && x->in[0].web->bank == BANK_SA && !x->in[0].web->literal && x->in[0].web->term && x->in[0].web->term->width == 1) return 0;
    }
    for (uint32_t i = 0; i < a->steps->count && !a->p->cg->fragment && w->words == 4; ++i) if (a->steps->items[i].web == w) { /* the rows of a product with a matrix lie together */
        if (a->steps->items[i].op != MOP_DOT) return 1;
        if (i+1 == a->steps->count || a->steps->items[i+1].web != w) return 0;
    }
    return 1;
}

typedef struct { uint32_t born, dies, from, to; } Life; /* see Span */
typedef struct { Life life[2][24]; unsigned count[2]; int taken; } Word; /* of its two halves. A row takes it for the whole program */
typedef struct {
    Assign *a;
    Word *file[3];      /* the registers of the inputs or uniforms, those of the outputs before they are written, and temporaries */
    unsigned bank, words, outputs;
} Registers;

static int lives_meet(const Life *a, const Life *b) {
    for (unsigned i = 0; i < 1u+(a->to != 0); ++i) for (unsigned k = 0; k < 1u+(b->to != 0); ++k) {
        uint32_t x = i ? a->to : a->born, end = i || !a->to ? a->dies : a->from, y = k ? b->to : b->born, last = k || !b->to ? b->dies : b->from;
        if (end > y && last > x) return 1;
    }
    return 0;
}
static int is_word_free(const Word *x, const Web *w, const Span *s, unsigned k, int there) {
    if (x->taken) return 0;
    for (unsigned c = 0; c < 2; ++c) {
        unsigned l = cell(w,k,c);
        if (s->born[l] == NEVER) continue;
        if (x->count[c] == COUNT(x->life[c])) return 0;
        const Life life = {s->born[l],s->dies[l],s->from[l],s->to[l]};
        const Life early = {0,s->early,0,0};
        for (unsigned i = 0; i < x->count[c]; ++i) if ((lives_meet(x->life[c]+i,&life) || (s->early && x->life[c][i].born && lives_meet(x->life[c]+i,&early))) && !(there && !x->life[c][i].born)) return 0;
    }
    return 1;
}
/* Whether lane k of w is a copy of the uniform in this register. */
static int is_there(const Assign *a, const Web *w, unsigned k, unsigned at) {
    const Step *copy = NULL;
    int spread = w->term && w->term->spread, pair = w->words > 1 && !spread && (w->settled == 2 || (w->term && w->term->kind == TERM_JOIN));
    if (!a->secondary || w->half || (w->words != 1 && !spread && !pair)) return 0;
    for (uint32_t i = 0; i < a->steps->count && !(spread && copy); ++i) if (a->steps->items[i].web == w && (!pair || a->steps->items[i].mask>>k & 1)) { if (copy) return 0; copy = a->steps->items+i; }
    if (spread && !(copy->mask>>k & 1)) return 0;
    if (!copy || (copy->op != MOP_MOVE && !(pair && copy->op == MOP_OR)) || copy->dual) return 0;
    const Read *r = copy->in;
    return r->web && r->web->bank == BANK_SA && !r->web->half && !r->web->placed && !r->negative && !r->absolute && r->lane[k] <= LANE_W && (unsigned)r->web->index+r->lane[k] == at;
}
static void occupy_half(Word *x, unsigned c, uint32_t born, uint32_t dies) { if (x->count[c] < COUNT(x->life[c])) x->life[c][x->count[c]++] = (Life){born,dies,0,0}; }
static void occupy_span(Word *x, unsigned c, uint32_t born, const Span *s, unsigned l) {
    if (s->early) occupy_half(x,c,0,s->early);
    if (x->count[c] < COUNT(x->life[c])) x->life[c][x->count[c]++] = (Life){born,s->dies[l],s->from[l],s->to[l]};
}

/* Nothing but the copy reads other lanes of a pair of the uniform than those that keep their place. */
static int keeps_pair(const Assign *a, const Step *copy, unsigned first, unsigned pair) {
    const Web *of = copy->in[0].web;
    unsigned at = of->index+pair, kept = 0;
    for (unsigned l = 0; l < 2; ++l) kept |= (unsigned)(copy->mask>>(first+l) & 1 && copy->in[0].lane[first+l] == pair+l)<<(pair+l);
    if (!kept || pair+1u >= of->words+(of->words & 1u)) return 0;
    for (unsigned n = 0; n < 2; ++n) {
        const Steps *s = n ? &a->p->main : a->steps;
        for (uint32_t i = 0; i < s->count; ++i) for (unsigned k = 0; k < 3; ++k) {
            const Step *x = s->items+i;
            if (!x->in[k].used || x->in[k].web != of || x == copy) continue;
            if (read_mask(x->in+k) & 3u<<pair & ~kept) return 0;
        }
    }
    for (uint32_t i = 0; i < a->p->webs.count; ++i) {
        const Web *y = a->p->webs.items[i];
        if (y == of) continue;
        if (!y->placed) { /* another uniform in the pair that is still read */
            if (y->bank != of->bank || y->half) continue;
            Span s = lane_span(a,y);
            for (unsigned l = 0; l < y->words && l < 4; ++l) if (y->index+l >= at && y->index+l < at+2 && s.read>>l & 1 && s.dies[l] > copy->time) return 0;
            for (uint32_t k = 0; k < a->p->main.count; ++k) for (unsigned m = 0; m < 3; ++m) {
                const Read *r = a->p->main.items[k].in+m;
                for (unsigned l = 0; l < 4; ++l) if (lanes_read(r,y)>>l & 1 && y->index+l >= at && y->index+l < at+2) return 0;
            }
            continue;
        }
        if (y->bank == of->bank && at < y->index+(y->parted ? 2u : y->words) && y->index < at+2) return 0;
        if (y->parted && y->upper_bank == of->bank && at < y->upper+y->words-2u && y->upper < at+2) return 0;
    }
    return 1;
}
/* A pair of uniform lanes stays in a register of the uniform when one lane has its place there already. */
static int stays(const Assign *a, const Web *w, unsigned first, unsigned count) {
    const Step *copy = NULL;
    for (uint32_t i = 0; i < a->steps->count; ++i) if (a->steps->items[i].web == w && a->steps->items[i].mask>>first & 1) copy = a->steps->items+i;
    if (!copy || !copy->in[0].web || copy->in[0].web == w || copy->in[0].web->parted || count < 2) return -1;
    for (unsigned pair = 0; pair < 4; pair += 2) if (keeps_pair(a,copy,first,pair)) return copy->in[0].web->index+(int)pair;
    return -1;
}

/* The first registers of a uniform whose lower pair a selection reads. */
static int pair_home(const Assign *a, const Web *w) {
    for (uint32_t i = 0; i < a->steps->count; ++i) if (a->steps->items[i].web == w && a->steps->items[i].mask & 1) return a->steps->items[i].in[0].web->index;
    return -1;
}
/* Lanes from first on take the lowest free registers. */
/* Whether the copy into the lower half of a vector reads the registers at, where its upper half would lie. */
static int reads_upper(const Assign *a, const Web *w, unsigned at) {
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *s = a->steps->items+i;
        const Read *r = s->in;
        if (s->web != w) continue;
        return s->op == MOP_MOVE && r->used && r->web && r->web->bank == BANK_SA && (unsigned)r->web->index+r->lane[0] >= at && (unsigned)r->web->index+r->lane[0] < at+2;
    }
    return 0;
}
/* The copy of a uniform for a sum of halves takes the register that the sum writes. */
static int near_reader(const Registers *r, const Web *w, const Span *s, unsigned *file) {
    const Assign *a = r->a;
    if (a->secondary || !a->p->cg->fragment || !w->half || !w->term || w->term->kind != TERM_COPY || !w->term->direct) return -1;
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *x = a->steps->items+i;
        const Web *y = x->web;
        if (x->op != MOP_MAD || !x->in[0].used || x->in[0].web != w) continue;
        if (!y || !y->half || !(y->placed || y->result)) return -1;
        *file = y->bank == BANK_TEMP ? 2 : y->bank == BANK_OUTPUT ? 1 : 0;
        for (unsigned k = 0; k < w->words; ++k) if (!is_word_free(r->file[*file]+y->index+k,w,s,k,0)) return -1;
        return y->index;
    }
    return -1;
}
/* The registers in which a row of uniforms lies already. */
static int home_of(const Assign *a, const Web *w) {
    const Step *copy = NULL;
    if (!a->secondary || w->words != 4) return -1;
    for (uint32_t i = 0; i < a->steps->count && !copy; ++i) if (a->steps->items[i].web == w && a->steps->items[i].mask & 1) copy = a->steps->items+i;
    if (!copy || !copy->in[0].web || copy->in[0].lane[0] != LANE_X || copy->in[0].web->index & 1) return -1;
    unsigned at = copy->in[0].web->index+copy->in[0].lane[0];
    for (unsigned k = 0; k < 4; ++k) if (!is_there(a,w,k,at+k)) return -1;
    return (int)at;
}
/* A multiply-add reads a factor from an output register only beside another one that lies in a varying, temporary or internal register. */
static int fits_output(const Assign *a, const Web *w) {
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *x = a->steps->items+i;
        for (unsigned k = 0; k < 2 && x->op == MOP_MAD; ++k) if (x->in[k].used && x->in[k].web == w) {
            const Web *y = x->in[!k].web;
            if (!y || y == w || y->bank == BANK_SA || y->bank == BANK_OUTPUT) return 0;
        }
    }
    return 1;
}
/* The register pair of an attribute where one lane of a pair lies already and the other one is free, or -1. */
static int home_of_pair(const Registers *r, const Web *w, const Span *s, unsigned first) {
    const Assign *a = r->a;
    if (a->secondary || a->p->cg->fragment || w->half || !w->term || w->term->kind != TERM_JOIN) return -1;
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *x = a->steps->items+i;
        const Read *q = x->in;
        if (x->web != w || (x->op != MOP_MOVE && x->op != MOP_OR) || !q->web || q->web->bank != BANK_PA || q->web->placed || q->web->half || q->negative || q->absolute) continue;
        for (unsigned l = 0; l < 2; ++l) if (x->mask>>(first+l) & 1 && q->lane[first+l] <= LANE_W) {
            unsigned at = q->web->index+q->lane[first+l];
            if ((at & 1) != l || (x->mask>>(first+(l^1)) & 1)) continue;
            at &= ~1u;
            for (uint32_t k = 0; k < a->steps->count; ++k) if (a->steps->items[k].web == w && a->steps->items[k].mask>>(first+(l^1)) & 1 && a->steps->items[k].in[0].web && a->steps->items[k].in[0].web->literal) return -1; /* a constant does not change the attribute */
            if (at+2 <= r->words && is_word_free(r->file[0]+at+(l^1),w,s,first+(l^1),0)) return (int)at;
        }
    }
    return -1;
}
/* The registers of an attribute whose last lane is that of w already when the first one is free, or -1. */
static int home_of_last(const Registers *r, const Web *w, const Span *s) {
    const Assign *a = r->a;
    if (a->secondary || a->p->cg->fragment || w->half || w->words != 4 || !w->term || w->term->kind != TERM_JOIN || w->term->live != 9) return -1;
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *x = a->steps->items+i;
        const Read *q = x->in;
        if (x->web != w || x->mask != 8 || !q->web || q->web->bank != BANK_PA || q->web->placed || q->web->half || q->negative || q->absolute || q->lane[3] != LANE_W || q->web->index & 1) continue;
        if (is_word_free(r->file[0]+q->web->index,w,s,0,0)) return q->web->index;
    }
    return -1;
}
/* A number of the secondary program is computed in the lane in which the main program reads it: whether that is the second one of a register pair. */
static int feeds_second_lanes(const Assign *a, const Web *w) {
    unsigned copies = 0;
    if (!a->secondary || a->p->cg->fragment || w->half || w->words != 1 || w->flag || !w->term || w->term->width != 1 ) return 0;
    for (uint32_t i = 0; i < a->steps->count; ++i) for (unsigned k = 0; k < 3; ++k) if (a->steps->items[i].in[k].used && a->steps->items[i].in[k].web == w) return 0;
    for (uint32_t i = 0; i < a->p->main.count; ++i) for (unsigned k = 0; k < 3; ++k) {
        const Step *x = a->p->main.items+i;
        if (!x->in[k].used || x->in[k].web != w) continue;
        int lane = x->mask == 1 ? 0 : x->mask == 2 ? 1 : x->mask == 4 ? 2 : x->mask == 8 ? 3 : -1;
        if (lane < 0 || !x->web || is_function(x->op) || x->op == MOP_DOT || x->op == MOP_OR || (x->op == MOP_MAD && k == 2) || (x->web->term && x->web->term->abreast) || !(((x->web->bank == BANK_OUTPUT ? x->web->index : 0)+lane) & 1)) return 0;
        ++copies;
    }
    return copies > 0;
}
static void place_lanes(Registers *r, Web *w, unsigned first, unsigned count) {
    Assign *a = r->a;
    Span s = lane_span(a,w);
    unsigned file = 0;
    int near = first ? -1 : near_reader(r,w,&s,&file);
    int there = w->settled == 1 ? stays(a,w,first,count) : w->settled && !first ? pair_home(a,w) : -1;
    if (near < 0 && !first && count == 4) near = home_of(a,w);
    int home = count == 2 ? home_of_pair(r,w,&s,first) : count == 4 ? home_of_last(r,w,&s) : -1;
    int loose = count == 1 && !w->even && !w->parted; /* results of the scalar unit lie in any word */
    for (uint32_t i = 0; i < a->steps->count && loose; ++i) {
        const Step *x = a->steps->items+i;
        if (x->web == w && w->half) loose = x->op == MOP_DOT || is_function(x->op);
        else if (x->web == w && !a->p->cg->fragment && !a->secondary) loose = x->op == MOP_DOT || x->dual || (i && x[-1].dual);
        else if (x->web == w) loose = w->flag || is_function(x->op) || (x->op == MOP_DOT && !a->p->cg->fragment) || ((x->dual || (i && x[-1].dual)) && (x->op == MOP_MUL || x->op == MOP_ADD || x->op == MOP_MAD || x->op == MOP_DOT));
    }
    for (uint32_t i = 0; i < a->steps->count && loose && !a->p->cg->fragment && !a->secondary; ++i) loose = !(a->steps->items[i].in[0].used && a->steps->items[i].in[0].web == w && (a->steps->items[i].op == MOP_OR || a->steps->items[i].kept)); /* it is copied to the same lane of an output */
    if (there >= 0) {
        for (unsigned k = 0; k < count; ++k) for (unsigned c = 0; c < 2; ++c) if (s.born[first+k] != NEVER) occupy_half(r->file[0]+there+k,c,s.born[first+k],NEVER);
        if (first) { w->upper = (uint16_t)there; w->upper_bank = (uint8_t)r->bank; }
        else { w->index = (uint16_t)there; w->bank = (uint8_t)r->bank; }
        w->placed = 1;
        if (a->secondary && there+count > a->p->secondary_used) a->p->secondary_used = (unsigned)there+count;
        return;
    }
    int fetched = 0;
    for (uint32_t i = 0; i < a->steps->count; ++i) fetched |= a->steps->items[i].op == MOP_SAMPLE && a->steps->items[i].web == w;
    for (unsigned f = file; f < 3; ++f) {
        if (f == 1 && fetched) continue; /* a lookup does not write output registers */
        if (f == 1 && !a->secondary && !a->p->cg->fragment && !fits_output(a,w)) continue;
        unsigned limit = f == 1 ? r->outputs : f || a->secondary ? MAX_WORDS : r->words;
        for (unsigned at = home >= 0 && !f ? (unsigned)home : near > 0 && f == file ? (unsigned)near : (w->term && w->term->added && !(w->term->added & 1)) || (count == 1 && !f && feeds_second_lanes(a,w)); at+count <= limit; at += loose ? 1 : 2) {
            int good = 1;
            for (unsigned k = 0; k < count && good; ++k) good = is_word_free(r->file[f]+at+k,w,&s,first+k,!f && is_there(a,w,first+k,at+k)) || (home >= 0 && !f && at == (unsigned)home);
            if (good && !f && a->secondary && count == 4 && !w->half && a->p->cg->fragment) good = (w->term && w->term->kind == TERM_JOIN && !w->last) || !reads_upper(a,w,at+2);
            const Span behind = w->tail ? lane_span(a,w->tail) : s;
            for (unsigned k = 0; k < 2 && good && w->tail; ++k) good = is_word_free(r->file[f]+at+4+k,w->tail,&behind,k,0);
            if (!good) continue;
            for (unsigned k = 0; k < 2 && w->tail; ++k) for (unsigned c = 0; c < 2; ++c) {
                unsigned l = cell(w->tail,k,c);
                if (behind.born[l] != NEVER) occupy_span(r->file[f]+at+4+k,c,behind.born[l],&behind,l);
            }
            for (unsigned k = 0; k < count; ++k) for (unsigned c = 0; c < 2; ++c) {
                unsigned l = cell(w,first+k,c);
                if (s.born[l] != NEVER) occupy_span(r->file[f]+at+k,c,s.born[l],&s,l);
            }
            unsigned bank = f == 2 ? BANK_TEMP : f ? BANK_OUTPUT : r->bank;
            if (first) { w->upper = (uint16_t)at; w->upper_bank = (uint8_t)bank; }
            else { w->index = (uint16_t)at; w->bank = (uint8_t)bank; }
            w->placed = 1;
            if (w->tail) {
                w->tail->index = (uint16_t)(at+4);
                w->tail->bank = (uint8_t)bank;
                w->tail->placed = 1;
            }
            if (f == 2 && at+count+(w->tail ? 2u : 0u) > a->p->temporaries) a->p->temporaries = at+count+(w->tail ? 2u : 0u);
            if (a->secondary && at+count > a->p->secondary_used) a->p->secondary_used = at+count;
            return;
        }
    }
    cg_fail(a->cg,NULL,"the program needs too many registers");
}

/* Whether the last lane of w is read behind a step. */
static int needs_alpha(const Assign *a, const Web *w, uint32_t behind) {
    for (uint32_t i = behind+1; i < a->steps->count; ++i) for (unsigned k = 0; k < 3; ++k) {
        const Read *r = a->steps->items[i].in+k;
        if (r->used && r->web == w && read_mask(r) & 8) return 1;
    }
    return 0;
}
static uint32_t first_write(const Assign *a, const Web *w, unsigned lanes) {
    for (uint32_t i = 0; i < a->steps->count; ++i) if (a->steps->items[i].web == w && a->steps->items[i].mask & lanes) return i;
    return NEVER;
}
/* When the lookups behind the next branch read the coordinate w that stands in front of it with its derivatives, or NEVER. */
static uint32_t hoisted_use(const Assign *a, const Web *w) {
    uint32_t i = first_write(a,w,15), use = NEVER;
    int branches = 0;
    if (i == NEVER || a->steps->items[i].op == MOP_SAMPLE) return NEVER;
    for (; i < a->steps->count; ++i) {
        const Step *x = a->steps->items+i;
        branches |= x->op == MOP_BRANCH;
        for (unsigned k = 0; k < 3; ++k) if (x->in[k].used && x->in[k].web == w) {
            if (!branches || !(x->op == MOP_DDX || x->op == MOP_DDY || (x->op == MOP_SAMPLE && x->detail == TEXTURE_GRADIENT))) return NEVER;
            if (use == NEVER) use = i;
        }
    }
    return use;
}
/* A coordinate that has other readers too. */
static int is_coordinate(const Assign *a, const Web *w) {
    unsigned samples = 0, readers = 0;
    for (uint32_t i = 0; i < a->steps->count; ++i) for (unsigned k = 0; k < 3; ++k) {
        const Step *x = a->steps->items+i;
        int slopes = x->op == MOP_SAMPLE && x->detail == TEXTURE_GRADIENT;
        if (!x->in[k].used || x->in[k].web != w || (x->op != MOP_SAMPLE && x->sync) || (slopes && !k)) continue; /* its derivatives and the lookups with them do not count */
        ++readers;
        samples += x->op == MOP_SAMPLE && !k == !slopes;
    }
    return samples && readers > 1;
}
/* A lane of a texel in the register of the color is read before another value takes its place. */
static void check_color(const Assign *a, const Web *color) {
    unsigned gone = 0;
    if (color->term && !term_is_leaf(color->term) && color->term->kind != TERM_SAMPLE) return; /* it only holds the color */
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *x = a->steps->items+i;
        for (unsigned k = 0; k < 3; ++k) if (x->in[k].used && x->in[k].web == color && read_mask(x->in+k) & gone) cg_fail(a->cg,NULL,"a texel is overwritten before it is read");
        if (x->web == color && x->op != MOP_SAMPLE && !x->when) gone |= x->mask;
    }
}
/* The upper halves come first and the values in one piece next, both from the last definition on. The lower halves follow in order, the operands of functions come last. */
/* The lanes of one vector of function results lie next to each other. */
static void place_row(Registers *r, Web **list, uint32_t count) {
    Assign *a = r->a;
    Web *row[4];
    Span span[4];
    unsigned n = 0;
    for (uint32_t i = 0; i < count; ++i) if (list[i]->whole == list[0]->whole && !list[i]->placed && n < 4) {
        span[n] = lane_span(a,list[i]);
        row[n++] = list[i];
    }
    for (unsigned f = 0; f < 3; ++f) {
        unsigned limit = f == 1 ? r->outputs : f ? MAX_WORDS : r->words;
        for (unsigned at = 0; at+n <= limit; at += 2) {
            unsigned k = 0;
            while (k < n && is_word_free(r->file[f]+at+k,row[k],span+k,0,0)) ++k;
            if (k < n) continue;
            for (k = 0; k < n; ++k) {
                for (unsigned c = 0; c < 2; ++c) occupy_span(r->file[f]+at+k,c,span[k].born[0],span+k,0);
                row[k]->index = (uint16_t)(at+k);
                row[k]->bank = f == 2 ? BANK_TEMP : f ? BANK_OUTPUT : (uint8_t)r->bank;
                row[k]->placed = 1;
            }
            if (f == 2 && at+n > a->p->temporaries) a->p->temporaries = at+n;
            return;
        }
    }
    cg_fail(a->cg,NULL,"the program needs too many registers");
}
/* Both lanes that are computed from halves of a texel take its registers when nothing else reads those halves. */
static void place_pair(Registers *r, Web *w) {
    const Assign *a = r->a;
    const Step *x = NULL;
    if (!w->term || !w->term->paired || !w->half || w->words != 1) return;
    for (uint32_t i = 0; i < a->steps->count; ++i) if (a->steps->items[i].web == w) { if (x) return; x = a->steps->items+i; }
    for (unsigned k = 0; x && k < 3; ++k) {
        const Read *q = x->in+k;
        unsigned reads = 0;
        if (!q->used || !q->web || q->web->bank != r->bank || !q->web->half || !q->web->term || !(q->web->term->kind == TERM_SAMPLE || q->web->term->kind == TERM_QUERY)) continue;
        for (uint32_t i = 0; i < a->steps->count; ++i) for (unsigned m = 0; m < 3; ++m) {
            const Read *y = a->steps->items[i].in+m;
            reads += y->used && y->web == q->web && read_mask(y) & read_mask(q);
        }
        Span s = lane_span(a,w);
        for (unsigned at = 0; at < q->web->index; at += 2) if (is_word_free(r->file[0]+at,w,&s,0,0)) return; /* the lowest register comes first */
        if (reads != 1 || !is_word_free(r->file[0]+q->web->index,w,&s,0,0)) continue;
        for (unsigned c = 0; c < 2; ++c) if (s.born[c] != NEVER) occupy_half(r->file[0]+q->web->index,c,s.born[c],s.dies[c]);
        w->index = q->web->index;
        w->bank = (uint8_t)r->bank;
        w->placed = 1;
        w->chained = 2;
        return;
    }
}
/* Whether the main program reads w, or a copy of it that is made for the main program. */
static int is_lasting(const Assign *a, const Web *w) {
    Span s = lane_span(a,w);
    for (uint32_t i = 0; i < a->steps->count; ++i) for (unsigned k = 0; k < 3; ++k) {
        const Step *x = a->steps->items+i;
        if (x->in[k].used && x->in[k].web == w && x->term && x->term->aside == 2) return 1;
    }
    for (unsigned l = 0; l < 4; ++l) if (s.born[l] != NEVER && s.dies[l] == NEVER) return 1;
    return 0;
}
/* A computed value of which a block replaces lanes by those of a texel. */
static int takes_texel_lane(const Web *w) {
    const Term *t = w->term;
    if (!t || t->kind != TERM_GUARD || !t->jump || t->leave || t->in[1].of->kind == TERM_COPY || t->in[2].of->kind != TERM_COPY || t->in[2].of->width != 1) return 0;
    const Term *x = t->in[2].of->in[0].of;
    return (x->texel ? x->texel : x)->kind == TERM_SAMPLE;
}
/* Whether the step computes one lane from a varying that nothing else reads: the number takes the place of that. */
static int takes_input(const Assign *a, const Step *x) {
    const Web *w = x->web;
    if (!w || w->bank != BANK_NONE || !w->listed || w->words != 1 || w->half || w->flag || w->parted || w->chained || x->op == MOP_SAMPLE || x->op == MOP_MOVE || x->when) return 0;
    for (unsigned k = 0; k < 3; ++k) {
        const Web *of = x->in[k].web;
        if (!x->in[k].used || !of || of->bank != BANK_PA || of->listed || of->half || of->result || !of->term || of->term->kind != TERM_INPUT) continue;
        for (unsigned l = 0; l < 4; ++l) {
            unsigned reads = 0;
            if (!(lanes_read(x->in+k,of)>>l & 1)) continue;
            for (uint32_t i = 0; i < a->steps->count; ++i) for (unsigned m = 0; m < 3; ++m) reads += lanes_read(a->steps->items[i].in+m,of)>>l & 1;
            if (reads == 1) return 1;
        }
    }
    return 0;
}
/* The last lane of a color that is converted right behind a discard takes what the other values leave. */
static int is_early_alpha(const Web *w) {
    const Term *t = w->term;
    return w->half && !w->chained && t && t->kind == TERM_COPY && t->base == BASE_HALF && t->width == 1 && t->in[0].of->base == BASE_FLOAT && t->users.count == 1 && t->users.items[0]->kind == TERM_COPY && t->users.items[0]->color;
}
static uint32_t last_write(const Assign *a, const Web *w) {
    uint32_t last = 0;
    for (uint32_t i = 0; i < a->steps->count; ++i) if (a->steps->items[i].web == w) last = i;
    return last;
}
/* How many other values lie in unified registers while all lanes of w are needed. */
static unsigned crowd(const Assign *a, const Web *w, const Web *other) {
    Span s = lane_span(a,w);
    uint32_t from = NEVER, to = NEVER;
    unsigned n = 0;
    for (unsigned l = 0; l < w->words; ++l) {
        uint32_t end = s.dies[l] ? s.dies[l] : 0;
        if (s.born[l] < from) from = s.born[l];
        if (end < to) to = end;
    }
    for (uint32_t i = 0; i < a->p->webs.count; ++i) {
        const Web *y = a->p->webs.items[i];
        if (y == w || y == other || !y->used || y->result || is_inside(y) || y->bank == BANK_SA || y->bank == BANK_OUTPUT) continue;
        uint32_t born = y->born == NEVER ? 0 : y->born; /* a variable is there from the start */
        int turned = 0; /* one that the coordinate of a lookup replaces */
        for (uint32_t k = 0; k < a->steps->count && y->born == NEVER; ++k) {
            const Web *z = a->steps->items[k].op == MOP_SAMPLE && a->steps->items[k].in[0].used ? a->steps->items[k].in[0].web : NULL;
            turned = turned || (z && z != y && z->born == y->dies);
        }
        n += !turned && born < to && from < y->dies;
    }
    return n;
}
/* Whether the vector y gets its registers before the texel w that is read behind it. */
/* The number whose square the step i computes, when both are kept over a lookup: it has its register first. */
static Web *kept_square(const Assign *a, uint32_t i) {
    const Step *s = a->steps->items+i;
    Web *x = s->in[0].web, *w = s->web;
    if (s->op != MOP_MUL || w->words != 1 || !x || x == w || s->in[1].web != x || x->words != 1 || x->bank != BANK_NONE || !x->listed || x->placed || x->chained || x->parted) return NULL;
    for (uint32_t k = i+1; k < a->steps->count; ++k) if (a->steps->items[k].op == MOP_SAMPLE) {
        uint32_t time = a->steps->items[k].time;
        return x->dies > time && w->dies > time ? x : NULL;
    }
    return NULL;
}
/* Two numbers that are clamped together. */
static int holds_clamps(const Web *w) {
    const Term *t = w->term;
    if (w->words != 2 || !t || t->width != 2) return 0;
    if (t->kind == TERM_JOIN && t->users.count == 1) t = t->users.items[0];
    return (t->kind == TERM_MIN || t->kind == TERM_MAX) && t->width == 2 && (t->paired == 1 || t->paired == 2);
}
static int goes_ahead(const Assign *a, const Web *y, const Web *w) { return crowd(a,w,y) > crowd(a,y,w); }
/* Whether the operation a multiplies an attribute by one of the two numbers in t. */
static int scales_attribute(const Term *a, const Term *t) {
    int attribute = 0, number = 0;
    for (unsigned k = 0; k < a->count; ++k) {
        attribute = attribute || a->in[k].of->kind == TERM_INPUT;
        number = number || a->in[k].of == t;
    }
    return attribute && number;
}
/* Whether w is a pair that waits for the copies to an output at an odd register, or has two lanes of such an output. */
static int lies_between(const Assign *a, const Web *w) {
    if (w->words != 2 || !w->term) return w->words == 2;
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *s = a->steps->items+i;
        if (s->web == w) return (s->op == MOP_MOVE || s->op == MOP_PACK) && s->mask == 3 && s->in[0].web && s->in[0].web->bank == BANK_OUTPUT && (s->in[0].web->index+s->in[0].lane[0]) & 1;
    }
    return 0;
}
static void place_webs(Registers *r) {
    Assign *a = r->a;
    unsigned bank = r->bank;
    LIST(Web *) list = {0};
    Web *color = NULL;
    for (unsigned k = 0; k < a->p->indexed_words && !a->secondary; ++k) r->file[2][k].taken = 1; /* rows of indexed elements */
    for (uint32_t i = 0; i < a->p->webs.count; ++i) {
        Web *w = a->p->webs.items[i];
        if (w->bank == BANK_OUTPUT && !a->secondary) {
            Span s = lane_span(a,w);
            for (unsigned l = 0; l < w->words; ++l) {
                int there = 0;
                for (unsigned c = 0; c < 2 && w->index+l < MAX_WORDS; ++c) {
                    unsigned k = cell(w,l,c);
                    if (s.born[k] != NEVER) occupy_half(r->file[1]+w->index+l,c,s.born[k],NEVER);
                    else if (s.dies[k]) occupy_half(r->file[1]+w->index+l,c,0,s.dies[k]); /* what was in the target before is there from the start */
                    there |= s.born[k] != NEVER;
                }
                if (there && w->index+l+1 > r->outputs) r->outputs = w->index+l+1;
            }
        }
        if (w->bank != bank || w->twin[0]) continue;
        if (a->secondary && w->settled == 3) { /* a row has its registers from the beginning */
            for (int l = 0; l < w->words; ++l) r->file[0][web_origin(w,(unsigned)l)+l].taken = 1;
            continue;
        }
        Span s = lane_span(a,w);
        if (w->result && w != a->p->color) { color = w; continue; }
        if (w->result && w->half) { /* a lane that is read before it is written is free in between */
            for (unsigned l = 0; l < 4; ++l) {
                uint32_t end = 0;
                for (uint32_t k = 0; k < a->steps->count; ++k) for (unsigned m = 0; m < 3; ++m) {
                    const Read *q = a->steps->items[k].in+m;
                    if (q->used && q->web == w && read_mask(q)>>l & 1 && a->steps->items[k].time > end) end = a->steps->items[k].time;
                }
                if (end > s.born[l]) cg_fail(a->cg,NULL,"a texel is overwritten before it is read");
                if (w->held>>l & 1) s.born[l] = 0;
                else if (end) occupy_half(r->file[0]+w->index+l/2,l & 1,0,end < s.born[l] ? end : s.born[l]);
                if (s.born[l] != NEVER) occupy_half(r->file[0]+w->index+l/2,l & 1,s.born[l],NEVER);
            }
            continue;
        }
        for (unsigned l = 0; l < w->words; ++l) {
            Word *x = r->file[0]+w->index+l;
            if (w->index+l >= MAX_WORDS) continue;
            if (w->over && !(w->covered>>l & 1)) { /* what lay there has been read */
                for (uint32_t k = 0; k < a->p->webs.count; ++k) {
                    const Web *y = a->p->webs.items[k];
                    unsigned at = w->index+l-y->index;
                    if (y == w || y->bank != bank || w->index+l < y->index || at >= y->words || y->half) continue;
                    const Span other = lane_span(a,y);
                    if (other.dies[at] > s.born[l]) cg_fail(a->cg,NULL,"a varying is overwritten before it is read");
                }
                for (unsigned c = 0; c < 2 && s.dies[l]; ++c) occupy_half(x,c,s.born[l],s.dies[l]);
                continue;
            }
            if (word_read(w,&s,l) && w->index+l+1 > r->words) r->words = w->index+l+1;
            for (unsigned c = 0; c < 2; ++c) {
                unsigned k = cell(w,l,c);
                uint32_t born = w->half && !a->secondary && !(w->held>>k & 1) ? s.born[k] : NEVER, end = 0;
                if (!s.dies[k]) continue;
                if (born == NEVER) { occupy_span(x,c,0,&s,k); continue; }
                for (uint32_t n = 0; n < a->steps->count; ++n) for (unsigned m = 0; m < 3; ++m) { /* a lane that is read before it is written is free in between */
                    const Read *q = a->steps->items[n].in+m;
                    if (q->used && q->web == w && read_mask(q)>>k & 1 && a->steps->items[n].time <= born && a->steps->items[n].time > end) end = a->steps->items[n].time;
                }
                if (end) occupy_half(x,c,0,end);
                occupy_half(x,c,born,s.dies[k]);
            }
        }
    }
    for (unsigned k = 0; a->secondary && k < a->p->reserved_words; ++k) for (unsigned c = 0; c < 2; ++c) occupy_half(r->file[0]+a->p->uniform_words+k,c,0,NEVER);
    if (color) check_color(a,color);
    if (color) { /* the result takes the first registers that are free, behind the inputs if need be */
        Span s = lane_span(a,color);
        unsigned at = 0;
        uint32_t early = s.early;
        s.early = 0; /* it may lie over an input */
        if (color->term && color->term->sparse == 1) { /* its lanes do not lie between those of the texel */
            uint32_t first = NEVER;
            for (unsigned l = 0; l < 4; ++l) if (s.born[l] < first) first = s.born[l];
            for (unsigned l = 0; l < 4; ++l) s.born[l] = first;
        }
        for (int good = 0; !good; at += good ? 0 : 2) {
            if (at+2 > MAX_WORDS) cg_fail(a->cg,NULL,"the program needs too many registers");
            good = 1;
            for (unsigned k = 0; k < 2; ++k) good = good && is_word_free(r->file[0]+at+k,color,&s,k,0);
        }
        for (unsigned l = 0; l < 4; ++l) if (s.born[l] != NEVER) {
            if (early) occupy_half(r->file[0]+at+l/2,l & 1,0,early);
            occupy_half(r->file[0]+at+l/2,l & 1,s.born[l],s.to[l] ? s.from[l] : NEVER);
            if (s.to[l]) occupy_half(r->file[0]+at+l/2,l & 1,s.to[l],NEVER);
        }
        color->index = (uint16_t)at;
        if (at) {
            a->p->color = color;
            unsigned words = cg_color_words(a->p);
            if (at+words > a->p->primary_words) a->p->primary_words = (a->p->primary_words+1)/2*2+words;
        }
    }
    if (a->p->cg->fragment && !a->secondary && r->words < a->p->primary_words) r->words = a->p->primary_words;
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        Web *w = a->steps->items[i].web;
        if (!w || w->bank || w->listed) continue;
        w->listed = 1;
        if (!a->secondary && (is_early_alpha(w) || (w->term && w->term->spilled && w->term->web == w))) w->chained = 1; /* they take what the rest leaves */
        w->parted = (uint8_t)(!w->last && !w->tail && is_separable(a,w));
        *PUSH(a->cg,list) = w;
        for (uint32_t k = list.count-1; k > 0 && !a->secondary && !a->p->cg->fragment && w->written && list.items[k-1]->written > w->written; --k) { /* as they stood before the pairing */
            list.items[k] = list.items[k-1];
            list.items[k-1] = w;
        }
    }
    int samples = 0;
    for (uint32_t i = 0; i < a->steps->count; ++i) samples = samples || a->steps->items[i].op == MOP_SAMPLE;
    if ((samples || a->p->cg->fragment) && !a->secondary) { /* every part on its own, the last one first */
        for (uint32_t i = list.count; i-- > 0;) if (!list.items[i]->parted && is_coordinate(a,list.items[i])) { place_lanes(r,list.items[i],0,list.items[i]->words); list.items[i]->chained = 2; }
        for (uint32_t i = 0; i < list.count; ++i) place_pair(r,list.items[i]);
        for (uint32_t i = a->steps->count; samples && i-- > 0;) if (takes_input(a,a->steps->items+i) && first_write(a,a->steps->items[i].web,15) == i) place_lanes(r,a->steps->items[i].web,0,1);
        for (unsigned turn = 0; turn < 2; ++turn) for (uint32_t i = a->steps->count; i-- > 0 && a->p->cg->fragment;) { /* the products and sums of pairs, which may lie in any word, those beside a dot product behind the others */
            const Step *x = a->steps->items+i;
            Web *w = x->web;
            int length = x->op == MOP_DOT && x->in[0].web == x->in[1].web && (x->dual ? x+1 : x-1)->op == MOP_RSQ; /* so do lengths */
            if (!(x->dual || (i && x[-1].dual)) || (x->op != MOP_MUL && x->op != MOP_ADD && x->op != MOP_MAD && !length) || ((x->dual ? x+1 : x-1)->op == MOP_DOT) != turn) continue;
            if (turn && x->op == MOP_ADD) continue; /* a sum beside one belongs to the rest */
            if (w && w->bank == BANK_NONE && w->listed && !w->chained && !w->parted && !w->half && !w->even && !w->placed && w->words == 1 && first_write(a,w,15) == i) place_lanes(r,w,0,1);
        }
        for (uint32_t i = a->steps->count; i-- > 0;) {
            Web *w = a->steps->items[i].web;
            unsigned mask = a->steps->items[i].mask;
            if (w && w->listed && !w->parted && first_write(a,w,15) == i && hoisted_use(a,w) != NEVER) { /* of those in front of a branch the one that is read first */
                Web *first = NULL;
                for (uint32_t k = 0; k < list.count; ++k) {
                    Web *y = list.items[k];
                    if (!y->parted && !y->chained && !y->bank && hoisted_use(a,y) != NEVER && (!first || hoisted_use(a,y) < hoisted_use(a,first))) first = y;
                }
                if (first) {
                    place_lanes(r,first,0,first->words);
                    first->chained = 2;
                }
                continue;
            }
            if (!w || w->bank != BANK_NONE || !w->listed || w->chained || (!samples && w->term && w->term->bytes)) continue;
            if (a->p->cg->fragment && a->steps->items[i].op == MOP_SAMPLE && w->words == 4 && first_write(a,w,15) == i && !needs_alpha(a,w,i)) for (uint32_t k = 0; k < i; ++k) { /* texels of three lanes in the order of the lookups */
                Web *y = a->steps->items[k].web;
                if ((a->steps->items[k].op == MOP_SAMPLE || (y && !y->half && !y->flag && !y->result)) && y != w && y->bank == BANK_NONE && y->listed && !y->chained && !y->parted && !y->placed && y->words == 4 && first_write(a,y,15) == k && overlap(y,w) && !needs_alpha(a,y,i)) place_lanes(r,y,0,y->words);
            }
            if (a->p->cg->fragment && a->steps->items[i].op == MOP_SAMPLE && w->words == 4 && !w->half && !w->placed && first_write(a,w,15) == i) for (uint32_t k = 0; k < i; ++k) { /* a color of which only the last lane is there before */
                Web *y = a->steps->items[k].web;
                if (y && y != w && y->bank == BANK_NONE && y->listed && !y->chained && !y->parted && !y->placed && !y->half && !y->flag && y->words == 4 && a->steps->items[k].mask == 8 && first_write(a,y,15) == k && first_write(a,y,7) > i && first_write(a,y,7) != NEVER) place_lanes(r,y,0,4);
            }
            if (a->p->cg->fragment && a->steps->items[i].op == MOP_SAMPLE && w->words == 4 && !w->half && !w->placed && first_write(a,w,15) == i) for (uint32_t k = 0; k < i; ++k) { /* a vector that is kept over the lookup */
                Web *y = a->steps->items[k].web;
                if (y && y != w && y->bank == BANK_NONE && y->listed && !y->chained && !y->parted && !y->placed && !y->half && (y->words >= 3 || holds_clamps(y)) && first_write(a,y,15) == k && overlap(y,w) && (y->words < 3 || goes_ahead(a,y,w))) place_lanes(r,y,0,y->words);
            }
            if (w->bank != BANK_NONE) continue;
            Web *square = a->p->cg->fragment && first_write(a,w,15) == i ? kept_square(a,i) : NULL;
            if (square) place_lanes(r,square,0,1);
            for (unsigned part = 0; part < 2; ++part) {
                if (takes_texel_lane(w) ? part || last_write(a,w) != i : w->parted ? !(mask & (part ? 3u : 12u)) || first_write(a,w,part ? 3 : 12) != i : part || first_write(a,w,15) != i) continue;
                if (takes_texel_lane(w)) { place_lanes(r,w,0,w->words); continue; }
                if (w->parted && !part) place_lanes(r,w,2,w->words-2u);
                else place_lanes(r,w,0,w->parted ? 2 : w->words);
            }
        }
        for (uint32_t i = list.count; i-- > 0;) { /* the masks of single lanes take what the values leave */
            Web *w = list.items[i];
            if (!samples && !w->parted && !w->chained && w->term && w->term->bytes) place_lanes(r,w,0,w->words);
        }
        for (uint32_t i = list.count; i-- > 0;) if (list.items[i]->chained == 1) place_lanes(r,list.items[i],0,list.items[i]->words);
        for (uint32_t i = 0; i < list.count; ++i) if (list.items[i]->chained == 3 && !list.items[i]->placed) place_row(r,list.items+i,list.count-i);
        return;
    }
    for (uint32_t i = 1, n = list.count; i < n && !a->secondary && !a->p->cg->fragment; ++i) { /* the pairs in which copies to odd outputs wait take what the rest leaves */
        Web *w = list.items[i];
        if (!lies_between(a,w)) continue;
        memmove(list.items+1,list.items,i*sizeof *list.items);
        list.items[0] = w;
    }
    for (uint32_t i = 0; i < list.count; ++i) if (list.items[i]->settled == 2) place_lanes(r,list.items[i],0,2);
    for (uint32_t i = list.count; i-- > 0 && !a->secondary && !a->p->cg->fragment;) { /* a group of four with a gap comes before all pairs */
        Web *w = list.items[i];
        if (!w->parted && !w->placed && w->words == 4 && w->term && w->term->kind == TERM_JOIN && w->term->live == 9) { place_lanes(r,w,0,4); w->chained = 2; }
    }
    for (unsigned turn = 0; turn < 2; ++turn) for (uint32_t i = list.count; i-- > 0;) { /* pairs that keep their registers come first */
        Web *w = list.items[i];
        if (w->parted && !w->placed && w->settled < 2 && turn == !(w->settled && stays(a,w,2,w->words-2u) >= 0)) place_lanes(r,w,2,w->words-2u);
        else if (turn && a->secondary && !a->p->cg->fragment && !w->parted && !w->placed && !w->settled && w->words && !w->chained && !w->copied && !w->last && !(w->term && (w->term->bytes || w->term->apart > 1)) && is_lasting(a,w)) { place_lanes(r,w,0,w->words); w->chained = 2; } /* in the turn of their own */
    }
    for (uint32_t i = list.count; i-- > 0;) if (!list.items[i]->parted && !list.items[i]->chained && is_coordinate(a,list.items[i])) { place_lanes(r,list.items[i],0,list.items[i]->words); list.items[i]->chained = 2; }
    const Web *divided = NULL;
    for (uint32_t i = 0; i < list.count; ++i) if (list.items[i]->term && list.items[i]->term->torn == 1) divided = list.items[i];
    for (unsigned turn = 0; turn < 3; ++turn) for (uint32_t i = list.count; i-- > 0 && !a->secondary && !a->p->cg->fragment;) { /* pairs come before single lanes, the lanes of a divided vector behind the others */
        Web *w = list.items[i];
        if (w->words == 2 && turn == (w == divided ? 1u : divided && w->term && (w->term->kind == TERM_MIN || w->term->kind == TERM_MAX) && scales_attribute(divided->term,w->term) ? 2u : 0u) && !w->parted && !w->placed && !w->chained && !w->copied && !w->last && !(w->term && w->term->bytes)) { place_lanes(r,w,0,2); w->chained = 2; }
    }
    for (unsigned turn = 0; turn < 3; ++turn) for (uint32_t i = list.count; i-- > 0;) { /* the halves that the main program reads come first, a lane beside a row last */
        Web *w = list.items[i];
        if (!w->parted && !w->chained && !w->copied && !w->last && !(w->term && w->term->bytes) && turn == (a->secondary && w->term && w->term->apart > 1 ? 2u : a->secondary && is_lasting(a,w) ? 0u : 1u)) place_lanes(r,w,0,w->words);
    }
    for (uint32_t i = 0; i < list.count; ++i) if (list.items[i]->last) place_lanes(r,list.items[i],0,list.items[i]->words);
    for (uint32_t i = list.count; i-- > 0;) { /* the masks of single lanes take what the values leave */
        Web *w = list.items[i];
        if (!w->parted && !w->chained && w->term && w->term->bytes) place_lanes(r,w,0,w->words);
    }
    for (uint32_t i = list.count; i-- > 0;) if (list.items[i]->settled == 2) place_lanes(r,list.items[i],2,2);
    for (uint32_t i = 0; i < list.count; ++i) if (list.items[i]->parted && list.items[i]->settled < 2) place_lanes(r,list.items[i],0,2);
    for (uint32_t i = list.count; i-- > 0;) if (list.items[i]->chained == 1) place_lanes(r,list.items[i],0,list.items[i]->words);
    for (uint32_t i = 0; i < list.count; ++i) if (list.items[i]->copied) place_lanes(r,list.items[i],0,list.items[i]->words);
}
/* The copy of a half writes the other half of the word as well when nothing lies there. */
static void fill_copies(Registers *r) {
    Assign *a = r->a;
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        Step *x = a->steps->items+i;
        Web *w = x->web;
        int packs = x->term && x->term->loose && x->op == MOP_PACK;
        if (!x->term || !(packs || (x->term->moves == 1 && x->op == MOP_MOVE)) || x->mask & (x->mask-1) || !w || !w->half || !w->placed) continue;
        unsigned l = x->mask == 1 ? 0 : x->mask == 2 ? 1 : x->mask == 4 ? 2 : 3, m = l^1;
        Span s = lane_span(a,w);
        s.born[m] = s.born[l];
        s.dies[m] = s.dies[l];
        s.born[l] = NEVER;
        Word *word = r->file[w->bank == BANK_TEMP ? 2 : 0]+w->index+l/2;
        if (!is_word_free(word,w,&s,l/2,0)) continue;
        occupy_span(word,m & 1,s.born[m],&s,m);
        x->mask = (uint8_t)(3u<<(l & 2));
        x->in[0].lane[m] = x->in[0].lane[l];
    }
}
static void place_unified(Assign *a, unsigned bank) {
    Registers file = {a,{NULL},bank,0,0};
    for (unsigned f = 0; f < 3; ++f) file.file[f] = cg_alloc(a->cg,MAX_WORDS*sizeof(Word));
    place_webs(&file);
    fill_copies(&file);
}

/* Streams ------------------------------------------------------------------ */

/* The place of a lane in halves of words. */
static int half_word(const Web *w, unsigned lane) { return w->half ? web_origin(w,0)*2+(int)lane : (web_origin(w,lane)+(int)lane)*2; }
/* Copies of a uniform that keeps its register vanish. */
static void drop_copies(Steps *s) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < s->count; ++i) {
        const Step *x = s->items+i;
        int same = (x->op == MOP_MOVE || x->op == MOP_OR || x->kept) && x->web && x->in[0].web && !x->dual && !(i && s->items[i-1].dual);
        same = same && !x->web->half == !x->in[0].web->half;
        for (unsigned l = 0; l < 4 && same; ++l) if (x->mask>>l & 1)
            same = x->in[0].lane[l] <= LANE_W && web_bank(x->web,l) == web_bank(x->in[0].web,x->in[0].lane[l]) &&
                   half_word(x->web,l) == half_word(x->in[0].web,x->in[0].lane[l]) &&
                   (x->web->bank != BANK_INTERNAL || x->in[0].lane[l] == l); /* these have four lanes each */
        if (same && !(x->term && x->term->rewrites)) continue;
        if (same) { s->items[n++] = *x; continue; }
        s->items[n++] = *x;
        if (x->twin && x->to == x->from && is_soft(x->web) && is_soft(x->in[1].web)) { /* the second lane may lie there already */
            unsigned l = x->mask>>3 ? 3 : 1;
            if (x->mask>>l & 1 && x->in[1].used && x->in[1].lane[l] <= LANE_W && web_bank(x->web,l) == web_bank(x->in[1].web,x->in[1].lane[l]) && half_word(x->web,l) == half_word(x->in[1].web,x->in[1].lane[l])) {
                Step *z = s->items+n-1;
                z->op = MOP_MOVE;
                z->twin = z->in[1].used = 0;
                z->mask = (uint8_t)(1u<<(l-1));
            }
        }
        Step *y = s->items+n-1; /* the two halves of a register are copied as an integer */
        if (y->op != MOP_MOVE || y->dual || !is_soft(y->web) || !is_soft(y->in[0].web) || y->in[0].negative || y->in[0].absolute) continue;
        for (unsigned l = 0; l < 4; l += 2)
            if (y->mask == 3u<<l && !(!l && y->term && y->term->half && y->term->stored && y->in[0].lane[0] == LANE_Z) && !(y->term && (y->term->typed || (y->term->sparse && y->term->moves != 2))) && !y->in[0].web->literal && (!l || y->in[0].web->bank != BANK_SA) && !(y->in[0].lane[l] & 1) && y->in[0].lane[l] < LANE_W && y->in[0].lane[l+1] == y->in[0].lane[l]+1) y->op = MOP_OR;
    }
    s->count = n;
}


/* Dot products into successive lanes name the register of the first one. */
static void join_rows(const Assign *a, Steps *s) {
    unsigned last = 0;
    int step = 0; /* between the rows, equal in a whole run */
    const Step *y = NULL;
    for (uint32_t i = 0; i < s->count; ++i) {
        Step *x = s->items+i;
        if (x->op != MOP_DOT || is_inside(x->web) || x->dual || (i && s->items[i-1].dual)) { y = NULL; continue; }
        unsigned lane = lowest_lane(x->mask), word = (unsigned)(web_origin(x->web,lane)+(int)lane);
        unsigned row = a->p->cg->fragment && y && y->in[1].web != x->in[1].web && y->in[0].web == x->in[0].web; /* the operand that is another one in every row */
        int follows = y && y->base && web_bank(y->web,lowest_lane(y->mask)) == web_bank(x->web,lane) && word == last+1 && word < y->base+(x->detail == 4 ? 3u : 2u) && y->in[1-row].web == x->in[1-row].web &&
                      !memcmp(y->in[0].lane,x->in[0].lane,4) && !memcmp(y->in[1].lane,x->in[1].lane,4);
        if (follows && y->in[row].web && x->in[row].web) {
            int now = (int)x->in[row].web->index-(int)y->in[row].web->index;
            if ((x->in[row].web->index | y->in[row].web->index) & 1 && a->p->cg->fragment) follows = 0; /* a literal that begins with the second lane has other selectors */
            if (word > y->base && step && now != step) follows = 0;
            step = follows ? now : 0;
        } else step = 0;
        x->base = follows ? y->base : word & 1 ? 0 : (uint16_t)(word+1);
        last = word;
        y = x;
    }
}

/* An exponent beside a copy of four lanes is written to all lanes when it is read as a vector. */
static void fill_exponents(Assign *a) {
    Steps *s = a->steps;
    for (uint32_t i = 0; i+1 < s->count; ++i) {
        const Step *x = s->items+i;
        Step *y = s->items+i+1;
        int three = x->mask == 7 && y->op == MOP_MOVE && x->op != MOP_MOVE && y->mask == 1, dual = x->dual;
        if (dual && y->op == MOP_DOT && y->mask == 7 && is_function(x->op)) { /* the function stands first */
            x = y;
            y = s->items+i;
        }
        int dot = x->op == MOP_DOT && x->mask == 7 && is_inside(x->web) && is_function(y->op) && y->mask == 1 && is_inside(y->web);
        if (!dot) dual = x->dual;
        int opens = x->mask == 7 && x->op == MOP_MOVE && dual && is_inside(x->web) && is_function(y->op) && y->mask == 1 && is_inside(y->web) && y->web->lanes > 1; /* other lanes of the function follow */
        int scale = opens || (x->mask == 7 && (x->op == MOP_MUL || x->op == MOP_MAD) && x->web && is_inside(x->web) && is_function(y->op) && y->mask == 1 && is_inside(y->web));
        if (!dual || (!dot && ( (x->mask != 15 && !three && !scale) || !(x->op == MOP_MOVE ? opens || y->op == MOP_EXP || y->op == MOP_FRACTION : ((x->op == MOP_MUL || x->op == MOP_MAD) && (is_function(y->op) || y->op == MOP_FRACTION)) || ((x->op == MOP_MUL || x->op == MOP_ADD || x->op == MOP_MAD) && y->op == MOP_MOVE)) || (y->mask != 1 && y->op != MOP_MOVE) || y->mask & (y->mask-1) || !is_inside(y->web)))) continue;
        unsigned lane = lowest_lane(y->mask);
        int clamp = 0, whole = 0; /* the constant of a clamp of four lanes fills them all beside a color that has its last lane */
        for (uint32_t k = 0; k < i; ++k) whole = whole || (s->items[k].web == x->web && s->items[k].mask == 15 && s->items[k].op != MOP_MOVE);
        int vector = (!lane || y->web->lanes == y->mask) && !(y->op == MOP_RSQ && y->term && y->term->within);
        for (uint32_t k = 0; k <= i && vector; ++k) vector = s->items[k].web != y->web || s->items+k == y; /* lanes that are there already stay */
        for (uint32_t k = i+2; k < s->count && vector; ++k) {
            const Step *z = s->items+k;
            if (y->web->half) { /* read as a float */
                if (!reads_web(z,y->web)) continue;
                vector = z->to != FORMAT_F16;
                break;
            }
            if (z->web == y->web) break;
            for (unsigned n = 0; n < 3; ++n) if (z->in[n].used && z->in[n].web == y->web) {
                unsigned reads = 0;
                for (unsigned l = 0; l < 4; ++l) {
                    reads += z->in[n].lane[l] == lane;
                    vector = vector && (z->in[n].lane[l] == lane || z->in[n].lane[l] > LANE_W);
                }
                vector = vector && reads > 1;
                clamp = clamp || (whole && (z->op == MOP_MAX || z->op == MOP_MIN) && z->mask == 15 && reads == 4);
            }
        }
        if (vector) {
            uint8_t before = y->mask;
            y->mask = three && clamp ? 15 : x->mask;
            if (reads_replaced(a)) y->mask = x->mask & 7; /* the last lane belongs to another value */
            if (reads_replaced(a)) { y->mask = before; vector = 0; }
        }
        if (vector && y->op == MOP_MOVE) memset(y->in[0].lane,y->in[0].lane[lane],y->mask == 7 && three ? 3 : 4);
    }
}

/* Registers of floats and of halves are not exchanged. */
static int is_mixed(const Step *s) {
    for (unsigned k = 0; k < 2 && s->op == MOP_TEST && (s->from == FORMAT_F16 || s->from == FORMAT_F32); ++k) { /* the operands of a comparison have its format as well */
        const Web *w = s->in[k].used ? s->in[k].web : NULL;
        if (w && !is_inside(w) && (s->from == FORMAT_F16) != w->half) return 1;
    }
    if (s->op == MOP_ADDRESS || s->op == MOP_OR || s->op == MOP_NOP || s->op == MOP_SAMPLE || s->op == MOP_KILL || s->op == MOP_TEST || s->op == MOP_BRANCH || s->op == MOP_LABEL || s->op == MOP_LOAD) return 0;
    if (s->op == MOP_PACK && s->web && s->web->raw) return 0; /* numbers that become integers */
    if (s->web && !is_inside(s->web) && (s->to == FORMAT_F16) != s->web->half) return 1;
    if (s->op == MOP_PACK && s->in[0].web && s->in[0].web->raw) return 0; /* an attribute in any form */
    for (unsigned k = 0; k < 3; ++k) {
        const Web *w = s->in[k].used ? s->in[k].web : NULL;
        if (w && !is_inside(w) && (s->from == FORMAT_F16) != w->half) return 1;
    }
    return 0;
}

/* A function reads and writes either format, whichever its registers have. */
static int is_half_word(const Web *w) { return w && w->half && !is_inside(w); }
/* Two lanes of one register pair that neighbouring instructions compute alike from the same registers take one. */
static int merge_lanes(Instruction *x, const Instruction *y, int aligned) {
    unsigned l = x->dst.mask == 1 ? 0 : 1, m = l^1;
    if (x->op != y->op || (x->op != MOP_MUL && x->op != MOP_ADD && x->op != MOP_MIN && x->op != MOP_MAX) || x->to != FORMAT_F32 || y->to != FORMAT_F32 || x->when || y->when) return 0;
    if (x->dst.bank != y->dst.bank || x->dst.index != y->dst.index || x->dst.mask != 1u<<l || y->dst.mask != 1u<<m) return 0;
    for (unsigned k = 0; k < 2; ++k) {
        const Source *a = x->src+k, *b = y->src+k;
        int beside = !k && aligned && a->bank == BANK_SA && (a->index+2 == b->index || b->index+2 == a->index); /* the first source has the lanes of two register pairs */
        if (a->bank != b->bank || (a->index != b->index && !beside) || a->negative != b->negative || a->absolute != b->absolute) return 0;
        if (b->bank == x->dst.bank && b->index == x->dst.index && b->lane[m] == l) return 0; /* it reads the first lane */
    }
    if (x->src[1].bank != BANK_CONSTANT) { /* the second source has few swizzles */
        uint8_t lane[4] = {LANE_NONE,LANE_NONE,LANE_NONE,LANE_NONE};
        lane[l] = x->src[1].lane[l];
        lane[m] = y->src[1].lane[m];
        if (!cg_swizzle(cg_second_swizzles,lane,2)) return 0;
    }
    for (unsigned k = 0; k < 2; ++k) {
        unsigned lane = y->src[k].lane[m];
        if (x->src[k].index < y->src[k].index) lane += 2;
        else if (x->src[k].index > y->src[k].index) { x->src[k].lane[l] = (uint8_t)(x->src[k].lane[l]+2); x->src[k].index = y->src[k].index; }
        x->src[k].lane[m] = (uint8_t)lane;
        x->src[k].value[m] = y->src[k].value[m];
    }
    x->dst.mask = 3;
    return 1;
}
struct Leap { uint32_t from; const Term *to; }; /* a branch and its label */
/* A branch to another one that is always taken goes where that one leads. */
static void follow_branches(Instructions *out) {
    for (uint32_t i = 0; i < out->count; ++i) {
        Instruction *x = out->items+i;
        for (uint32_t steps = 0; x->op == MOP_BRANCH && steps < out->count; ++steps) {
            const Instruction *to = x->target < out->count ? out->items+x->target : NULL;
            if (!to || to->op != MOP_BRANCH || to->when || to->sync || x->sync || to->target == x->target) break;
            x->target = to->target;
        }
    }
}
/* Whether the second instruction can follow the first one instead of being issued with it. It may not read what the first one writes. */
static int can_follow(const Instruction *x, const Instruction *y) {
    int inside = x->dst.bank == BANK_INTERNAL;
    if (x->dst.bank == y->dst.bank && (inside ? x->dst.index == y->dst.index && x->dst.mask & y->dst.mask : x->dst.index < y->dst.index+4u && y->dst.index < x->dst.index+4u)) return 0;
    for (unsigned k = 0; k < 3; ++k) {
        const Source *u = y->src+k;
        if (u->bank != x->dst.bank) continue;
        if (!inside && u->index < x->dst.index+4u && x->dst.index < u->index+4u) return 0;
        for (unsigned l = 0; l < 4 && inside && u->index == x->dst.index; ++l) if (u->lane[l] <= LANE_W && x->dst.mask>>u->lane[l] & 1) return 0;
    }
    return 1;
}
/* A product of halves whose result lies in unified registers as a float is one of floats in the next attempt. */
static void learn_mixed(Assign *a, const Step *s) {
    Hints *h = &a->cg->hints;
    if (h->plain || !a->p->cg->fragment || a->secondary || h->settled || h->floated == COUNT(h->floats) || s->op != MOP_MUL || s->from != FORMAT_F16 || !s->term || s->term->width < 3 || !s->web || s->web->half || is_inside(s->web)) return;
    for (unsigned k = 0; k < h->floated; ++k) if (h->floats[k] == term_key(s->term)) return;
    h->sure |= (uint8_t)(1u<<h->floated);
    h->floats[h->floated++] = term_key(s->term);
    cg_retry(a->cg);
}
/* Exchanges the first two operands of an operation that allows it. */
static int exchange_sources(Instruction *x) {
    int product = x->op == MOP_MAD, negative = x->src[0].negative ^ x->src[1].negative;
    if (!product && x->op != MOP_MUL && x->op != MOP_ADD && x->op != MOP_MIN && x->op != MOP_MAX && x->op != MOP_DOT) return 0;
    Source s = x->src[0];
    x->src[0] = x->src[1];
    x->src[1] = s;
    if (product) { /* the second factor has the sign */
        x->src[0].negative = 0;
        x->src[1].negative = (uint8_t)negative;
    }
    return 1;
}
/* Whether step i is an operation on halves whose result lies in registers of floats. */
static int is_widened(const Assign *a, uint32_t i) {
    const Step *x = a->steps->items+i;
    Step y = *x;
    if (a->secondary || !a->p->cg->fragment || x->dual || (i && x[-1].dual) || x->op < MOP_MUL || x->op > MOP_MAD || x->op == MOP_DOT || x->to != FORMAT_F16 || x->from != FORMAT_F16 || !x->web || x->web->half || is_inside(x->web) || x->web->bank == BANK_SA || x->when) return 0;
    y.web = NULL;
    return !is_mixed(&y);
}
/* An instruction that has no encoding takes its factors the other way round, or copies of operands in temporary registers, whose lanes lie in
 * their places. */
static void write_legal(Assign *a, Instructions *out, Instruction form) {
    unsigned first = (a->p->temporaries+1)/2*2, operands = form.op == MOP_MAD || form.op == MOP_CHOOSE ? 3 : 2;
    int halves = form.from == FORMAT_F16;
    if (a->secondary || !a->p->cg->fragment || form.dual || (form.op < MOP_CHOOSE || (form.op > MOP_MAD && form.op != MOP_TEST)) || form.op == MOP_DDX || form.op == MOP_DDY || cg_encodes(a->cg,&form,0)) { *PUSH(a->cg,*out) = form; return; }
    Instruction last = {0}; /* a mad of halves writes both lanes of a word, so a single lane is copied */
    const unsigned written = form.dst.mask, pairs = (written & 3 ? 3u : 0u) | (written & 12 ? 12u : 0u);
    if (halves && form.op == MOP_MAD && written != pairs && !form.when) {
        last.op = MOP_MOVE;
        last.to = last.from = FORMAT_F16;
        last.dst = form.dst;
        for (unsigned k = 0; k < 3; ++k) memset(last.src[k].lane,LANE_NONE,4);
        last.src[0].bank = BANK_TEMP;
        last.src[0].index = (uint16_t)first;
        for (unsigned l = 0; l < 4; ++l) if (written>>l & 1) last.src[0].lane[l] = (uint8_t)l;
        form.dst = (Destination){BANK_TEMP,(uint8_t)pairs,0,(uint16_t)first};
        first += 2;
    }
    if (form.op == MOP_DOT && halves && form.detail == 4 && form.src[1].bank == BANK_CONSTANT && !form.src[1].index && form.src[0].lane[3] == LANE_0 && !form.src[1].negative) {
        Instruction x = form;
        x.src[0] = form.src[1];
        x.src[1] = form.src[0];
        x.src[0].value[3] = 0; /* the last lane counts nothing either way */
        x.src[0].lane[3] = LANE_NONE;
        x.src[1].lane[3] = LANE_1;
        for (unsigned l = 0; l < 4; ++l) x.src[0].lane[l] = (uint8_t)l;
        if (cg_encodes(a->cg,&x,0)) { *PUSH(a->cg,*out) = x; return; }
    }
    const unsigned need = form.op == MOP_DOT ? (1u<<form.detail)-1 : form.op == MOP_TEST && form.dst.bank == BANK_PREDICATE ? 1 : form.dst.mask; /* lanes that it reads */
    for (unsigned copied = 0; copied < 1u<<operands; ++copied) {
        Instruction copy[3], x = form;
        unsigned n = 0;
        int good = 1;
        for (unsigned k = 0; k < operands && good; ++k) {
            Source *s = x.src+k;
            unsigned mask = 0;
            if (!(copied>>k & 1)) continue;
            for (unsigned l = 0; l < 4; ++l) if (need>>l & 1 && s->lane[l] <= LANE_W) mask |= 1u<<l;
            good = mask && (s->bank == BANK_PA || s->bank == BANK_SA || s->bank == BANK_OUTPUT || s->bank == BANK_TEMP) && (halves || mask < 4);
            if (!good) break;
            Instruction *y = copy+n++;
            memset(y,0,sizeof *y);
            y->op = MOP_MOVE;
            y->to = y->from = form.from;
            y->dst = (Destination){BANK_TEMP,(uint8_t)mask,0,(uint16_t)(first+2*(n-1))};
            for (unsigned l = 0; l < 3; ++l) memset(y->src[l].lane,LANE_NONE,4);
            y->src[0] = *s;
            y->src[0].negative = y->src[0].absolute = 0;
            for (unsigned l = 0; l < 4; ++l) if (!(mask>>l & 1)) y->src[0].lane[l] = LANE_NONE;
            s->bank = BANK_TEMP;
            s->index = (uint16_t)(first+2*(n-1));
            for (unsigned l = 0; l < 4; ++l) if (mask>>l & 1) s->lane[l] = (uint8_t)l;
            good = cg_encodes(a->cg,y,0);
            if (!good && halves) { /* a copy of halves that selects lanes is a conversion */
                y->op = MOP_PACK;
                good = cg_encodes(a->cg,y,0);
            }
        }
        for (int turn = 0; turn < 4 && good; ++turn) {
            if (turn == 2 && form.op != MOP_MUL && form.op != MOP_MAD && form.op != MOP_DOT) break;
            if (turn == 2) { uint8_t sign = x.src[0].negative; x.src[0].negative = x.src[1].negative; x.src[1].negative = sign; } /* the sign of a product belongs to either factor */
            if (turn & 1 && !exchange_sources(&x)) { if (turn > 1) break; continue; }
            if (!cg_encodes(a->cg,&x,0)) continue;
            for (unsigned k = 0; k < n; ++k) *PUSH(a->cg,*out) = copy[k];
            *PUSH(a->cg,*out) = x;
            if (last.op) *PUSH(a->cg,*out) = last;
            if (first+2*n > a->p->temporaries && (n || last.op)) a->p->temporaries = first+2*n;
            return;
        }
    }
    *PUSH(a->cg,*out) = form;
}
static void write_stream(Assign *a, Instructions *out) {
    LIST(struct Leap) jumps = {0};
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        Step *x = a->steps->items+i;
        if (x->silent && i && a->steps->items[i-1].dual) cg_fail(a->cg,NULL,"internal error: a load is half of a pair");
        if (!is_function(x->op)) continue;
        x->from = is_half_word(x->in[0].web) ? FORMAT_F16 : FORMAT_F32;
        x->to = is_half_word(x->web) ? FORMAT_F16 : FORMAT_F32;
    }
    for (uint32_t i = 0; i < a->steps->count; ++i) if (is_mixed(a->steps->items+i)) learn_mixed(a,a->steps->items+i);
    for (uint32_t i = 0; i < a->steps->count; ++i) { /* an internal register holds numbers of any precision */
        Step *x = a->steps->items+i;
        if (is_mixed(x) && x->op == MOP_MOVE && x->web && x->web->half && !is_inside(x->web) && x->in[0].web && is_inside(x->in[0].web) && !x->in[1].used && !x->dual && !(i && x[-1].dual)) x->to = x->from = FORMAT_F16;
    }
    for (uint32_t i = 0; i < a->steps->count; ++i) if (is_mixed(a->steps->items+i) && !is_widened(a,i)) cg_fail(a->cg,NULL,"a value of this precision is not supported here");
    join_rows(a,a->steps);
    if (a->p->cg->fragment) fill_exponents(a);
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        int paired = a->steps->items[i].dual || (i && a->steps->items[i-1].dual);
        if (a->steps->items[i].silent) continue;
        if (a->steps->items[i].op == MOP_OR && a->steps->items[i].in[0].web && is_inside(a->steps->items[i].in[0].web)) a->steps->items[i].op = MOP_MOVE; /* it cannot select a lane */
        if (a->steps->items[i].op == MOP_OR && !a->steps->items[i].in[0].web && !a->steps->items[i].in[0].immediate) cg_fail(a->cg,NULL,"a copy of a constant is not supported here");
        const Step *move = a->steps->items+i;
        if (!a->secondary && move->op != MOP_LABEL && move->op != MOP_BRANCH && move->web && move->web->bank == BANK_SA) cg_fail(a->cg,NULL,"internal error: a uniform is written");
        if (move->op == MOP_DOT && move->detail == 3 && a->p->cg->fragment && !a->secondary && !(move->in[0].web && is_inside(move->in[0].web)) && !(move->in[1].web && is_inside(move->in[1].web))) cg_fail(a->cg,NULL,"internal error: a dot product takes too many lanes");
        if (a->secondary && (move->op == MOP_DDX || move->op == MOP_DDY)) cg_fail(a->cg,NULL,"derivatives of uniforms are not supported here");
        if (move->op == MOP_LABEL) {
            for (uint32_t k = 0; k < jumps.count; ++k) if (jumps.items[k].to == move->term) out->items[jumps.items[k].from].target = out->count;
            continue;
        }
        if (move->op == MOP_BRANCH) *PUSH(a->cg,jumps) = (struct Leap){out->count,move->exit};
        if (move->op == MOP_OR && move->web && move->in[0].web && move->web->half != move->in[0].web->half) cg_fail(a->cg,NULL,"a half is not converted");
        for (uint32_t k = 0; k < i && a->steps->items[i].op == MOP_SAMPLE; ++k)
            if (a->steps->items[k].web == a->steps->items[i].web && !(a->steps->items[i].term->part && a->steps->items[i].term->target)) cg_fail(a->cg,NULL,"a texel replaces other lanes");
        Instruction form = cg_form(a->steps->items+i,paired);
        const Term *before = i ? a->steps->items[i-1].term : NULL, *now = a->steps->items[i].term;
        int torn = before && now && before->firm && now->firm && before->width == 1 && now->width == 3; /* the alpha of a tested color and the lane before it */
        if ((a->secondary || torn) && a->p->cg->fragment && i && !paired && !a->steps->items[i-1].dual && !(i > 1 && a->steps->items[i-2].dual) && merge_lanes(out->items+out->count-1,&form,a->steps->items[i].term && a->steps->items[i].term->aligned)) continue;
        if (is_widened(a,i)) { /* halves in a temporary register first */
            Destination to = form.dst;
            unsigned at = (a->p->temporaries+1)/2*2;
            a->p->temporaries = at+2;
            form.dst = (Destination){BANK_TEMP,to.mask,0,(uint16_t)at};
            write_legal(a,out,form);
            for (unsigned p = 0; p < 4; p += 2) {
                Instruction y = {0};
                if (!(to.mask>>p & 3)) continue;
                y.op = MOP_PACK;
                y.to = FORMAT_F32;
                y.from = FORMAT_F16;
                for (unsigned k = 0; k < 3; ++k) memset(y.src[k].lane,LANE_NONE,4);
                y.src[0].bank = BANK_TEMP;
                y.src[0].index = (uint16_t)at;
                y.dst = (Destination){to.bank,(uint8_t)(to.mask>>p & 3),0,(uint16_t)(to.index+p)};
                for (unsigned l = 0; l < 2; ++l) if (to.mask>>(p+l) & 1) y.src[0].lane[l] = (uint8_t)(p+l);
                *PUSH(a->cg,*out) = y;
            }
            continue;
        }
        if (i && a->steps->items[i-1].dual) *PUSH(a->cg,*out) = form;
        else write_legal(a,out,form);
        if (i && a->steps->items[i-1].dual) complete_pair(a,(const Step *const[]){a->steps->items+i-1,a->steps->items+i},out->items+out->count-2);
        if (a->p->cg->fragment && !a->secondary && i && a->steps->items[i-1].dual && !cg_encodes(a->cg,out->items+out->count-2,0)) { /* the registers do not allow it */
            const Instruction x[2] = {cg_form(a->steps->items+i-1,0),cg_form(a->steps->items+i,0)};
            int first = can_follow(x,x+1) ? 0 : can_follow(x+1,x) ? 1 : 2; /* the one that is issued first */
            if (first < 2) out->count -= 2;
            for (int k = 0; k < 2 && first < 2; ++k) {
                Instruction alone = x[first^k];
                alone.dual = 0;
                write_legal(a,out,alone);
            }
        }
    }
    follow_branches(out);
}

/* Whether a step reads or writes a register of the inputs. */
static int reads_input(const Step *s, unsigned at) {
    for (unsigned k = 0; k < 3; ++k) {
        const Read *r = s->in+k;
        if (r->used && r->web && r->web->bank == BANK_PA && at >= r->web->index && at < r->web->index+4u && read_mask(r)>>(at-r->web->index) & 1) return 1;
    }
    return 0;
}
/* The output register that a step writes, or -1. */
static int output_of(const Step *s) {
    const Web *w = s->web;
    if (!w) return -1;
    if (w->bank == BANK_OUTPUT) return w->index;
    return w->bank == BANK_ANY && w->home ? w->home-1 : -1;
}
static int is_single(unsigned mask) { return mask && !(mask & (mask-1)); }

/* The first register of the output with a register. */
static unsigned first_output(const Assign *a, unsigned at) {
    unsigned first = 0;
    for (uint32_t i = 0; i < a->p->results.count; ++i) {
        unsigned x = a->p->output_register[a->p->results.items[i].output];
        if (x <= at && x > first) first = x;
    }
    return first;
}

static int is_uniform_copy(const Step *s) {
    const Read *r = s->in;
    return (s->op == MOP_MOVE || s->op == MOP_OR) && !s->dual && s->to == FORMAT_F32 && r->web && r->web->bank == BANK_SA && !r->web->half && !r->negative && !r->absolute;
}
/* One lane of an output pair is a copy from the same place of an input register, whose other lane nothing
 * else reads. The step that computes the other lane writes it there, and one move copies both. */
static void join_input_pairs(Assign *a) {
    Steps *s = a->steps;
    unsigned words = 0;
    for (uint32_t i = 0; i < a->p->webs.count; ++i) {
        const Web *w = a->p->webs.items[i];
        if (w->bank == BANK_PA && (unsigned)w->index+w->words > words) words = (unsigned)w->index+w->words;
    }
    for (uint32_t i = 0; i < s->count; ++i) {
        const Step *first = s->items+i;
        if (output_of(first) < 0 || !is_single(first->mask)) continue;
        unsigned pair = ((unsigned)output_of(first)+lowest_lane(first->mask)) & ~1u;
        uint32_t at[2] = {NEVER,NEVER};
        int bad = 0;
        for (uint32_t k = 0; k < s->count; ++k) {
            const Step *x = s->items+k;
            int to = output_of(x);
            if (to >= 0) for (unsigned l = 0; l < 4; ++l) if (x->mask>>l & 1 && (((unsigned)to+l) & ~1u) == pair) {
                unsigned lane = ((unsigned)to+l) & 1;
                bad = bad || !is_single(x->mask) || at[lane] != NEVER;
                at[lane] = k;
            }
            for (unsigned k2 = 0; k2 < 3; ++k2) if (x->in[k2].used && x->in[k2].web && x->in[k2].web->bank == BANK_OUTPUT)
                for (unsigned l = 0; l < 4; ++l) if (read_mask(x->in+k2)>>l & 1 && ((x->in[k2].web->index+l) & ~1u) == pair) bad = 1;
        }
        if (bad || at[0] == NEVER || at[1] == NEVER || first_output(a,pair) != first_output(a,pair+1)) continue; /* nor do two outputs share one */
        const Read *u = s->items[at[0]].in;
        const Step *last = s->items+at[1];
        if ((s->items[at[0]].op == MOP_MOVE || s->items[at[0]].op == MOP_OR) && last->op != MOP_MOVE && last->op != MOP_OR && last->op != MOP_DOT && last->to == FORMAT_F32)
            s->items[at[1]].joined = (uint8_t)(1+(pair-first_output(a,pair)));
        if (is_uniform_copy(s->items+at[0]) && last->op != MOP_MOVE && last->op != MOP_OR && pair == first_output(a,pair)) {
            /* A uniform that begins the output is copied right before the other lane, or behind it when that is a negated copy. */
            Step x = s->items[at[0]];
            uint32_t to = at[1]+(uint32_t)last->single;
            if (!((u->web->index+u->lane[lowest_lane(x.mask)]) & 1)) x.op = MOP_OR;
            if (at[0] < to) { --to; memmove(s->items+at[0],s->items+at[0]+1,(to-at[0])*sizeof *s->items); }
            else memmove(s->items+to+1,s->items+to,(at[0]-to)*sizeof *s->items);
            s->items[to] = x;
            continue;
        }
        for (unsigned lane = 0; lane < 2; ++lane) {
            Step *copy = s->items+at[lane], *other = s->items+at[!lane];
            const Read *r = copy->in;
            int moves = other->op == MOP_MOVE || other->op == MOP_OR;
            if ((copy->op != MOP_MOVE && copy->op != MOP_OR) || copy->dual || !r->web || r->web->bank != BANK_PA || r->web->half || r->negative || r->absolute || copy->to != FORMAT_F32) continue;
            unsigned from = r->web->index+r->lane[lowest_lane(copy->mask)], free = from^1u;
            if ((from & 1) != lane || free >= words || (copy->term && copy->term->edge && copy->term->kind == TERM_COPY)) continue; /* copies that go to the front stay whole */
            if (lane && !moves && !is_function(other->op) && other->op != MOP_FRACTION) { /* the copy of one register comes first */
                uint32_t to = at[0];
                Step x = *copy;
                while (to && is_inside(s->items[to-1].web)) --to;
                x.op = MOP_OR;
                if (at[1] < to) { *copy = x; break; }
                memmove(s->items+to+1,s->items+to,(at[1]-to)*sizeof *s->items);
                s->items[to] = x;
                break;
            }
            if (other->op == MOP_DOT || other->to != FORMAT_F32 || (moves && (!other->in[0].web || (other->in[0].web->bank != BANK_PA && other->in[0].web->bank != BANK_OUTPUT)))) continue;
            int read = 0;
            for (uint32_t k = moves ? 0 : at[!lane]+1; k < s->count && !read; ++k) read = s->items+k != other && reads_input(s->items+k,free);
            if (read) {
                if (!lane && !moves) copy->op = MOP_OR;
                continue;
            }
            Web *w = NEW(a->cg,Web), *o = NEW(a->cg,Web);
            w->bank = BANK_PA;
            w->index = (uint16_t)(from & ~1u);
            w->words = 2;
            *o = *copy->web;
            o->index = (uint16_t)pair;
            o->words = 2;
            *PUSH(a->cg,a->p->webs) = w;
            *PUSH(a->cg,a->p->webs) = o;
            unsigned was = lowest_lane(other->mask), is = !lane;
            for (unsigned k = 0; k < 3; ++k) {
                Read *q = other->in+k;
                if (!q->used || was == is) continue;
                q->lane[is] = q->lane[was];
                q->value[is] = q->value[was];
                q->lane[was] = LANE_NONE;
            }
            other->web = w;
            other->joined = (uint8_t)(is && !moves ? 1+(pair-first_output(a,pair)) : 0);
            other->mask = (uint8_t)(1u<<is);
            Step both = *copy;
            both.op = MOP_PACK;
            both.twin = 1;
            both.web = o;
            both.mask = 3;
            both.in[0].web = w;
            memset(both.in[0].lane,LANE_NONE,4);
            both.in[1] = both.in[0];
            both.in[0].lane[0] = LANE_X;
            both.in[1].lane[1] = LANE_Y;
            uint32_t to = at[!lane];
            if (at[lane] < to) memmove(s->items+at[lane],s->items+at[lane]+1,(to-at[lane])*sizeof *s->items);
            else {
                ++to;
                memmove(s->items+to+1,s->items+to,(at[lane]-to)*sizeof *s->items);
            }
            s->items[to] = both;
            break;
        }
    }
}

/* Internal registers lose their values at a lookup and at a discard. */
static void check_lookups(const Assign *a) {
    const Steps *s = a->steps;
    uint32_t samples = 0;
    for (uint32_t i = 0; i < s->count; ++i) for (unsigned k = 0; k < 3; ++k) { /* only an internal register holds a mask of four lanes */
        const Read *r = s->items[i].in+k;
        if (!r->used || !r->web || is_inside(r->web) || !(read_mask(r) & 12)) continue;
        for (uint32_t n = 0; n < s->count; ++n) {
            const Step *x = s->items+n;
            if (x->web == r->web && x->term && term_is_mask(x->term) && x->op != MOP_MOVE && x->op != MOP_PACK && x->op != MOP_OR) cg_fail(a->cg,NULL,"a condition with four lanes is not supported across a lookup");
        }
    }
    for (uint32_t i = 0; i < s->count; ++i) samples += (uint32_t)ends_block(s->items+i);
    if (!samples) return;
    for (uint32_t i = 0; i < s->count; ++i) for (unsigned k = 0; k < 3; ++k) {
        const Read *r = s->items[i].in+k;
        if (!r->used || !is_inside(r->web)) continue;
        unsigned open = read_mask(r) & (s->items[i].broad ? 7u : 15u), written = 0;
        for (uint32_t n = 0; n < s->count; ++n) if (s->items[n].web && is_inside(s->items[n].web) && s->items[n].web->index == r->web->index) written |= s->items[n].mask;
        open &= written; /* nobody cares for a lane that nothing writes */
        for (uint32_t n = i; open && n-- > 0;) {
            if (ends_block(s->items+n)) cg_fail(a->cg,NULL,"internal error: an internal register is read behind a lookup or a discard");
            const Web *w = s->items[n].web;
            if (w && is_inside(w) && w->index == r->web->index) open &= ~(unsigned)s->items[n].mask;
        }
    }
}
/* Copies of two inputs at once rely on their registers. */
static void check_neighbours(const Assign *a, const Steps *s) {
    for (uint32_t i = 0; i < s->count; ++i) for (unsigned k = 0; k < 3; ++k) {
        const Read *r = s->items[i].in+k;
        unsigned last = 3;
        if (!r->used || !r->beside) continue;
        while (last && r->lane[last] > LANE_W) --last;
        if (web_origin(r->web,r->lane[last])+(int)r->lane[last] != web_origin(r->beside,r->beside_lane)+(int)r->beside_lane) cg_fail(a->p->cg,NULL,"internal error: two inputs are not side by side");
    }
}
/* The last lane of a color whose other lanes are computed by an operation of their own. */
static void note_last_lanes(Assign *a) {
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        Step *x = a->steps->items+i;
        if (!x->web || x->mask != 8 || x->web->bank != BANK_PA || x->web->half || x->to != FORMAT_F32 || x->dual || (x->op != MOP_MUL && x->op != MOP_ADD && x->op != MOP_MIN && x->op != MOP_MAX)) continue;
        int computed = x->web->over && x->op == MOP_ADD && x->in[0].negative;
        for (uint32_t k = 0; k < a->steps->count && !computed; ++k) {
            const Step *y = a->steps->items+k;
            computed = y->web == x->web && y->op != MOP_MOVE && y->op != MOP_OR && y->mask & 3 && y->mask & (y->mask-1);
        }
        if (computed) x->joined = 3;
    }
}

/* Rows for selections ------------------------------------------------------ */

typedef struct { Web *web; uint32_t pair, last; int source[4]; } Row; /* the steps for two lanes and for the others, and their registers in the uniform */

static int is_same(const uint8_t *lane, unsigned n) {
    for (unsigned l = 1; l < n; ++l) if (lane[l] != lane[0]) return 0;
    return 1;
}
static const Term *condition_of(const Term *t) {
    const Term *x = t->in[0].of;
    while (x->kind == TERM_COPY && !x->secondary && x->count) x = x->in[0].of;
    return x;
}
/* Marks what the condition of a selection is computed from. */
static unsigned mark_condition(const Assign *a, const Term *x, uint8_t *marked) {
    unsigned n = 0;
    for (uint32_t i = a->steps->count; i-- > 0;) {
        const Step *y = a->steps->items+i;
        int reads = y->term == x;
        for (uint32_t k = i+1; k < a->steps->count && !reads; ++k) for (unsigned m = 0; m < 3; ++m) reads |= marked[k] && y->web && a->steps->items[k].in[m].used && a->steps->items[k].in[m].web == y->web;
        if (reads) marked[i] = 1, ++n;
    }
    return n;
}
/* Whether lanes of the row can lie from a register on. It keeps the lanes that lie there already, and what only the condition reads has been read. */
static int row_fits(const Assign *a, const Row *r, unsigned first, unsigned end, unsigned at, const uint8_t *marked) {
    const Program *p = a->p;
    for (unsigned l = first; l < end; ++l) {
        unsigned word = at+l-first;
        if (r->source[l] == (int)word) continue;
        if (word >= p->uniform_words && word < p->uniform_words+p->reserved_words) return 0;
        for (uint32_t i = 0; i < p->webs.count; ++i) {
            const Web *y = p->webs.items[i];
            if (y->bank != BANK_SA || y->twin[0] || y == r->web) continue;
            for (unsigned k = 0; k < 4; ++k) {
                if ((unsigned)half_word(y,k)/2 != word) continue;
                if (y->settled == 3 && k < y->words) return 0;
                if (y->sampler) return 0;
                for (unsigned n = 0; n < 2; ++n) {
                    const Steps *s = n ? &p->main : a->steps;
                    for (uint32_t j = 0; j < s->count; ++j) for (unsigned m = 0; m < 3; ++m) {
                        const Read *q = s->items[j].in+m;
                        if (q->used && (lanes_read(q,y)>>k & 1 || (q->beside == y && q->beside_lane == k)) && (n || !marked[j])) return 0;
                    }
                }
            }
        }
    }
    return 1;
}
static int row_meets(const Assign *a, const uint8_t *marked, int at) {
    for (uint32_t i = 0; i < a->steps->count; ++i) for (unsigned m = 0; m < 3 && marked[i]; ++m) {
        const Read *q = a->steps->items[i].in+m;
        if (!q->used || !q->web || q->web->bank != BANK_SA || q->web->literal) continue;
        for (unsigned k = 0; k < 4; ++k) if (read_mask(q)>>k & 1 && half_word(q->web,k)/4 == at/2) return 1;
    }
    return 0;
}
/* The secondary program puts lanes of a uniform into consecutive registers for a selection. The first two come in front of the comparison
 * and the others behind it, or the other way round when the first ones take the register of what is compared or lie there already. A
 * computed condition comes first. The first two lanes of a uniform stay where they are, whereever the others go. */
static void arrange_row(Assign *a, Web *w) {
    Steps *s = a->steps;
    const Term *x = condition_of(w->term->chosen);
    Row r = {w,NEVER,NEVER,{0,0,0,0}};
    unsigned width = w->words;
    for (uint32_t i = 0; i < s->count; ++i) if (s->items[i].web == w) {
        if (s->items[i].op != MOP_MOVE || s->items[i].dual) return;
        if (s->items[i].mask == 3 && r.pair == NEVER) r.pair = i;
        else if (s->items[i].mask == (width == 3 ? 4 : 12) && r.last == NEVER) r.last = i;
        else return;
    }
    if (r.pair == NEVER || r.last == NEVER) return;
    const Read *pair = s->items[r.pair].in;
    Read *last = s->items[r.last].in;
    if (!pair->web || pair->web->bank != BANK_SA || pair->web->half || pair->lane[0] > LANE_W || pair->lane[1] > LANE_W) return;
    uint8_t lanes[4] = {pair->lane[0],pair->lane[1],last->lane[2],width > 3 ? last->lane[3] : LANE_X};
    for (unsigned l = 2; l < width && last->web == w; ++l) if (lanes[l] < 2) lanes[l] = pair->lane[lanes[l]]; else return;
    if ((last->web != pair->web && last->web != w) || lanes[2] > LANE_W || lanes[3] > LANE_W) return;
    int again = width > 3 && lanes[2] == lanes[0] && lanes[3] == lanes[1]; /* the second half is a copy of the first one */
    uint8_t *marked = cg_alloc(a->cg,s->count);
    if (!mark_condition(a,x,marked) || marked[r.pair] || marked[r.last]) return;
    for (unsigned l = 0; l < width; ++l) r.source[l] = half_word(pair->web,lanes[l])/2;
    int at = -1, above = -1, own = r.source[2]-2, apart = lanes[0] == LANE_X && lanes[1] == LANE_Y;
    int even = is_same(lanes,width);
    if (again) r.source[2] = r.source[3] = -1;
    if (apart) at = r.source[0];
    else if (width == 3 && !even && own >= pair->web->index && !(own & 1) && row_fits(a,&r,0,width,(unsigned)own,marked)) at = own;
    for (unsigned k = 0; at < 0 && k+width <= MAX_WORDS; k += 2) if (row_fits(a,&r,0,width,k,marked)) at = (int)k;
    if (apart && again) above = at;
    for (unsigned k = 0; apart && above < 0 && k+width-2 <= MAX_WORDS; k += 2) if (row_fits(a,&r,2,width,k,marked)) above = (int)k;
    if (at < 0 || (apart && above < 0)) return;
    if (!apart) above = at+2;
    uint32_t begin = NEVER, end = 0;
    for (uint32_t i = 0; i < s->count; ++i) if (marked[i]) {
        if (begin == NEVER) begin = i;
        end = i;
    }
    int stays = r.source[0] == at && r.source[1] == at+1;
    unsigned before = !term_is_mask(x) ? 0 : stays ? row_meets(a,marked,above) ? 0 : 12 : row_meets(a,marked,at) ? again || row_meets(a,marked,above) ? 0 : 12 : 3; /* the lanes in front of the comparison */
    if (r.source[2] == above && (width < 4 || r.source[3] == above+1) && before == 12) before = 0;
    if (!apart) { /* the second half is a copy of the first one if both are alike */
        last->web = again ? w : pair->web;
        for (unsigned l = 2; l < width; ++l) last->lane[l] = again ? (uint8_t)(l-2) : lanes[l];
    }
    Step moved[2] = {s->items[r.pair],s->items[r.last]};
    Step *old = cg_alloc(a->cg,s->count*sizeof(Step));
    memcpy(old,s->items,s->count*sizeof(Step));
    uint32_t n = 0;
    for (uint32_t i = 0; i < s->count; ++i) {
        if (i == begin) for (unsigned k = 0; k < 2; ++k) if (before & moved[k].mask) s->items[n++] = moved[k];
        if (i != r.pair && i != r.last) s->items[n++] = old[i];
        if (i == end) for (unsigned k = 0; k < 2; ++k) if (!(before & moved[k].mask)) s->items[n++] = moved[k];
    }
    w->index = (uint16_t)at;
    w->upper = (uint16_t)above;
    w->bank = w->upper_bank = BANK_SA;
    w->parted = (uint8_t)apart;
    w->placed = 1;
    w->settled = 3;
    if ((unsigned)above+width-2 > a->p->secondary_used) a->p->secondary_used = (unsigned)above+width-2;
    if ((unsigned)at+2 > a->p->secondary_used) a->p->secondary_used = (unsigned)at+2;
}
static void arrange_rows(Assign *a) {
    for (uint32_t i = 0; i < a->p->webs.count; ++i) {
        Web *w = a->p->webs.items[i];
        if (w->term && w->term->chosen && w->bank == BANK_NONE && w->words > 2) arrange_row(a,w);
    }
}

/* Whether only steps that write outputs read w. */
static int feeds_outputs(const Assign *a, const Web *w) {
    unsigned read = 0;
    for (uint32_t i = 0; i < a->steps->count; ++i) if (reads_web(a->steps->items+i,w)) {
        if (!a->steps->items[i].web || a->steps->items[i].web->bank != BANK_OUTPUT) return 0;
        ++read;
    }
    return read > 0;
}
static void place_numbers(Assign *a) {
    lead_copies(a);
    rename_numbers(a);
    find_pairs(a);
    for (uint32_t i = 0; i < a->p->webs.count && !a->p->cg->fragment && !a->secondary; ++i) { /* rows that no pair needs inside */
        Web *w = a->p->webs.items[i];
        if (w->bank == BANK_ANY && !w->placed && !w->home && w->words > 2 && w->term && w->term->kind == TERM_JOIN) w->bank = BANK_NONE;
    }
    check_neighbours(a,a->steps);
    place_scalars(a);
}
/* A product of two numbers that has to lie inside, such as a cube, takes its register when the operations have been joined and all other numbers
 * have theirs. When none is left it keeps the one from before. */
static void place_all(Assign *a) {
    LIST(Web *) late = {0};
    for (uint32_t i = 0; i < a->steps->count && !a->secondary && !a->p->cg->fragment; ++i) {
        Web *w = a->steps->items[i].web;
        if (!w || !w->term) continue;
        if (w->placed && w->bank == BANK_INTERNAL && w->words == 1 && !w->host && !w->phantom && !w->third && w->term->kind == TERM_MUL && w->term->width == 1 && !is_in_series(w->term) && feeds_outputs(a,w) && a->steps->items[i].mask == 1) *PUSH(a->cg,late) = w;
    }
    if (late.count) {
        uint32_t count = a->steps->count, webs = a->p->webs.count, n = 0;
        Step *steps = cg_alloc(a->cg,count*sizeof *steps);
        Web *state = cg_alloc(a->cg,webs*sizeof *state);
        memcpy(steps,a->steps->items,count*sizeof *steps);
        for (uint32_t i = 0; i < webs; ++i) state[i] = *a->p->webs.items[i];
        for (uint32_t i = 0; i < late.count; ++i) late.items[i]->placed = 0;
        place_numbers(a);
        while (n < late.count && place_inside(a,late.items[n])) ++n;
        int good = n == late.count && !reads_replaced(a);
        for (uint32_t i = 0; i < a->steps->count && good; ++i) for (n = 0; n < late.count && good; ++n) good = a->steps->items[i].web != late.items[n] || !(a->steps->items[i].dual || (i && a->steps->items[i-1].dual)); /* not when it is joined itself */
        for (uint32_t i = 0; i+1 < a->steps->count && good; ++i) good = !a->steps->items[i].dual || encodes(a,a->steps->items+i,a->steps->items+i+1,NULL,0,0);
        if (good) return;
        memcpy(a->steps->items,steps,count*sizeof *steps);
        a->steps->count = count;
        a->p->webs.count = webs;
        for (uint32_t i = 0; i < webs; ++i) *a->p->webs.items[i] = state[i];
        find_lives(a);
    }
    place_numbers(a);
}
/* Whether an output of a vertex program begins at this register. */
static int begins_output(const Program *p, unsigned at) {
    for (uint32_t i = 0; i < p->results.count; ++i) if (p->output_register[p->results.items[i].output] == at) return 1;
    return 0;
}
static int is_copy_to(const Instructions *code, uint32_t i, unsigned at) {
    const Instruction *x = code->items+i;
    for (uint32_t k = 0; k < i; ++k) if (code->items[k].dst.bank == x->src[0].bank && x->src[0].bank == BANK_PA && code->items[k].dst.index/2 == x->src[0].index/2) return 0; /* a computed value */
    return x->op == MOP_OR && x->dst.bank == BANK_OUTPUT && x->dst.index == at && x->dst.mask == 1 && !x->when && !x->dual && !(i && code->items[i-1].dual) && (x->src[0].bank == BANK_PA || x->src[0].bank == BANK_SA) && x->src[1].bank == BANK_IMMEDIATE;
}
/* The last lane of an output and the first one of the next output that are copied as integers to the registers of one pair are packed together where
 * the later copy stands. */
static void join_borders(const Program *p, Instructions *code) {
    for (uint32_t i = 0; i < code->count; ++i) for (uint32_t k = 0; k < code->count; ++k) {
        unsigned at = code->items[i].dst.index, last = i > k ? i : k, first = i > k ? k : i;
        int read = 0;
        if (at & 1 || !is_copy_to(code,i,at) || !is_copy_to(code,k,at+1) || !begins_output(p,at+1)) continue;
        for (uint32_t m = first+1; m < last; ++m) for (unsigned n = 0; n < 3; ++n) read |= code->items[m].src[n].bank == BANK_OUTPUT && code->items[m].src[n].index/2 == at/2;
        if (read) continue;
        Source a = code->items[i].src[0], b = code->items[k].src[0];
        Instruction *x = code->items+last;
        x->op = MOP_PACK;
        x->from = x->to = FORMAT_F32;
        x->dst.index = (uint16_t)at;
        x->dst.mask = 3;
        x->src[0] = a;
        x->src[1] = b;
        memset(x->src[0].lane,LANE_NONE,4);
        memset(x->src[1].lane,LANE_NONE,4);
        x->src[0].lane[0] = (uint8_t)(a.index & 1);
        x->src[0].lane[1] = (uint8_t)(2+(b.index & 1));
        x->src[1].lane[1] = (uint8_t)(b.index & 1);
        x->src[0].index = (uint16_t)(a.index & ~1u);
        x->src[1].index = (uint16_t)(b.index & ~1u);
        memmove(code->items+first,code->items+first+1,(code->count-first-1)*sizeof *code->items);
        --code->count;
        i = UINT32_MAX; /* from the front again */
        break;
    }
}
/* A constant that single numbers read as well takes its register when they take theirs. */
static void loosen_constants(Assign *a) {
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *s = a->steps->items+i;
        Web *w = s->web;
        unsigned numbers = 0;
        if (s->op != MOP_MOVE || !s->term || s->term->kind != TERM_LITERAL || s->term->width != 1 || !w || w->bank != BANK_INTERNAL || w->placed || s->mask != 1 || s->in[0].web) continue;
        for (uint32_t j = i+1; j < a->steps->count; ++j) for (unsigned k = 0; k < 3; ++k) numbers += a->steps->items[j].in[k].used && a->steps->items[j].in[k].web == w && !(a->steps->items[j].mask & (a->steps->items[j].mask-1));
        if (numbers) w->bank = BANK_ANY;
    }
}
/* A color that is built in the output register while something still reads what was in the target before has to be built elsewhere. */
static void keep_target(Assign *a) {
    Program *p = a->p;
    Web *color = NULL, *target = NULL;
    unsigned written = 0;
    int late = 0;
    for (uint32_t i = 0; i < p->webs.count; ++i) if (p->webs.items[i]->result) color = p->webs.items[i];
    for (uint32_t i = 0; i < p->terms.count; ++i) if (p->terms.items[i]->kind == TERM_INPUT && p->terms.items[i]->web && p->terms.items[i]->web->bank == BANK_OUTPUT) target = p->terms.items[i]->web;
    if (!color || !target || color == target || color->bank != BANK_OUTPUT) return;
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *x = a->steps->items+i;
        for (unsigned k = 0; k < 3; ++k) late |= x->in[k].used && x->in[k].web == target && read_mask(x->in+k) & written;
        if (x->web == color) written |= x->mask;
    }
    if (late) color->bank = BANK_NONE;
}
/* The color of a program that writes the form of its target lies in the output register, unless it is a texel or something still reads
 * there what was in the target before. Then a last instruction copies it. */
static void place_native(Assign *a) {
    Program *p = a->p;
    Web *color = NULL, *target = NULL;
    unsigned written = 0;
    int copies = 0;
    for (uint32_t i = 0; i < p->webs.count; ++i) if (p->webs.items[i]->result && p->webs.items[i]->used) color = p->webs.items[i];
    for (uint32_t i = 0; i < p->webs.count && !color; ++i) if (p->webs.items[i]->result) color = p->webs.items[i];
    if (color && color->bank == BANK_OUTPUT) { color->result = 0; color->placed = 1; return; }
    if (!color) cg_fail(p->cg,NULL,"this color is not supported");
    for (uint32_t i = 0; i < p->terms.count; ++i) {
        const Term *t = p->terms.items[i];
        if (t->kind != TERM_INPUT && t->kind != TERM_QUERY) continue;
        if (t->web && t->web->bank == BANK_OUTPUT) target = t->web;
        else copies |= t->web == color;
    }
    copies |= color == p->color && color != target;
    for (uint32_t i = 0; i < a->steps->count && target && target != color; ++i) {
        const Step *x = a->steps->items+i;
        for (unsigned k = 0; k < 3; ++k) copies |= x->in[k].used && x->in[k].web == target && read_mask(x->in+k) & written;
        if (x->web == color) written |= x->mask;
    }
    if (color == target) { color->result = 0; color->placed = 1; return; }
    if (!copies) {
        color->bank = BANK_OUTPUT;
        color->index = 0;
        color->result = 0;
        color->placed = 1;
        return;
    }
    Web *web = NEW(p->cg,Web);
    *PUSH(p->cg,p->webs) = web;
    web->bank = BANK_OUTPUT;
    web->words = 2;
    web->half = web->used = web->placed = 1;
    uint32_t last = a->steps->count ? a->steps->items[a->steps->count-1].time+1 : 1;
    Step *x = PUSH(p->cg,*a->steps);
    memset(x,0,sizeof *x);
    x->op = MOP_MOVE;
    x->to = x->from = FORMAT_F16;
    x->mask = 15;
    x->web = web;
    x->alone = 1;
    x->time = last;
    memset(x->rest,LANE_NONE,4);
    for (unsigned k = 0; k < 3; ++k) memset(x->in[k].lane,LANE_NONE,4);
    x->in[0].used = 1;
    x->in[0].web = color;
    for (unsigned l = 0; l < 4; ++l) x->in[0].lane[l] = (uint8_t)l;
}

void cg_assign(Program *p) {
    Assign early = {p,p->cg,&p->early,1,NULL,0,NULL,{{NULL,NULL,NULL}},0,0}, main = {p,p->cg,&p->main,0,NULL,0,NULL,{{NULL,NULL,NULL}},0,0};
    Assign *streams[2] = {&early,&main};
    for (unsigned n = 0; n < 2; ++n) {
        Assign *a = streams[n];
        if (n == 0 && !p->early.count) continue;
        for (uint32_t i = 0; i < p->webs.count && n; ++i) {
            Web *w = p->webs.items[i];
            if (!w->twin[0]) continue;
            unsigned lower = w->twin_at[0], upper = w->twin_at[1];
            w->index = (uint16_t)(web_origin(w->twin[0],lower)+(int)lower);
            w->upper = (uint16_t)(web_origin(w->twin[1],upper)+(int)upper);
            w->bank = (uint8_t)web_bank(w->twin[0],lower);
            w->upper_bank = (uint8_t)web_bank(w->twin[1],upper);
            w->parted = 1;
        }
        if (n && !p->cg->fragment) join_input_pairs(a);
        if (n && p->cg->fragment) loosen_constants(a);
        if (!n) arrange_rows(a);
        place_vectors(a);
        if (n && p->cg->fragment) split_results(a);
        release_varyings(a);
        for (uint32_t i = 0; i < a->steps->count && a->secondary && !a->p->cg->fragment; ++i) a->steps->items[i].alone = is_function(a->steps->items[i].op); /* functions of uniforms stand on their own there */
        for (uint32_t i = 0; i < a->steps->count; ++i) if (a->steps->items[i].web && !a->steps->items[i].web->written) a->steps->items[i].web->written = i+1;
        if (n && p->cg->native) keep_target(a);
        place_all(a);
        if (n && p->cg->native) place_native(a);
        place_unified(a,n ? BANK_PA : BANK_SA);
        drop_copies(a->steps);
        check_lookups(a);
        if (n && p->cg->fragment) note_last_lanes(a);
        if (reads_replaced(a)) cg_fail(a->cg,NULL,"internal error: an internal register is replaced before it is read");
        write_stream(a,n ? &p->main_code : &p->early_code);
        if (n && !p->cg->fragment) join_borders(p,&p->main_code);
    }
}
