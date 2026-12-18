#include <gxp.h>
#include <string.h>

/* Each block has a sparse stack of definitions. A first read creates a
 * placeholder. Resolve these after recording every block's outgoing writes,
 * so a back edge never requires recursion or an unrolled loop. */
typedef struct {
    GxpSsaGraph *g;
    GxpDependencyScratch *work;
    const GxpBasicBlock *blocks;
    GxpResult status;
} Builder;

static GxpSsaNode *node(Builder *b, uint32_t id) {
    return &b->g->nodes[id - 1];
}

static uint32_t append(Builder *b, GxpSsaNode n) {
    GxpSsaGraph *g = b->g;
    if (g->node_count >= g->node_capacity || g->node_count >= UINT32_MAX - 1) {
        b->status = GXP_INSUFFICIENT_STORAGE;
        return 0;
    }
    n.first = (uint32_t)g->edge_count;
    g->nodes[g->node_count++] = n;
    return (uint32_t)g->node_count;
}

static void edge(Builder *b, uint32_t id, uint32_t value, uint32_t pred, unsigned slot, unsigned lane) {
    GxpSsaGraph *g = b->g;
    if (!id || !value) return;
    if (g->edge_count >= g->edge_capacity || g->edge_count >= UINT32_MAX) {
        b->status = GXP_INSUFFICIENT_STORAGE;
        return;
    }
    g->edges[g->edge_count++] = (GxpSsaEdge){value, pred, (uint8_t)slot, (uint8_t)lane};
    ++node(b, id)->count;
}

static void publish(Builder *b, uint32_t id) {
    if (!id) return;
    GxpSsaNode *n = node(b, id);
    uint32_t *head = &b->work[n->block].pending;
    n->previous = *head;
    *head = id;
}

static GxpSsaNode location(uint32_t block, GxpOperand reg, unsigned lane) {
    GxpSsaNode n = {0};
    n.block = block;
    n.pc = UINT32_MAX;
    n.bank = reg.bank;
    n.number = reg.value;
    n.format = reg.format;
    n.lane = (uint8_t)lane;
    if (reg.bank == GXP_BANK_INTERNAL) n.component = (uint8_t)lane;
    else if (reg.format == GXP_FMT_F16 || reg.format == GXP_FMT_U16 || reg.format == GXP_FMT_S16) {
        n.number += lane / 2;
        n.component = (uint8_t)(1 + lane % 2);
    } else if (reg.format == GXP_FMT_U8 || reg.format == GXP_FMT_S8 || reg.format == GXP_FMT_O8)
        n.component = (uint8_t)(3 + lane);
    else n.number += lane;
    return n;
}

static uint32_t read_reg(Builder *b, uint32_t block, const GxpSsaNode *key) {
    uint32_t barrier = b->work[block].visited;
    for (uint32_t id = b->work[block].pending; id; id = node(b, id)->previous) {
        const GxpSsaNode *n = node(b, id);
        if (n->number != key->number || n->bank != key->bank) continue;
        if (n->component == key->component) return id;
        /* Do not forward a stale value through a change of packing. */
        if (n->bank != GXP_BANK_INTERNAL &&
            ((!n->component || !key->component) || (n->component >= 3) != (key->component >= 3))) {
            barrier = id;
            break;
        }
    }
    GxpSsaNode n = {0};
    n.bank = key->bank;
    n.format = key->format;
    n.number = key->number;
    n.component = key->component;
    n.block = block;
    n.pc = barrier ? node(b, barrier)->pc : UINT32_MAX;
    n.kind = barrier ? GXP_SSA_UNKNOWN : GXP_SSA_PHI;
    uint32_t id = append(b, n);
    if (!barrier) publish(b, id);
    return id;
}

static uint32_t guard(Builder *b, uint32_t block, GxpPredicate pred) {
    if (pred == GXP_PRED_ALWAYS) return 0;
    GxpSsaNode n = {0};
    n.block = block;
    n.pc = UINT32_MAX;
    n.bank = GXP_BANK_PREDICATE;
    if (pred == GXP_PRED_PN) {
        n.kind = GXP_SSA_UNKNOWN;
        n.condition = pred;
        return append(b, n);
    }
    n.number = pred == GXP_PRED_NOT_P2 ? 2u : pred >= GXP_PRED_NOT_P0 ?
               (unsigned)pred - GXP_PRED_NOT_P0 : (unsigned)pred - GXP_PRED_P0;
    return read_reg(b, block, &n);
}

static void sources(Builder *b, uint32_t id, const GxpIrOperation *op, unsigned lane) {
    if (!id) return;
    uint32_t block = node(b, id)->block;
    unsigned width = op->reduction_width;
    unsigned count = op->kind == GXP_IR_CONVERT ? 1 : op->source_count;
    for (unsigned j = 0; j < count; ++j) {
        for (unsigned k = 0; k < (width ? width : 1); ++k) {
            unsigned index = width ? k : lane;
            unsigned slot = j;
            const GxpOperand *src = &op->sources[j];
            if (*src->swizzle) {
                char c = src->swizzle[src->swizzle[1] ? index : 0];
                const char *letters = "xyzw";
                const char *p = c ? strchr(letters, c) : NULL;
                if (!p) continue;
                index = (unsigned)(p - letters);
            }
            if (op->kind == GXP_IR_CONVERT && op->source_count == 2 && index >= 2 &&
                op->sources[1].bank != GXP_BANK_IMMEDIATE &&
                (src->bank != op->sources[1].bank || src->value != op->sources[1].value ||
                 (op->write_mask & (op->write_mask + 1)) ||
                 strncmp(src->swizzle, "xyzw", op->write_mask == 7 ? 3 : 4))) {
                slot = 1;
                src = &op->sources[1];
                index -= 2;
            }
            if (src->bank == GXP_BANK_IMMEDIATE || src->bank == GXP_BANK_NONE) continue;
            GxpSsaNode key = location(block, *src, index);
            edge(b, id, read_reg(b, block, &key), UINT32_MAX, slot, index);
        }
    }
}

static void packet(uint32_t block, uint32_t pc, const GxpIrPacket *ir, void *context) {
    Builder *b = context;
    if (b->status || !b->blocks[block].reachable) return;
    if (pc == b->blocks[block].first && !ir->iteration)
        b->work[block].pending = b->work[block].visited = 0;
    uint32_t test = guard(b, block, ir->condition);
    uint32_t pending[10], writes = 0, barrier = 0;
    for (unsigned k = 0; k < ir->operation_count; ++k) {
        const GxpIrOperation *op = &ir->operations[k];
        GxpSsaNode base = {0};
        base.block = block;
        base.pc = pc;
        base.slot = (uint8_t)k;
        base.iteration = ir->iteration;
        base.operation = op->kind;
        base.condition = ir->condition;
        int opaque = op->destination.bank == GXP_BANK_INDEXED1 || op->destination.bank == GXP_BANK_INDEXED2 ||
                     op->kind == GXP_IR_OPAQUE || op->kind == GXP_IR_CALL ||
                     op->kind >= GXP_IR_SAMPLE || op->destination.format == GXP_FMT_C10;
        for (unsigned j = 0; j < op->source_count; ++j)
            if (op->sources[j].bank == GXP_BANK_INDEXED1 || op->sources[j].bank == GXP_BANK_INDEXED2 ||
                op->sources[j].format == GXP_FMT_C10) opaque = 1;
        if (opaque || (!op->destination.bank && !op->predicate_destination.bank)) {
            base.kind = GXP_SSA_EFFECT;
            uint32_t id = append(b, base);
            edge(b, id, test, UINT32_MAX, UINT8_MAX, 0);
            if (opaque) barrier = id;
            continue;
        }
        unsigned mask = op->write_mask;
        if (op->kind == GXP_IR_TEST || op->kind == GXP_IR_TEST_MASK)
            mask = op->destination.bank ? 1 : 0;
        for (unsigned lane = 0; lane <= 4; ++lane) {
            if (lane == 4 ? !op->predicate_destination.bank : !(mask & (1u << lane))) continue;
            GxpSsaNode n = location(block, lane == 4 ? op->predicate_destination : op->destination,
                                    lane == 4 ? 0 : lane);
            n.pc = pc;
            n.iteration = ir->iteration;
            n.slot = (uint8_t)k;
            n.operation = op->kind;
            n.kind = GXP_SSA_DEF;
            uint32_t id = append(b, n);
            sources(b, id, op, op->kind == GXP_IR_TEST ? op->details.test.channel : n.lane);
            if (test) {
                n.kind = GXP_SSA_SELECT;
                n.condition = ir->condition;
                uint32_t selected = append(b, n);
                edge(b, selected, test, UINT32_MAX, 0, 0);
                edge(b, selected, id, UINT32_MAX, 1, 0);
                edge(b, selected, read_reg(b, block, &n), UINT32_MAX, 2, 0);
                id = selected;
            }
            pending[writes++] = id;
        }
    }
    /* Both operations read the pre-packet state. */
    if (barrier) {
        b->work[block].pending = 0;
        b->work[block].visited = barrier;
    } else for (unsigned j = 0; j < writes; ++j) publish(b, pending[j]);
}

static void connect(Builder *b, uint32_t id) {
    GxpSsaNode *n = node(b, id);
    uint32_t block = n->block;
    n->first = (uint32_t)b->g->edge_count;
    if (!block) {
        GxpSsaNode initial = *n;
        initial.kind = GXP_SSA_INPUT;
        initial.previous = 0;
        edge(b, id, append(b, initial), UINT32_MAX, 0, 0);
    } else if (b->blocks[block - 1].reachable && b->blocks[block - 1].fallthrough &&
               b->blocks[block - 1].target != block) {
        edge(b, id, read_reg(b, block - 1, n), block - 1, 0, 0);
    }
    for (uint32_t p = b->work[block].incoming; p != UINT32_MAX && !b->status; p = b->work[p].link)
        edge(b, id, read_reg(b, p, n), p, 0, 0);
    if (!n->count) n->kind = GXP_SSA_UNKNOWN;
}

static uint32_t resolve(Builder *b, uint32_t id) {
    while (node(b, id)->alias) {
        uint32_t next = node(b, id)->alias;
        if (node(b, next)->alias) node(b, id)->alias = node(b, next)->alias;
        id = next;
    }
    return id;
}

/* Forward single-input and trivial loop phis. Never forward a cycle to
 * itself. A nontrivial phi retains its predecessor labels. */
static void simplify(Builder *b) {
    GxpSsaGraph *g = b->g;
    int changed;
    do {
        changed = 0;
        for (uint32_t id = 1; id <= g->node_count; ++id) {
            GxpSsaNode *n = node(b, id);
            if (n->kind != GXP_SSA_PHI || n->alias) continue;
            uint32_t same = 0;
            for (uint32_t j = 0; j < n->count; ++j) {
                uint32_t value = resolve(b, g->edges[n->first + j].value);
                if (value == id) continue;
                if (same && same != value) { same = 0; break; }
                same = value;
            }
            if (same) {
                n->alias = same;
                changed = 1;
            }
        }
    } while (changed);
    for (uint32_t id = 1; id <= g->node_count; ++id)
        if (node(b, id)->alias) node(b, id)->alias = resolve(b, id);
    for (size_t i = 0; i < g->edge_count; ++i)
        g->edges[i].value = resolve(b, g->edges[i].value);
}

GxpResult gxp_ssa_reads(GxpBytes code, GxpStream stream, const GxpBasicBlock *blocks, size_t count,
                        GxpDependencyScratch *scratch, size_t capacity, GxpSsaGraph *graph,
                        GxpSsaRead *reads, size_t read_count) {
    if (!graph) return GXP_INVALID_ARGUMENT;
    graph->node_count = graph->edge_count = 0;
    if ((read_count && !reads) || read_count > SIZE_MAX / sizeof *reads) return GXP_INVALID_ARGUMENT;
    if ((graph->node_capacity && !graph->nodes) || (graph->edge_capacity && !graph->edges) ||
        graph->node_capacity > SIZE_MAX / sizeof *graph->nodes ||
        graph->edge_capacity > SIZE_MAX / sizeof *graph->edges) return GXP_INVALID_ARGUMENT;
    Builder b = {graph, scratch, blocks, GXP_SUCCESS};
    GxpResult status = gxp_visit_ir(code, stream, blocks, count, scratch, capacity, packet, &b);
    if (status) b.status = status;
    for (size_t i = 0; i < read_count && !b.status; ++i) {
        GxpSsaRead *r = &reads[i];
        if (r->block >= count || !blocks[r->block].reachable || r->lane >= 4 ||
            r->reg.value > 255 || r->reg.bank <= GXP_BANK_NONE || r->reg.bank > GXP_BANK_PREDICATE ||
            r->reg.bank == GXP_BANK_IMMEDIATE || r->reg.bank == GXP_BANK_INDEXED1 ||
            r->reg.bank == GXP_BANK_INDEXED2 || (unsigned)r->reg.format > GXP_FMT_S32) {
            b.status = GXP_INVALID_ARGUMENT;
            break;
        }
        GxpSsaNode key = location(r->block, r->reg, r->lane);
        if (key.number > 255) { b.status = GXP_OUT_OF_RANGE; break; }
        r->value = read_reg(&b, r->block, &key);
    }
    /* Connecting one placeholder can discover more live-in values. */
    for (uint32_t id = 1; id <= graph->node_count && !b.status; ++id)
        if (node(&b, id)->kind == GXP_SSA_PHI) connect(&b, id);
    if (b.status) graph->node_count = graph->edge_count = 0;
    else {
        simplify(&b);
        for (size_t i = 0; i < read_count; ++i) reads[i].value = resolve(&b, reads[i].value);
    }
    return b.status;
}

GxpResult gxp_ssa(GxpBytes code, GxpStream stream, const GxpBasicBlock *blocks, size_t count,
                  GxpDependencyScratch *scratch, size_t capacity, GxpSsaGraph *graph) {
    return gxp_ssa_reads(code, stream, blocks, count, scratch, capacity, graph, NULL, 0);
}
