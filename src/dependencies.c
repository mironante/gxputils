#include <gxp.h>

/* Direct register numbers fit in eight bits after paired-register scaling.
 * Zero means an operand with no statically addressable register. */
static uint16_t key(GxpBank bank, uint32_t number) {
    if (bank == GXP_BANK_NONE || bank == GXP_BANK_IMMEDIATE ||
        bank == GXP_BANK_INDEXED1 || bank == GXP_BANK_INDEXED2 || number > 255) return 0;
    return (uint16_t)((unsigned)bank * 256 + number);
}

static unsigned predicate_number(GxpPredicate condition) {
    switch (condition) {
    case GXP_PRED_P0: case GXP_PRED_NOT_P0: return 0;
    case GXP_PRED_P1: case GXP_PRED_NOT_P1: return 1;
    case GXP_PRED_P2: case GXP_PRED_NOT_P2: return 2;
    case GXP_PRED_P3: return 3;
    default: return UINT8_MAX;
    }
}

typedef struct {
    const GxpBasicBlock *blocks;
    GxpDependencyScratch *work;
    GxpDependencyVisitor visit;
    void *context;
    uint32_t count, generation, pending;
    /* Upper bound on the most recent local write by register number.
     * Collisions across banks only cost an extra comparison. */
    uint32_t latest[256], floor;
} Search;

static void enqueue(Search *s, uint32_t index) {
    GxpDependencyScratch *node = &s->work[index];
    if (node->visited == s->generation || !s->blocks[index].reachable) return;
    node->visited = s->generation;
    node->pending = s->pending;
    s->pending = index;
}

static void predecessors(Search *s, uint32_t index) {
    /* A call's continuation can contain writes from an unresolved callee.
     * The branch edge into the callee itself is still traversable. */
    if (index && s->blocks[index - 1].fallthrough &&
        s->blocks[index - 1].exit_kind != GXP_FLOW_CALL) enqueue(s, index - 1);
    for (uint32_t b = s->work[index].incoming; b != UINT32_MAX; b = s->work[b].link)
        enqueue(s, b);
}

/* Scan [first, end) backwards. A predicated definition may be skipped, so
 * report it and keep looking. Return true if earlier blocks can contribute. */
static int scan(Search *s, GxpDependency *edge, uint16_t reg, uint32_t first, uint32_t end) {
    while (end > first) {
        const GxpDependencyScratch *ins = &s->work[--end];
        if (ins->barrier) return 0;
        if (ins->writes[0] != reg && ins->writes[1] != reg) continue;
        edge->writer = end;
        s->visit(edge, s->context);
        if (!ins->conditional) return 0;
    }
    return 1;
}

static void read_register(Search *s, GxpDependency edge) {
    uint16_t reg = key(edge.bank, edge.number);
    if (!reg) return;
    uint32_t block = edge.reader_block;
    edge.writer_block = block;
    if (!scan(s, &edge, reg, s->floor, s->latest[edge.number])) return;
    if (s->floor > s->blocks[block].first) return;

    if (++s->generation == 0) {
        for (uint32_t i = 0; i < s->count; ++i) s->work[i].visited = 0;
        ++s->generation;
    }
    s->pending = UINT32_MAX;
    predecessors(s, block);
    while (s->pending != UINT32_MAX) {
        uint32_t b = s->pending;
        s->pending = s->work[b].pending;
        edge.writer_block = b;
        /* Re-entering the reader's block through a loop only adds its suffix.
         * Its prefix and predecessors have already been considered. */
        uint32_t first = b == block ? edge.reader : s->blocks[b].first;
        if (scan(s, &edge, reg, first, s->blocks[b].last + 1) && b != block)
            predecessors(s, b);
    }
}

static void record_write(GxpDependencyScratch *ins, const GxpOperand *dst) {
    uint16_t reg = key(dst->bank, dst->value);
    /* Each word writes at most two bases (VDUAL or VTST with write-back). */
    if (reg) ins->writes[ins->writes[0] != 0] = reg;
}

GxpResult gxp_dependencies(GxpBytes code, GxpStream stream,
                           const GxpBasicBlock *blocks, size_t count,
                           GxpDependencyScratch *scratch, size_t capacity,
                           GxpDependencyVisitor visit, void *context) {
    size_t words = code.size / 8;
    if (!visit || (stream != GXP_PRIMARY && stream != GXP_SECONDARY) ||
        (words && (!blocks || !scratch || !code.data))) return GXP_INVALID_ARGUMENT;
    if (code.size % 8 || words >= UINT32_MAX || words > SIZE_MAX / sizeof *scratch ||
        capacity < words || count > words || (words && !count)) return GXP_INVALID_SIZE;

    Search s = {0};
    s.blocks = blocks;
    s.work = scratch;
    s.visit = visit;
    s.context = context;
    s.count = (uint32_t)count;
    for (uint32_t pc = 0; pc < words; ++pc) {
        scratch[pc] = (GxpDependencyScratch){0};
        scratch[pc].incoming = UINT32_MAX;
    }
    /* Index branch predecessors and summarize all writes before any read.
     * Back edges can reach instructions later in file order. */
    uint32_t start = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const GxpBasicBlock *b = &blocks[i];
        if (b->first != start || b->last < start || b->last >= words ||
            (b->target != UINT32_MAX && b->target >= count)) return GXP_INVALID_ARGUMENT;
        start = b->last + 1;
        if (!b->reachable) continue;
        if (b->target != UINT32_MAX) {
            scratch[i].link = scratch[b->target].incoming;
            scratch[b->target].incoming = i;
        }
        for (uint32_t pc = b->first; pc <= b->last; ++pc) {
            GxpInstruction inst;
            GxpResult result = gxp_disasm(code, stream, pc, &inst);
            if (result != GXP_SUCCESS) return result;
            GxpDependencyScratch *ins = &scratch[pc];
            ins->barrier = inst.status != GXP_USSE_DECODED;
            ins->conditional = inst.condition != GXP_PRED_ALWAYS;
            for (unsigned k = 0; k < inst.operation_count; ++k) {
                record_write(ins, &inst.operations[k].destination);
                record_write(ins, &inst.operations[k].predicate_destination);
            }
        }
    }
    if (start != words) return GXP_INVALID_ARGUMENT;

    for (uint32_t i = 0; i < count; ++i) {
        const GxpBasicBlock *b = &blocks[i];
        if (!b->reachable) continue;
        s.floor = b->first;
        for (uint32_t pc = b->first; pc <= b->last; ++pc) {
            const GxpDependencyScratch *ins = &scratch[pc];
            if (ins->barrier) {
                s.floor = pc + 1;
                continue;
            }
            GxpInstruction inst;
            GxpResult result = gxp_disasm(code, stream, pc, &inst);
            if (result != GXP_SUCCESS) return result;
            GxpDependency edge = {0};
            edge.reader_block = i;
            edge.reader = pc;
            edge.number = predicate_number(inst.condition);
            if (edge.number != UINT8_MAX) {
                edge.bank = GXP_BANK_PREDICATE;
                edge.operation = edge.source = UINT8_MAX;
                read_register(&s, edge);
            }
            for (edge.operation = 0; edge.operation < inst.operation_count; ++edge.operation) {
                const GxpOperation *op = &inst.operations[edge.operation];
                for (edge.source = 0; edge.source < op->source_count; ++edge.source) {
                    const GxpOperand *src = &op->sources[edge.source];
                    edge.bank = src->bank;
                    edge.number = src->value;
                    read_register(&s, edge);
                }
            }
            /* Both sides of VDUAL observe the state before this word. */
            for (unsigned j = 0; j < 2; ++j)
                if (ins->writes[j]) s.latest[ins->writes[j] & 255] = pc + 1;
        }
    }
    return GXP_SUCCESS;
}
