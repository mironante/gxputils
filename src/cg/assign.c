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
} Assign;

static int reads_web(const Step *s, const Web *w) {
    for (unsigned k = 0; k < 3; ++k) if (s->in[k].used && s->in[k].web == w) return 1;
    return 0;
}
static int is_function(unsigned op) { return op >= MOP_RCP && op <= MOP_EXP; }
static unsigned lane_count(unsigned mask) { return (mask & 1)+(mask>>1 & 1)+(mask>>2 & 1)+(mask>>3 & 1); }
static int is_inside(const Web *w) { return w && w->bank == BANK_INTERNAL; }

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
    if (!a->secondary) return;
    /* What the main program reads stays. */
    for (uint32_t i = 0; i < a->p->main.count; ++i) for (unsigned k = 0; k < 3; ++k) {
        const Read *r = a->p->main.items[i].in+k;
        if (r->used && r->web) r->web->dies = NEVER;
    }
}

static int overlap(const Web *a, const Web *b) { return (a->born < b->dies && b->born < a->dies) || a->born == b->born; }

/* Internal registers that w cannot take. */
static unsigned taken_inside(const Assign *a, const Web *w) {
    unsigned taken = 0;
    for (uint32_t k = 0; k < a->p->webs.count; ++k) {
        const Web *x = a->p->webs.items[k];
        if (x != w && x->used && x->placed && is_inside(x) && overlap(w,x)) taken |= 1u<<x->index;
    }
    return taken;
}
static int place_inside(const Assign *a, Web *w) {
    unsigned taken = taken_inside(a,w), r = 0;
    while (taken>>r & 1) ++r;
    if (w->host && w->host->placed && is_inside(w->host)) r = w->host->index;
    if (r > 2) return 0;
    w->bank = BANK_INTERNAL;
    w->index = (uint16_t)r;
    w->placed = 1;
    return 1;
}

/* A half value in unified registers keeps an internal one from the vectors. */
static int is_shadow(const Web *w) {
    if (w && w->phantom) return !w->placed;
    if (w && w->term && w->term->ahead == 1 && w->bank == BANK_ANY && !w->half && !w->result && !w->placed) return 1;
    if (w && w->bank == BANK_ANY && !w->half && !w->result && !w->placed && w->term && term_is_choice(w->term) && w->term->width == 1 && !w->term->alone_at) return 1;
    if (w && w->term && w->term->bytes) return 0;
    if (w && w->term && (w->term->doubled || w->term->shadow) && w->bank != BANK_INTERNAL && !w->half && !w->result && !w->placed) return 1;
    if (w && w->bank == BANK_ANY && !w->half && w->words == 2 && w->term && term_is_mask(w->term) && !w->result && !w->placed) return 1;
    return w && !w->result && !w->placed && !(w->term && w->term->stored) && ((w->half && (w->bank == BANK_NONE || w->bank == BANK_ANY)) || (!w->half && w->bank == BANK_NONE && w->words >= 2 && w->term && !term_is_leaf(w->term) && w->term->kind != TERM_JOIN));
}
/* The step that brings the value of step i to the lane of a selection. Other lanes of the color may be computed in between. */
static Step *lane_copy(const Assign *a, uint32_t i) {
    const Web *w = a->steps->items[i].web;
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
static void place_vectors(Assign *a) {
    LIST(Web *) shadows = {0};
    LIST(uint8_t) banks = {0};
    LIST(Web *) own = {0};
    LIST(uint8_t) before = {0};
    find_lives(a);
again:
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        Web *w = a->steps->items[i].web;
        Step *copy = a->p->cg->fragment ? lane_copy(a,i) : NULL;
        if (copy) { /* its register is chosen as if it followed at once */
            copy->web->born = w->born;
            *PUSH(a->cg,own) = copy->web;
            *PUSH(a->cg,before) = copy->web->bank;
            if (!place_inside(a,copy->web)) cg_fail(a->cg,NULL,"the expression needs too many registers");
            if (is_shadow(w) && w->bank == BANK_ANY && w->term && term_is_mask(w->term)) continue; /* both share it */
        }
        if (is_shadow(w)) {
            uint8_t bank = w->bank;
            if (place_inside(a,w)) { *PUSH(a->cg,shadows) = w; *PUSH(a->cg,banks) = bank; }
        }
        else if (is_inside(w) && !w->placed) {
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
            for (uint32_t k = 0; k < shadows.count && !good; ++k) if (shadows.items[k]->placed && shadows.items[k]->term->ahead == 1 && overlap(w,shadows.items[k])) { /* once more without it */
                ((Term *)shadows.items[k]->term)->ahead = 2;
                for (uint32_t m = 0; m < shadows.count; ++m) { shadows.items[m]->bank = banks.items[m]; shadows.items[m]->index = 0; shadows.items[m]->placed = 0; }
                for (uint32_t m = 0; m < own.count; ++m) { own.items[m]->bank = before.items[m]; own.items[m]->index = 0; own.items[m]->placed = 0; }
                shadows.count = banks.count = own.count = before.count = 0;
                goto again;
            }
            for (uint32_t k = 0; k < shadows.count && !good; ++k) if (overlap(w,shadows.items[k])) { /* the half gives way */
                shadows.items[k]->bank = banks.items[k];
                shadows.items[k]->placed = 0;
                good = place_inside(a,w);
            }
            if (!good) cg_fail(a->cg,NULL,"the expression needs too many registers");
        }
    }
    for (uint32_t i = 0; i < shadows.count; ++i) {
        shadows.items[i]->bank = banks.items[i];
        shadows.items[i]->index = shadows.items[i]->placed = 0;
    }
    drop_phantoms(a->steps);
    drop_hosted(a->steps);
    find_lives(a);
}

/* Pairs -------------------------------------------------------------------- */

/* Halves that stay in unified registers. */
static int is_soft(const Web *w) { return w && w->half && w->bank != BANK_INTERNAL && w->bank != BANK_ANY; }
static unsigned lowest_lane(unsigned mask) { unsigned l = 0; while (l < 3 && !(mask>>l & 1)) ++l; return l; }
static int can_pair(const Step *s) {
    if (s->when || s->edge || s->single || s->to == FORMAT_F16 || s->from == FORMAT_F16 || (is_function(s->op) && s->to != s->from)) return 0;
    if (s->op == MOP_DOT && s->detail == 3 && s->padded) return 0; /* two lanes */
    if (s->op != MOP_MUL && s->op != MOP_ADD && s->op != MOP_MAD && s->op != MOP_MOVE && s->op != MOP_DOT && !is_function(s->op)) return 0;
    for (unsigned k = 0; k < 3; ++k) if (s->in[k].used && (!s->in[k].web || is_soft(s->in[k].web))) return 0;
    return !is_soft(s->web);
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
static void complete_pair(Assign *a, const Step *const *step, Instruction *pair) {
    for (unsigned lanes = 2; lanes <= 4 && !cg_encodes(a->cg,pair,a->secondary); ++lanes) for (unsigned k = 0; k < 2; ++k) {
        Instruction *x = pair+k;
        if (x->op == MOP_MOVE && x->dst.bank == BANK_INTERNAL && x->dst.mask == 2 && !(step[k]->web->lanes & ~2u)) { /* a constant in the second lane */
            memset(x->src[0].lane,x->src[0].lane[1],4);
            x->dst.mask = 7;
            continue;
        }
        unsigned last = lanes-2, from = x->src[0].lane[last];
        if (x->op != MOP_MOVE || x->dst.bank != BANK_INTERNAL || x->dst.mask != (1u<<(lanes-1))-1 || from > LANE_W || (step[k]->web->lanes & ~(unsigned)step[k]->mask)) continue;
        x->src[0].lane[lanes-1] = (uint8_t)(!last || from == x->src[0].lane[last-1] || from == LANE_W ? from : from+1);
        x->dst.mask = (uint8_t)((1u<<lanes)-1);
    }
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
        if (pair[1-n].op != MOP_MUL && pair[1-n].op != MOP_ADD && pair[1-n].op != MOP_MAD) continue;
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
        fixed[i]->bank = k < count ? (outside>>k & 1 ? BANK_TEMP : BANK_INTERNAL) : bank[i] == BANK_NONE ? BANK_TEMP : bank[i];
        fixed[i]->index = fixed[i]->bank == BANK_INTERNAL ? 2 : 0;
    }
    Instruction pair[2] = {cg_form(x,1),cg_form(y,1)};
    pair[0].dual = 1;
    for (unsigned i = n; i-- > 0;) { fixed[i]->bank = bank[i]; fixed[i]->index = index[i]; }
    if (a->p->cg->fragment) complete_pair(a,s,pair);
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
static int joined(Assign *a, const Step *x, const Step *y, Pair *out) {
    if (!can_pair(x) || !can_pair(y) || (is_function(x->op) && is_function(y->op)) || is_upper_half(x) || is_upper_half(y) || overloads(x,y)) return 0;
    if (!is_inside(x->web) && !is_inside(y->web) && x->web->bank != BANK_ANY && y->web->bank != BANK_ANY) return 0;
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
                half = half || (outside>>k & 1 && loose[k]->row); /* a pair does not write a unified vector lane by lane */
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
static int blocks_pair(const Step *a, const Step *b) {
    if (a->op == MOP_MOVE && b->op == MOP_MOVE) return 1;
    if (a->web && b->web && cells_meet(a->web,a->mask,b->web,b->mask)) return 1;
    for (unsigned k = 0; k < 3; ++k) if (a->web && b->in[k].used && b->in[k].web && cells_meet(a->web,a->mask,b->in[k].web,a->web == b->in[k].web ? 15 : read_mask(b->in+k))) return 1;
    return 0;
}
static int is_part(const Step *s) { return s->web && lane_count(s->web->lanes) > lane_count(s->mask); }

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
        unsigned readers = 0;
        for (uint32_t k = 0; k < s->count && good; ++k) {
            const Step *x = s->items+k;
            if (x->web == w) good = is_function(x->op) && !(x->mask & (x->mask-1));
            for (unsigned n = 0; n < 3 && good; ++n) if (x->in[n].used && x->in[n].web == w) { ++readers; good = is_function(x->op) && !(x->mask & (x->mask-1)); }
        }
        if (w && !good && is_function(s->items[i].op) && w->bank == BANK_NONE && w->lanes == 15 && !w->half && !w->result && !w->home && !w->over && !(s->items[i].mask & (s->items[i].mask-1))) w->either = w->row = 1;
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
    if (x->op != MOP_MOVE || !x->term || x->term->kind != TERM_LITERAL || x->term->width != 1 || x->in[0].web || !x->web || !is_inside(x->web) || x->mask & (x->mask-1) || !x->term->bits[0]) return 0;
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
/* The result of a step that moves up to another one leaves the registers of its operands alone. */
static int place_beside(const Assign *a, const Step *s, uint32_t time) {
    unsigned longer = 0;
    for (unsigned k = 0; k < 3; ++k) if (s->in[k].used && is_inside(s->in[k].web) && s->in[k].web->dies == time) { ++s->in[k].web->dies; longer |= 1u<<k; }
    int good = place_inside(a,s->web);
    for (unsigned k = 0; k < 3; ++k) if (longer>>k & 1) --s->in[k].web->dies;
    return good;
}
/* Joins every step with one of the next steps, which moves up, or else moves down to it. */
static void find_pairs(Assign *a) {
    Steps *s = a->steps;
    for (uint32_t i = 0; i < a->p->webs.count; ++i) if (!is_inside(a->p->webs.items[i]) || !a->p->webs.items[i]->lanes) a->p->webs.items[i]->lanes = 0;
    for (uint32_t i = 0; i < s->count; ++i) if (s->items[i].web) s->items[i].web->lanes |= s->items[i].mask;
    Step *saved = cg_alloc(a->cg,(s->count+1)*sizeof *saved);
    for (uint32_t n = 0; n < s->count; ++n) {
        int found = 0;
        Web pool;
        Step load;
        int loads = from_pool(a,s->items+n,&pool,&load);
        if (!can_pair(loads ? &load : s->items+n) || is_matrix(s,n)) continue;
        for (int down = 0; down < 2 && !found; ++down) {
            for (uint32_t m = n+1, seen = 0; m < s->count && seen < WINDOW && !found; ++m) {
                if (s->items[m].op == MOP_SAMPLE || s->items[m].op == MOP_KILL) break; /* internal registers do not outlast it */
                if (s->items[m].dual) { ++m; ++seen; continue; }
                if (s->items[m].kept && !is_inside(s->items[m].in[0].web)) continue;
                ++seen;
                Pair pair;
                const Step *x = loads ? &load : s->items+n, *y = s->items+m;
                Step other;
                if (!loads && from_pool(a,y,&pool,&other)) y = &other;
                Step wide = *x, moved = *y;
                int reuses = !down && reuses_lane(s,n,m,y);
                if (reuses) { wide.mask = 7; x = &wide; }
                if (blocks_pair(x,y) || is_matrix(s,m) || !joined(a,x,y,&pair)) continue;
                int blocked = down && is_part(x);
                for (uint32_t z = n+1; z < m && !blocked && !reuses; ++z) blocked = down ? depends(x,s->items+z) : depends(s->items+z,y);
                if (blocked) continue;
                memcpy(saved,s->items,s->count*sizeof *saved);
                uint32_t first = n;
                if (down) { move_step(s,n,m-1); first = m-1; }
                else move_step(s,m,n+1);
                s->items[first] = pair.first;
                s->items[first+1] = pair.second;
                s->items[first].dual = 1;
                find_lives(a);
                unsigned done = 0;
                while (done < pair.count && ((!down && pair.inside[done] == moved.web && place_beside(a,&moved,s->items[first].time)) || place_inside(a,pair.inside[done]))) ++done;
                if (done == pair.count && (loads || y == &other)) { /* the constant is better loaded from the pool */
                    const Step *z = loads ? &load : &other;
                    if (z->op == MOP_MOVE) a->cg->hints.pool[a->cg->hints.pooled++] = z->term->bits[0];
                    else a->cg->hints.joins[a->cg->hints.joined++] = term_key(z->term);
                    cg_retry(a->cg);
                }
                if (done == pair.count) {
                    /* The second result goes to a unified register unless it has to be internal. */
                    if (pair.second.web->bank == BANK_ANY) settle(pair.second.web);
                    found = 1+down;
                    continue;
                }
                while (done-- > 0) { pair.inside[done]->bank = pair.inside[done]->either ? BANK_NONE : BANK_ANY; pair.inside[done]->placed = 0; }
                memcpy(s->items,saved,s->count*sizeof *saved);
            }
        }
        if (found == 1) ++n;
        else if (found == 2) --n;
    }
    find_lives(a);
}

/* Single lanes ------------------------------------------------------------- */

typedef struct { Web *web; uint32_t special, degree; } Scalar;

/* Values that read an input for its only reader come first, then those with few neighbours. The rest goes to unified registers. */
static void place_scalars(Assign *a) {
    LIST(Scalar) list = {0};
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
    if (a->steps->count && a->steps->items[0].web && a->steps->items[0].web->bank == BANK_ANY && !a->steps->items[0].dual) a->steps->items[0].web->bank = BANK_NONE;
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
        if (!place_inside(a,best->web)) best->web->bank = BANK_NONE;
    }
}

/* Unified registers -------------------------------------------------------- */

typedef struct { uint32_t born[4], dies[4]; unsigned read; } Span;
/* The parts of a copy with modifiers read and write at once. */
static uint32_t copy_edge(const Assign *a, uint32_t i, int last) {
    const Step *s = a->steps->items;
    if (!s[i].single || !s[i].term) return i;
    if (last) while (i+1 < a->steps->count && s[i+1].single && s[i+1].term == s[i].term) ++i;
    else while (i > 0 && s[i-1].single && s[i-1].term == s[i].term) --i;
    return i;
}
/* The lane that the second half of a swapped pair reads after the first half has been written. */
static unsigned late_lane(const Assign *a, const Step *x) {
    if (!a->secondary || x->op != MOP_MOVE) return LANE_NONE;
    for (unsigned l = 0; l < 4; l += 2) if (x->mask == 3u<<l && x->in[0].lane[l+1] <= LANE_W && x->in[0].lane[l] == x->in[0].lane[l+1]+1 && !(x->in[0].lane[l+1] & 1)) return x->in[0].lane[l+1];
    return LANE_NONE;
}
/* Whether only selections and their conditions read a literal. */
static int is_chosen(const Assign *a, const Web *w) {
    int found = 0;
    for (uint32_t i = 0; i < a->steps->count; ++i) for (unsigned k = 0; k < 3; ++k) {
        const Step *x = a->steps->items+i;
        if (!x->in[k].used || x->in[k].web != w) continue;
        if (x->op != MOP_TEST && x->op != MOP_CHOOSE) return 0;
        found = 1;
    }
    return found;
}
static Span lane_span(const Assign *a, const Web *w) {
    Span s;
    s.read = 0;
    for (unsigned l = 0; l < 4; ++l) { s.born[l] = NEVER; s.dies[l] = 0; }
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        const Step *x = a->steps->items+i;
        if (x->web == w) for (unsigned l = 0; l < 4; ++l) if (x->mask>>l & 1) {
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
            int filled = a->secondary && !w->bank && x->term && x->term->kind == TERM_ONE && !x->term->half; /* a computed value beside constants */
            uint32_t end = x->single && (filled || x->apart || edge != copy_edge(a,i,0)) ? a->steps->items[edge].time+1 : x->time;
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
        for (uint32_t k = 0; x->web && x->web->settled && k < a->steps->count; ++k) arranges |= a->steps->items[k].web == x->web && a->steps->items[k].in[0].web == w;
        if (arranges) for (unsigned l = 0; l < 4; ++l) if (s.read>>l & 1 && s.dies[l] < x->time+1) s.dies[l] = x->time+1;
    }
    if (a->secondary && w->bank == BANK_SA && !w->literal && !w->half) for (uint32_t i = 0; i < a->steps->count; ++i) { /* nor is a uniform whose sign changes in a copy */
        const Step *x = a->steps->items+i;
        if (!x->term || x->term->kind != TERM_ONE || x->term->half || x->op != MOP_MUL) continue;
        int kept = !x->in[0].absolute && !x->in[1].absolute;
        for (uint32_t k = 0; k < x->term->users.count && !kept; ++k) { /* unless a selection compares its size */
            const Term *y = x->term->users.items[k];
            kept = y->kind == TERM_TEST || (term_is_choice(y) && (y->in[1].of == x->term || y->in[2].of == x->term));
        }
        if (!kept) continue;
        for (unsigned k = 0; k < 2; ++k) if (x->in[k].used && x->in[k].web == w && (x->in[k].negative || x->in[k].absolute))
            for (unsigned l = 0; l < 4; ++l) if (read_mask(x->in+k)>>l & 1) s.dies[l] = NEVER;
    }
    if (a->secondary && (w->sampler || (w->literal && w->half && !is_chosen(a,w) && a->p->cg->fragment))) for (unsigned l = 0; l < 4; ++l) if (s.read>>l & 1) s.dies[l] = NEVER; /* literals of halves are not overwritten */
    if (a->secondary) for (uint32_t i = 0; i < a->p->main.count; ++i) for (unsigned k = 0; k < 3; ++k) {
        const Read *r = a->p->main.items[i].in+k;
        if (r->used && r->web == w) for (unsigned l = 0; l < 4; ++l) if (read_mask(r)>>l & 1) s.dies[l] = NEVER;
    }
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
    return 1;
}

typedef struct { uint32_t born, dies; } Life;
typedef struct { Life life[2][24]; unsigned count[2]; } Word; /* of its two halves */
typedef struct {
    Assign *a;
    Word *file[3];      /* the registers of the inputs or uniforms, those of the outputs before they are written, and temporaries */
    unsigned bank, words, outputs;
} Registers;

static int is_word_free(const Word *x, const Web *w, const Span *s, unsigned k, int there) {
    for (unsigned c = 0; c < 2; ++c) {
        unsigned l = cell(w,k,c);
        if (s->born[l] == NEVER) continue;
        if (x->count[c] == COUNT(x->life[c])) return 0;
        for (unsigned i = 0; i < x->count[c]; ++i) if (x->life[c][i].dies > s->born[l] && s->dies[l] > x->life[c][i].born && !(there && !x->life[c][i].born)) return 0;
    }
    return 1;
}
/* Whether lane k of w is a copy of the uniform in this register. */
static int is_there(const Assign *a, const Web *w, unsigned k, unsigned at) {
    const Step *copy = NULL;
    int spread = w->term && w->term->spread, pair = w->words == 2 && !spread && w->term && w->term->kind == TERM_JOIN;
    if (!a->secondary || w->half || (w->words != 1 && !spread && !pair)) return 0;
    for (uint32_t i = 0; i < a->steps->count && !(spread && copy); ++i) if (a->steps->items[i].web == w && (!pair || a->steps->items[i].mask>>k & 1)) { if (copy) return 0; copy = a->steps->items+i; }
    if (spread && !(copy->mask>>k & 1)) return 0;
    if (!copy || (copy->op != MOP_MOVE && !(pair && copy->op == MOP_OR)) || copy->dual) return 0;
    const Read *r = copy->in;
    return r->web && r->web->bank == BANK_SA && !r->web->half && !r->web->placed && !r->negative && !r->absolute && r->lane[k] <= LANE_W && (unsigned)r->web->index+r->lane[k] == at;
}
static void occupy_half(Word *x, unsigned c, uint32_t born, uint32_t dies) { if (x->count[c] < COUNT(x->life[c])) x->life[c][x->count[c]++] = (Life){born,dies}; }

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
                for (unsigned l = 0; r->used && r->web == y && l < 4; ++l) if (read_mask(r)>>l & 1 && y->index+l >= at && y->index+l < at+2) return 0;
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
static void place_lanes(Registers *r, Web *w, unsigned first, unsigned count) {
    Assign *a = r->a;
    Span s = lane_span(a,w);
    int there = w->settled ? stays(a,w,first,count) : -1;
    int loose = count == 1 && a->p->cg->fragment && !w->half && !w->even && !w->parted; /* results of the scalar unit lie in any word */
    for (uint32_t i = 0; i < a->steps->count && loose; ++i) {
        const Step *x = a->steps->items+i;
        if (x->web == w) loose = is_function(x->op) || ((x->dual || (i && x[-1].dual)) && (x->op == MOP_MUL || x->op == MOP_ADD || x->op == MOP_MAD));
    }
    if (there >= 0) {
        for (unsigned k = 0; k < count; ++k) for (unsigned c = 0; c < 2; ++c) if (s.born[first+k] != NEVER) occupy_half(r->file[0]+there+k,c,s.born[first+k],NEVER);
        if (first) { w->upper = (uint16_t)there; w->upper_bank = (uint8_t)r->bank; }
        else { w->index = (uint16_t)there; w->bank = (uint8_t)r->bank; }
        w->placed = 1;
        if (a->secondary && there+count > a->p->secondary_used) a->p->secondary_used = (unsigned)there+count;
        return;
    }
    for (unsigned f = 0; f < 3; ++f) {
        unsigned limit = f == 1 ? r->outputs : f || a->secondary ? MAX_WORDS : r->words;
        for (unsigned at = 0; at+count <= limit; at += loose ? 1 : 2) {
            int good = 1;
            for (unsigned k = 0; k < count && good; ++k) good = is_word_free(r->file[f]+at+k,w,&s,first+k,!f && is_there(a,w,first+k,at+k));
            if (good && !f && a->secondary && count == 4 && !w->half && a->p->cg->fragment) good = !reads_upper(a,w,at+2);
            if (!good) continue;
            for (unsigned k = 0; k < count; ++k) for (unsigned c = 0; c < 2; ++c) {
                unsigned l = cell(w,first+k,c);
                if (s.born[l] != NEVER) occupy_half(r->file[f]+at+k,c,s.born[l],s.dies[l]);
            }
            unsigned bank = f == 2 ? BANK_TEMP : f ? BANK_OUTPUT : r->bank;
            if (first) { w->upper = (uint16_t)at; w->upper_bank = (uint8_t)bank; }
            else { w->index = (uint16_t)at; w->bank = (uint8_t)bank; }
            w->placed = 1;
            if (f == 2 && at+count > a->p->temporaries) a->p->temporaries = at+count;
            if (a->secondary && at+count > a->p->secondary_used) a->p->secondary_used = at+count;
            return;
        }
    }
    cg_fail(a->cg,NULL,"the program needs too many registers");
}

static uint32_t first_write(const Assign *a, const Web *w, unsigned lanes) {
    for (uint32_t i = 0; i < a->steps->count; ++i) if (a->steps->items[i].web == w && a->steps->items[i].mask & lanes) return i;
    return NEVER;
}
/* A coordinate that has other readers too. */
static int is_coordinate(const Assign *a, const Web *w) {
    unsigned samples = 0, readers = 0;
    for (uint32_t i = 0; i < a->steps->count; ++i) for (unsigned k = 0; k < 3; ++k) {
        const Step *x = a->steps->items+i;
        if (!x->in[k].used || x->in[k].web != w) continue;
        ++readers;
        samples += x->op == MOP_SAMPLE && !k;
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
                for (unsigned c = 0; c < 2; ++c) occupy_half(r->file[f]+at+k,c,span[k].born[0],span[k].dies[0]);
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
static void place_webs(Registers *r) {
    Assign *a = r->a;
    unsigned bank = r->bank;
    LIST(Web *) list = {0};
    Web *color = NULL;
    for (uint32_t i = 0; i < a->p->webs.count; ++i) {
        Web *w = a->p->webs.items[i];
        if (w->bank == BANK_OUTPUT && !a->secondary) {
            Span s = lane_span(a,w);
            for (unsigned l = 0; l < w->words; ++l) {
                if (s.born[l] == NEVER || w->index+l >= MAX_WORDS) continue;
                for (unsigned c = 0; c < 2; ++c) occupy_half(r->file[1]+w->index+l,c,s.born[l],NEVER);
                if (w->index+l+1 > r->outputs) r->outputs = w->index+l+1;
            }
        }
        if (w->bank != bank) continue;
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
            for (unsigned c = 0; c < 2; ++c) if (s.dies[cell(w,l,c)]) occupy_half(x,c,0,s.dies[cell(w,l,c)]);
        }
    }
    for (unsigned k = 0; a->secondary && k < a->p->reserved_words; ++k) for (unsigned c = 0; c < 2; ++c) occupy_half(r->file[0]+a->p->uniform_words+k,c,0,NEVER);
    if (color) check_color(a,color);
    if (color) { /* the result takes the first registers that are free, behind the inputs if need be */
        Span s = lane_span(a,color);
        unsigned at = 0;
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
        for (unsigned l = 0; l < 4; ++l) if (s.born[l] != NEVER) occupy_half(r->file[0]+at+l/2,l & 1,s.born[l],NEVER);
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
        w->parted = (uint8_t)is_separable(a,w);
        *PUSH(a->cg,list) = w;
    }
    int samples = 0;
    for (uint32_t i = 0; i < a->steps->count; ++i) samples = samples || a->steps->items[i].op == MOP_SAMPLE;
    if ((samples || a->p->cg->fragment) && !a->secondary) { /* every part on its own, the last one first */
        for (uint32_t i = list.count; i-- > 0;) if (!list.items[i]->parted && is_coordinate(a,list.items[i])) { place_lanes(r,list.items[i],0,list.items[i]->words); list.items[i]->chained = 2; }
        for (uint32_t i = a->steps->count; i-- > 0;) {
            Web *w = a->steps->items[i].web;
            unsigned mask = a->steps->items[i].mask;
            if (!w || w->bank != BANK_NONE || !w->listed || w->chained || (!samples && w->term && w->term->bytes)) continue;
            for (unsigned part = 0; part < 2; ++part) {
                if (w->parted ? !(mask & (part ? 3u : 12u)) || first_write(a,w,part ? 3 : 12) != i : part || first_write(a,w,15) != i) continue;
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
    for (uint32_t i = list.count; i-- > 0;) if (list.items[i]->parted) place_lanes(r,list.items[i],2,list.items[i]->words-2u);
    for (uint32_t i = list.count; i-- > 0;) if (!list.items[i]->parted && !list.items[i]->chained && is_coordinate(a,list.items[i])) { place_lanes(r,list.items[i],0,list.items[i]->words); list.items[i]->chained = 2; }
    for (uint32_t i = list.count; i-- > 0;) {
        Web *w = list.items[i];
        if (!w->parted && !w->chained && !w->copied && !(w->term && w->term->bytes)) place_lanes(r,w,0,w->words);
    }
    for (uint32_t i = list.count; i-- > 0;) { /* the masks of single lanes take what the values leave */
        Web *w = list.items[i];
        if (!w->parted && !w->chained && w->term && w->term->bytes) place_lanes(r,w,0,w->words);
    }
    for (uint32_t i = 0; i < list.count; ++i) if (list.items[i]->parted) place_lanes(r,list.items[i],0,2);
    for (uint32_t i = list.count; i-- > 0;) if (list.items[i]->chained == 1) place_lanes(r,list.items[i],0,list.items[i]->words);
    for (uint32_t i = 0; i < list.count; ++i) if (list.items[i]->copied) place_lanes(r,list.items[i],0,list.items[i]->words);
}
/* The copy of a half writes the other half of the word as well when nothing lies there. */
static void fill_copies(Registers *r) {
    Assign *a = r->a;
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        Step *x = a->steps->items+i;
        Web *w = x->web;
        if (!x->term || x->term->moves != 1 || x->op != MOP_MOVE || x->mask & (x->mask-1) || !w || !w->half || !w->placed) continue;
        unsigned l = x->mask == 1 ? 0 : x->mask == 2 ? 1 : x->mask == 4 ? 2 : 3, m = l^1;
        Span s = lane_span(a,w);
        s.born[m] = s.born[l];
        s.dies[m] = s.dies[l];
        s.born[l] = NEVER;
        Word *word = r->file[w->bank == BANK_TEMP ? 2 : 0]+w->index+l/2;
        if (!is_word_free(word,w,&s,l/2,0)) continue;
        occupy_half(word,m & 1,s.born[m],s.dies[m]);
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
        if (same) continue;
        s->items[n++] = *x;
        Step *y = s->items+n-1; /* the two halves of a register are copied as an integer */
        if (y->op != MOP_MOVE || y->dual || !is_soft(y->web) || !is_soft(y->in[0].web) || y->in[0].negative || y->in[0].absolute) continue;
        for (unsigned l = 0; l < 4; l += 2)
            if (y->mask == 3u<<l && !(y->term && (y->term->typed || (y->term->sparse && y->term->moves != 2))) && !y->in[0].web->literal && (!l || y->in[0].web->bank != BANK_SA) && !(y->in[0].lane[l] & 1) && y->in[0].lane[l] < LANE_W && y->in[0].lane[l+1] == y->in[0].lane[l]+1) y->op = MOP_OR;
    }
    s->count = n;
}


/* Dot products into successive lanes name the register of the first one. */
static void join_rows(Steps *s) {
    unsigned last = 0;
    int step = 0; /* between the rows, equal in a whole run */
    const Step *y = NULL;
    for (uint32_t i = 0; i < s->count; ++i) {
        Step *x = s->items+i;
        if (x->op != MOP_DOT || is_inside(x->web) || x->dual || (i && s->items[i-1].dual)) { y = NULL; continue; }
        unsigned lane = lowest_lane(x->mask), word = (unsigned)(web_origin(x->web,lane)+(int)lane);
        int follows = y && y->base && web_bank(y->web,lowest_lane(y->mask)) == web_bank(x->web,lane) && word == last+1 && word < y->base+(x->detail == 4 ? 3u : 2u) && y->in[1].web == x->in[1].web &&
                      !memcmp(y->in[0].lane,x->in[0].lane,4) && !memcmp(y->in[1].lane,x->in[1].lane,4);
        if (follows && y->in[0].web && x->in[0].web) {
            int now = (int)x->in[0].web->index-(int)y->in[0].web->index;
            if (word > y->base && step && now != step) follows = 0;
            step = follows ? now : 0;
        } else step = 0;
        x->base = follows ? y->base : word & 1 ? 0 : (uint16_t)(word+1);
        last = word;
        y = x;
    }
}

/* An exponent beside a copy of four lanes is written to all lanes when it is read as a vector. */
static void fill_exponents(Steps *s) {
    for (uint32_t i = 0; i+1 < s->count; ++i) {
        const Step *x = s->items+i;
        Step *y = s->items+i+1;
        if (!x->dual || x->mask != 15 || !(x->op == MOP_MOVE ? y->op == MOP_EXP : ((x->op == MOP_MUL || x->op == MOP_MAD) && is_function(y->op)) || ((x->op == MOP_MUL || x->op == MOP_ADD || x->op == MOP_MAD) && y->op == MOP_MOVE)) || (y->mask != 1 && y->op != MOP_MOVE) || y->mask & (y->mask-1) || !is_inside(y->web)) continue;
        unsigned lane = lowest_lane(y->mask);
        int vector = !lane || y->web->lanes == y->mask;
        for (uint32_t k = 0; k <= i && vector; ++k) vector = s->items[k].web != y->web; /* lanes that are there already stay */
        for (uint32_t k = i+2; k < s->count && vector; ++k) {
            const Step *z = s->items+k;
            if (y->web->half) { /* read as a float */
                if (!reads_web(z,y->web)) continue;
                vector = z->to != FORMAT_F16;
                break;
            }
            if (z->web == y->web) break;
            for (unsigned n = 0; n < 3; ++n) if (z->in[n].used && z->in[n].web == y->web) for (unsigned l = 0; l < 4; ++l) vector = vector && z->in[n].lane[l] == lane;
        }
        if (vector) y->mask = 15;
        if (vector && y->op == MOP_MOVE) memset(y->in[0].lane,y->in[0].lane[lane],4);
    }
}

/* Registers of floats and of halves are not exchanged. */
static int is_mixed(const Step *s) {
    if (s->op == MOP_OR || s->op == MOP_NOP || s->op == MOP_SAMPLE || s->op == MOP_KILL || s->op == MOP_TEST) return 0;
    if (s->web && !is_inside(s->web) && (s->to == FORMAT_F16) != s->web->half) return 1;
    for (unsigned k = 0; k < 3; ++k) {
        const Web *w = s->in[k].used ? s->in[k].web : NULL;
        if (w && !is_inside(w) && (s->from == FORMAT_F16) != w->half) return 1;
    }
    return 0;
}

/* A function reads and writes either format, whichever its registers have. */
static int is_half_word(const Web *w) { return w && w->half && !is_inside(w); }
static void write_stream(Assign *a, Instructions *out) {
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        Step *x = a->steps->items+i;
        if (!is_function(x->op)) continue;
        x->from = is_half_word(x->in[0].web) ? FORMAT_F16 : FORMAT_F32;
        x->to = is_half_word(x->web) ? FORMAT_F16 : FORMAT_F32;
    }
    for (uint32_t i = 0; i < a->steps->count; ++i) if (is_mixed(a->steps->items+i)) cg_fail(a->cg,NULL,"a value of this precision is not supported here");
    join_rows(a->steps);
    if (a->p->cg->fragment) fill_exponents(a->steps);
    for (uint32_t i = 0; i < a->steps->count; ++i) {
        int paired = a->steps->items[i].dual || (i && a->steps->items[i-1].dual);
        if (a->steps->items[i].op == MOP_OR && !a->steps->items[i].in[0].web) cg_fail(a->cg,NULL,"a copy of a constant is not supported here");
        const Step *move = a->steps->items+i;
        if (move->op == MOP_OR && move->web && move->web->half != move->in[0].web->half) cg_fail(a->cg,NULL,"a half is not converted");
        for (uint32_t k = 0; k < i && a->steps->items[i].op == MOP_SAMPLE; ++k)
            if (a->steps->items[k].web == a->steps->items[i].web) cg_fail(a->cg,NULL,"a texel replaces other lanes");
        *PUSH(a->cg,*out) = cg_form(a->steps->items+i,paired);
        if (i && a->steps->items[i-1].dual) complete_pair(a,(const Step *const[]){a->steps->items+i-1,a->steps->items+i},out->items+out->count-2);
    }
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
        if (bad || at[0] == NEVER || at[1] == NEVER) continue;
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
            if ((from & 1) != lane || free >= words) continue;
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
    for (uint32_t i = 0; i < s->count; ++i) samples += s->items[i].op == MOP_SAMPLE || s->items[i].op == MOP_KILL;
    if (!samples) return;
    for (uint32_t i = 0; i < s->count; ++i) for (unsigned k = 0; k < 3; ++k) {
        const Read *r = s->items[i].in+k;
        if (!r->used || !is_inside(r->web)) continue;
        unsigned open = read_mask(r);
        for (uint32_t n = i; open && n-- > 0;) {
            if (s->items[n].op == MOP_SAMPLE || s->items[n].op == MOP_KILL) cg_fail(a->cg,NULL,"internal error: an internal register is read behind a lookup or a discard");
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

void cg_assign(Program *p) {
    Assign early = {p,p->cg,&p->early,1}, main = {p,p->cg,&p->main,0};
    Assign *streams[2] = {&early,&main};
    for (unsigned n = 0; n < 2; ++n) {
        Assign *a = streams[n];
        if (n == 0 && !p->early.count) continue;
        if (n && !p->cg->fragment) join_input_pairs(a);
        place_vectors(a);
        if (n && p->cg->fragment) split_results(a);
        find_pairs(a);
        check_neighbours(a,a->steps);
        place_scalars(a);
        place_unified(a,n ? BANK_PA : BANK_SA);
        drop_copies(a->steps);
        check_lookups(a);
        if (n && p->cg->fragment) note_last_lanes(a);
        write_stream(a,n ? &p->main_code : &p->early_code);
    }
}
