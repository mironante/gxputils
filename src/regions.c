#include <gxp.h>

#define NONE UINT32_MAX

typedef struct {
    const GxpBasicBlock *blocks;
    GxpRegion *r;
    GxpRegionScratch *s;
    uint32_t count;
} Graph;

static int terminal(const GxpBasicBlock *b) {
    /* A predicated KILL is a side effect. Surviving fragments always continue. */
    return (!b->fallthrough && b->target == NONE) || b->exit_kind == GXP_FLOW_END ||
           b->exit_kind == GXP_FLOW_RETURN || b->leaves;
}

static uint32_t parent(const Graph *g, uint32_t v, int reverse) {
    return reverse ? g->r[v].ipdom : g->r[v].idom;
}

/* Next edge of v after *state in the forward or reversed graph. State one
 * is the fallthrough. Reversed edges then follow the incoming list. */
static uint32_t next_edge(Graph *g, uint32_t v, int reverse) {
    GxpRegionScratch *s = &g->s[v];
    if (s->mark == 1) {
        s->mark = 2;
        g->r[v].loop_exit = reverse ? s->incoming : g->blocks[v].target;
        if (!reverse && g->blocks[v].fallthrough) return v + 1;
        if (reverse && v && g->blocks[v-1].reachable && g->blocks[v-1].fallthrough) return v - 1;
    }
    uint32_t next = g->r[v].loop_exit;
    if (next != NONE) g->r[v].loop_exit = reverse ? g->s[next].link : NONE;
    return next;
}

/* Postorder from every root. merge[i] is the i-th finished block and
 * loop_size its number. These result fields are only borrowed here. */
static uint32_t postorder(Graph *g, int reverse) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < g->count; ++i) g->s[i].mark = 0;
    for (uint32_t root = 0; root < (reverse ? g->count : g->count != 0); ++root) {
        if (!g->blocks[root].reachable || g->s[root].mark || (reverse && !terminal(&g->blocks[root]))) continue;
        uint32_t v = root;
        g->s[v].stack = NONE;
        g->s[v].mark = 1;
        while (v != NONE) {
            uint32_t next = next_edge(g, v, reverse);
            if (next != NONE) {
                if (g->s[next].mark) continue;
                g->s[next].stack = v;
                g->s[next].mark = 1;
                v = next;
            } else if (g->s[v].mark == 2 && g->r[v].loop_exit == NONE) {
                g->r[v].loop_size = n;
                g->r[n++].merge = v;
                v = g->s[v].stack;
            }
        }
    }
    return n;
}

static uint32_t intersect(const Graph *g, uint32_t a, uint32_t b, int reverse) {
    if (parent(g, b, reverse) == NONE) return a;
    if (a == NONE) return b;
    while (a != b && a != g->count && b != g->count) {
        if (g->r[a].loop_size < g->r[b].loop_size) a = parent(g, a, reverse);
        else b = parent(g, b, reverse);
    }
    return a == b ? a : g->count;
}

static void dominators(Graph *g, int reverse) {
    uint32_t n = postorder(g, reverse);
    int changed;
    do {
        changed = 0;
        for (uint32_t j = n; j-- > 0;) {
            uint32_t i = g->r[j].merge;
            const GxpBasicBlock *b = &g->blocks[i];
            uint32_t p = NONE;
            if (reverse) {
                if (terminal(b)) p = g->count;
                if (b->fallthrough) p = intersect(g, p, i + 1, 1);
                if (b->target != NONE) p = intersect(g, p, b->target, 1);
            } else if (!i) p = g->count;
            else {
                if (g->blocks[i-1].fallthrough && g->blocks[i-1].reachable)
                    p = intersect(g, p, i-1, 0);
                for (uint32_t k = g->s[i].incoming; k != NONE; k = g->s[k].link)
                    p = intersect(g, p, k, 0);
            }
            uint32_t *old = reverse ? &g->r[i].ipdom : &g->r[i].idom;
            if (*old != p) {
                *old = p;
                changed = 1;
            }
        }
    } while (changed);
    for (uint32_t i = 0; i < g->count; ++i) {
        g->r[i].merge = g->r[i].loop_exit = NONE;
        g->r[i].loop_size = g->s[i].mark = 0;
    }
}

static int dominates(const Graph *g, uint32_t h, uint32_t v) {
    for (; v != NONE; v = g->r[v].idom)
        if (v == h) return 1;
    return 0;
}

static void push(Graph *g, uint32_t *top, uint32_t v) {
    if (g->s[v].mark) return;
    g->s[v].mark = 1;
    g->s[v].stack = *top;
    *top = v;
}

static void latch(Graph *g, uint32_t h, uint32_t v, uint32_t *top) {
    if (dominates(g, h, v)) {
        ++g->r[h].latch_count;
        push(g, top, v);
    } else {
        /* A DFS back edge whose header does not dominate the source has
         * an entry outside the header. Include fallthrough back edges. */
        uint32_t left = g->count;
        for (uint32_t p = v; p != NONE && left; p = g->blocks[p].parent, --left)
            if (p == h) { g->r[h].irreducible = 1; break; }
    }
}

static void record_exit(GxpRegion *r, uint32_t v) {
    if (r->loop_exit != NONE && r->loop_exit != v) r->multiple_exits = 1;
    r->loop_exit = v;
}

/* Walk predecessors from all dominated latches together. Stop at the
 * header so its preheader never becomes part of the natural loop. */
static void natural_loop(Graph *g, uint32_t h) {
    GxpRegion *r = &g->r[h];
    uint32_t top = NONE;
    g->s[h].mark = 1;
    if (h && g->blocks[h-1].reachable && g->blocks[h-1].fallthrough &&
        g->blocks[h-1].target != h) latch(g, h, h-1, &top);
    for (uint32_t i = g->s[h].incoming; i != NONE; i = g->s[i].link) latch(g, h, i, &top);
    uint32_t members = h;
    g->s[h].stack = NONE;
    while (top != NONE) {
        uint32_t i = top;
        top = g->s[i].stack;
        g->s[i].stack = members;
        members = i;
        if (i && g->blocks[i-1].reachable && g->blocks[i-1].fallthrough) push(g, &top, i-1);
        for (uint32_t p = g->s[i].incoming; p != NONE; p = g->s[p].link) push(g, &top, p);
    }
    if (r->latch_count) {
        for (uint32_t i = members; i != NONE; i = g->s[i].stack) {
            ++r->loop_size;
            const GxpBasicBlock *b = &g->blocks[i];
            if (terminal(b)) record_exit(r, g->count);
            if (b->target != NONE && !g->s[b->target].mark) record_exit(r, b->target);
            if (b->fallthrough && !g->s[i+1].mark) record_exit(r, i+1);
            uint32_t inner = g->r[i].loop;
            if (inner == NONE || dominates(g, inner, h)) g->r[i].loop = h;
            uint32_t outer = g->r[i].loop_parent;
            if (i != h && (outer == NONE || dominates(g, outer, h))) g->r[i].loop_parent = h;
        }
        if (r->multiple_exits || r->loop_exit == g->count) r->loop_exit = NONE;
    } else r->irreducible = 1;
    for (uint32_t i = members; i != NONE; i = g->s[i].stack) g->s[i].mark = 0;
}

GxpResult gxp_regions(const GxpBasicBlock *blocks, size_t count,
                      GxpRegion *regions, GxpRegionScratch *scratch, size_t capacity) {
    if (count && (!blocks || !regions || !scratch)) return GXP_INVALID_ARGUMENT;
    if (count >= NONE || count > SIZE_MAX / sizeof *regions || count > SIZE_MAX / sizeof *blocks)
        return GXP_INVALID_SIZE;
    if (capacity < count) return GXP_INSUFFICIENT_STORAGE;
    Graph g = {blocks, regions, scratch, (uint32_t)count};
    for (uint32_t i = 0; i < count; ++i) {
        regions[i] = (GxpRegion){NONE,NONE,NONE,NONE,NONE,0,0,NONE,0,0,0,0,0};
        scratch[i] = (GxpRegionScratch){NONE,NONE,0,0};
    }
    for (uint32_t i = 0; i < count; ++i) {
        const GxpBasicBlock *b = blocks + i;
        if ((b->fallthrough && i+1 == count) || (b->target != NONE && b->target >= count) ||
            (b->parent != NONE && b->parent >= count)) return GXP_INVALID_ARGUMENT;
        if (b->reachable && b->target != NONE) {
            scratch[i].link = scratch[b->target].incoming;
            scratch[b->target].incoming = i;
        }
    }
    dominators(&g, 0);
    dominators(&g, 1);
    for (uint32_t i = 0; i < count; ++i) {
        GxpRegion *r = regions + i;
        const GxpBasicBlock *b = blocks + i;
        r->can_exit = r->ipdom != NONE;
        if (r->ipdom == count) r->ipdom = NONE;
        if (r->idom == count) r->idom = NONE;
        if (b->reachable && b->exit_kind == GXP_FLOW_BRANCH && b->target != NONE &&
            b->fallthrough && b->target != i+1) {
            r->conditional = 1;
            r->merge = r->ipdom;
            r->has_else = r->merge != NONE && r->merge != b->target && r->merge != i+1;
        }
    }
    for (uint32_t i = 0; i < count; ++i)
        if (blocks[i].reachable && blocks[i].loop_header) natural_loop(&g, i);
    for (uint32_t i = 0; i < count; ++i)
        if (!regions[i].latch_count) regions[i].loop_parent = NONE;
    return GXP_SUCCESS;
}
