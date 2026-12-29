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
    /* Registers with a write in reachable code. Nothing else can have an edge. */
    uint32_t written[(GXP_BANK_PREDICATE + 1) * 8];
} Search;

static void enqueue(Search *s, uint32_t index, unsigned lanes) {
    GxpDependencyScratch *node = &s->work[index];
    if (!s->blocks[index].reachable) return;
    if (node->visited != s->generation) {
        node->visited = s->generation;
        node->seen_lanes = node->pending_lanes = 0;
    }
    lanes &= ~node->seen_lanes;
    if (!lanes) return;
    if (!node->pending_lanes) {
        node->pending = s->pending;
        s->pending = index;
    }
    node->pending_lanes |= (uint8_t)lanes;
    node->seen_lanes |= (uint8_t)lanes;
}

static void predecessors(Search *s, uint32_t index, unsigned lanes) {
    if (index && s->blocks[index - 1].fallthrough &&
        s->blocks[index - 1].exit_kind != GXP_FLOW_CALL) enqueue(s, index - 1, lanes);
    for (uint32_t b = s->work[index].incoming; b != UINT32_MAX; b = s->work[b].link)
        enqueue(s, b, lanes);
}

/* Only unconditional writes remove lanes from the outstanding read. Walk
 * repeated writes newest first, including earlier iterations of this word. */
static unsigned match(Search *s, GxpDependency *edge, uint16_t reg, unsigned lanes,
                      uint32_t pc, unsigned limit) {
    const GxpDependencyScratch *ins = &s->work[pc];
    while (limit && lanes) {
        unsigned j = --limit;
        if (ins->writes[j] != reg) continue;
        unsigned overlap = lanes & ins->masks[j];
        if (!overlap) continue;
        edge->writer = pc;
        edge->writer_iteration = ins->repeated ? (uint8_t)j : 0;
        edge->lanes = (uint8_t)overlap;
        s->visit(edge, s->context);
        if (!ins->conditional) lanes &= ~overlap;
    }
    return lanes;
}

static unsigned scan(Search *s, GxpDependency *edge, uint16_t reg, unsigned lanes,
                     uint32_t first, uint32_t end) {
    while (end > first && lanes) {
        const GxpDependencyScratch *ins = &s->work[--end];
        if (ins->barrier) return 0;
        lanes = match(s, edge, reg, lanes, end, ins->write_count);
    }
    return lanes;
}

static void read_register(Search *s, GxpDependency edge, unsigned lanes) {
    uint16_t reg = key(edge.bank, edge.number);
    if (!reg || !lanes || !(s->written[reg / 32] >> reg % 32 & 1)) return;
    uint32_t block = edge.reader_block;
    edge.writer_block = block;
    if (edge.reader_iteration)
        lanes = match(s, &edge, reg, lanes, edge.reader, edge.reader_iteration);
    lanes = scan(s, &edge, reg, lanes, s->floor, s->latest[edge.number]);
    if (!lanes || s->floor > s->blocks[block].first) return;
    if (++s->generation == 0) {
        for (uint32_t i = 0; i < s->count; ++i) s->work[i].visited = 0;
        ++s->generation;
    }
    s->pending = UINT32_MAX;
    predecessors(s, block, lanes);
    while (s->pending != UINT32_MAX) {
        uint32_t b = s->pending;
        GxpDependencyScratch *node = &s->work[b];
        s->pending = node->pending;
        lanes = node->pending_lanes;
        node->pending_lanes = 0;
        edge.writer_block = b;
        uint32_t first = b == block ? edge.reader : s->blocks[b].first;
        lanes = scan(s, &edge, reg, lanes, first, s->blocks[b].last + 1);
        if (lanes && b != block) predecessors(s, b, lanes);
    }
}

static unsigned write_mask(const GxpOperation *op) {
    switch (op->opcode) {
    case GXP_OP_VMAD2: case GXP_OP_VMUL: case GXP_OP_VADD: case GXP_OP_VFRC:
    case GXP_OP_VDSX: case GXP_OP_VDSY: case GXP_OP_VMIN: case GXP_OP_VMAX:
    case GXP_OP_VDP: case GXP_OP_VMAD3: case GXP_OP_VMAD4: case GXP_OP_VDP3:
    case GXP_OP_VDP4: case GXP_OP_VMAD: case GXP_OP_VSSQ: case GXP_OP_VMOV:
    case GXP_OP_FRSQ: case GXP_OP_FRCP: case GXP_OP_FMAD: case GXP_OP_FADD:
    case GXP_OP_FMUL: case GXP_OP_FSUBFLR: case GXP_OP_FEXP: case GXP_OP_FLOG:
    case GXP_OP_VRCP: case GXP_OP_VRSQ: case GXP_OP_VLOG: case GXP_OP_VEXP:
    case GXP_OP_VMOVC: case GXP_OP_VMOVCU8: case GXP_OP_VPCK: case GXP_OP_SOP2M:
        return op->write_mask;
    default: return 15;
    }
}

/* The typed form knows which words and halves an operation writes. Opaque
 * operations keep the decoded mask, or every lane when it has none. */
static unsigned active_lanes(const GxpInstruction *inst, unsigned k, const GxpOperation *op) {
    GxpInstruction single = *inst;
    single.operations[0].repeat_count = 0;
    if (inst->operations[0].repeat_count) single.operations[0] = *op, single.operations[0].repeat_count = 0;
    GxpRepeatState none = {0};
    GxpIrPacket packet;
    if (gxp_lift(&single, &none, 0, &packet) != GXP_SUCCESS) return 15;
    const GxpIrOperation *ir = &packet.operations[k];
    if (ir->kind == GXP_IR_TEST) return 1;
    if (ir->kind < GXP_IR_BRANCH && ir->kind != GXP_IR_OPAQUE && ir->write_mask) return ir->write_mask;
    return write_mask(op);
}

static unsigned read_mask(const GxpOperation *op, unsigned source, unsigned active) {
    if (!active) return 0;
    const char *swizzle = op->sources[source].swizzle;
    if (!*swizzle) return 15;
    /* Reductions consume the whole input vector. A scalar selector is
     * independent of the output position. Constants have no register read. */
    if (!swizzle[1] || op->opcode == GXP_OP_VDP || op->opcode == GXP_OP_VDP3 ||
        op->opcode == GXP_OP_VDP4 || op->opcode == GXP_OP_VSSQ) active = 15;
    unsigned result = 0;
    for (unsigned i = 0; i < 4 && swizzle[i]; ++i) {
        if (!(active & (1u << i))) continue;
        switch (swizzle[i]) {
        case 'x': result |= 1; break;
        case 'y': result |= 2; break;
        case 'z': result |= 4; break;
        case 'w': result |= 8; break;
        case '?': return 15;
        }
    }
    return result;
}

static void record_write(GxpDependencyScratch *ins, const GxpOperand *dst, unsigned mask) {
    unsigned j = ins->write_count++;
    ins->writes[j] = key(dst->bank, dst->value);
    ins->masks[j] = (uint8_t)mask;
}

/* Control tokens are zero for default stride, pc + 1 for SMLSI, and
 * UINT32_MAX for a conflict or unsupported addressing change. */
static void merge_control(Search *s, uint32_t b, uint32_t token) {
    GxpDependencyScratch *node = &s->work[b];
    if (node->control == token || node->control == UINT32_MAX) return;
    node->control = node->control == UINT32_MAX - 1 ? token : UINT32_MAX;
    if (!node->pending_lanes) {
        node->pending_lanes = 1;
        node->pending = s->pending;
        s->pending = b;
    }
}

static void propagate_controls(Search *s) {
    if (!s->count) return;
    s->pending = UINT32_MAX;
    merge_control(s, 0, 0);
    while (s->pending != UINT32_MAX) {
        uint32_t b = s->pending;
        const GxpBasicBlock *block = &s->blocks[b];
        GxpDependencyScratch *node = &s->work[b];
        s->pending = node->pending;
        node->pending_lanes = 0;
        uint32_t token = node->last_control ? node->last_control : node->control;
        if (block->target != UINT32_MAX) merge_control(s, block->target, token);
        if (block->fallthrough)
            merge_control(s, b + 1, block->exit_kind == GXP_FLOW_CALL ? UINT32_MAX : token);
    }
}

static GxpRepeatState entry_state(GxpBytes code, uint32_t token) {
    GxpRepeatState state = {0};
    if (token > code.size / 8) state.invalidated = 1;
    else if (token) {
        size_t offset = (size_t)(token - 1) * 8;
        for (unsigned j = 0; j < 8; ++j)
            state.control |= (uint64_t)code.data[offset + j] << (8 * j);
    }
    return state;
}

static void update_control(GxpRepeatState *state, const GxpInstruction *inst) {
    if (inst->operations[0].opcode == GXP_OP_SMLSI) {
        state->control = inst->word;
        state->invalidated = 0;
    } else if (inst->operations[0].opcode == GXP_OP_SMBO || inst->status != GXP_USSE_DECODED) {
        state->invalidated = 1;
    }
}

static GxpResult prepare(GxpBytes code, GxpStream stream,
                         const GxpBasicBlock *blocks, size_t count,
                         GxpDependencyScratch *scratch, size_t capacity) {
    size_t words = code.size / 8;
    if ((stream != GXP_PRIMARY && stream != GXP_SECONDARY) ||
        (words && (!blocks || !scratch || !code.data))) return GXP_INVALID_ARGUMENT;
    if (code.size % 8 || words >= UINT32_MAX - 1 || words > SIZE_MAX / sizeof *scratch ||
        count > words || (words && !count)) return GXP_INVALID_SIZE;
    if (capacity < words) return GXP_INSUFFICIENT_STORAGE;

    Search s = {0};
    s.blocks = blocks;
    s.work = scratch;
    s.count = (uint32_t)count;
    for (uint32_t pc = 0; pc < words; ++pc) {
        scratch[pc] = (GxpDependencyScratch){0};
        scratch[pc].incoming = UINT32_MAX;
        scratch[pc].control = UINT32_MAX - 1;
    }
    /* Index branch predecessors and summarize all writes before any read.
     * Back edges can reach instructions later in file order. */
    uint32_t start = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const GxpBasicBlock *b = &blocks[i];
        if (b->first != start || b->last < start || b->last >= words || (b->fallthrough && i + 1 == count) ||
            (b->target != UINT32_MAX && b->target >= count)) return GXP_INVALID_ARGUMENT;
        start = b->last + 1;
        if (!b->reachable) continue;
        if (b->target != UINT32_MAX) {
            scratch[i].link = scratch[b->target].incoming;
            scratch[b->target].incoming = i;
        }
        for (uint32_t pc = b->first; pc <= b->last; ++pc) {
            GxpInstruction inst;
            GxpResult result = gxp_decode(code, stream, pc, &inst);
            if (result != GXP_SUCCESS) return result;
            GxpDependencyScratch *ins = &scratch[pc];
            ins->barrier = inst.status != GXP_USSE_DECODED;
            ins->conditional = inst.condition != GXP_PRED_ALWAYS;
            if (ins->barrier || inst.operations[0].opcode == GXP_OP_SMBO)
                scratch[i].last_control = UINT32_MAX;
            else if (inst.operations[0].opcode == GXP_OP_SMLSI)
                scratch[i].last_control = pc + 1;
            /* Mark only the words needed to resolve repeated destinations
             * after all block entry controls have converged. */
            ins->repeated = inst.operations[0].repeat_count != 0;
            ins->changes_control = ins->barrier || inst.operations[0].opcode == GXP_OP_SMBO ||
                                   inst.operations[0].opcode == GXP_OP_SMLSI;
            if (ins->repeated) continue;
            for (unsigned k = 0; k < inst.operation_count; ++k) {
                const GxpOperation *op = &inst.operations[k];
                record_write(ins, &op->destination, active_lanes(&inst, k, op));
                if (op->predicate_destination.bank == GXP_BANK_PREDICATE)
                    record_write(ins, &op->predicate_destination, 1);
            }
        }
    }
    if (start != words) return GXP_INVALID_ARGUMENT;
    propagate_controls(&s);

    return GXP_SUCCESS;
}

GxpResult gxp_visit_ir(GxpBytes code, GxpStream stream, const GxpBasicBlock *blocks, size_t count,
                       GxpDependencyScratch *scratch, size_t capacity, GxpIrVisitor visit, void *context) {
    if (!visit) return GXP_INVALID_ARGUMENT;
    GxpResult result = prepare(code, stream, blocks, count, scratch, capacity);
    if (result != GXP_SUCCESS) return result;
    for (uint32_t i = 0; i < count; ++i) {
        GxpRepeatState state = entry_state(code, scratch[i].control);
        for (uint32_t pc = blocks[i].first; pc <= blocks[i].last; ++pc) {
            GxpInstruction inst;
            result = gxp_decode(code, stream, pc, &inst);
            if (result != GXP_SUCCESS) return result;
            unsigned repeats = inst.status == GXP_USSE_DECODED ? inst.operations[0].repeat_count : 0;
            for (unsigned j = 0; j <= repeats; ++j) {
                GxpIrPacket packet;
                result = gxp_lift(&inst, &state, j, &packet);
                if (result != GXP_SUCCESS) return result;
                visit(i, pc, &packet, context);
            }
            update_control(&state, &inst);
        }
    }
    return GXP_SUCCESS;
}

GxpResult gxp_dependencies(GxpBytes code, GxpStream stream,
                           const GxpBasicBlock *blocks, size_t count,
                           GxpDependencyScratch *scratch, size_t capacity,
                           GxpDependencyVisitor visit, void *context) {
    if (!visit) return GXP_INVALID_ARGUMENT;
    GxpResult status = prepare(code, stream, blocks, count, scratch, capacity);
    if (status != GXP_SUCCESS) return status;
    Search s = {0};
    s.blocks = blocks;
    s.work = scratch;
    s.visit = visit;
    s.context = context;
    s.count = (uint32_t)count;
    /* Repeated definitions must be available before searching back edges. */
    for (uint32_t i = 0; i < count; ++i) {
        const GxpBasicBlock *b = &blocks[i];
        if (!b->reachable) continue;
        GxpRepeatState state = entry_state(code, scratch[i].control);
        for (uint32_t pc = b->first; pc <= b->last; ++pc) {
            GxpDependencyScratch *ins = &scratch[pc];
            if (!ins->changes_control && !ins->repeated && !state.control) continue;
            GxpInstruction inst;
            GxpResult result = gxp_decode(code, stream, pc, &inst);
            if (result != GXP_SUCCESS) return result;
            update_control(&state, &inst);
            if (ins->barrier) continue;
            GxpOperation op;
            if (!inst.operations[0].repeat_count) {
                /* The first selector of a swizzle also moves single instructions. */
                if (gxp_repeat_operation(&state, &inst, 0, &op)) {
                    ins->write_count = 0;
                    record_write(ins, &op.destination, write_mask(&op));
                    if (op.predicate_destination.bank == GXP_BANK_PREDICATE)
                        record_write(ins, &op.predicate_destination, 1);
                }
                continue;
            }
            while (gxp_repeat_operation(&state, &inst, ins->write_count, &op)) {
                if (op.destination.bank == GXP_BANK_NONE) {
                    ins->barrier = 1;
                    break;
                }
                record_write(ins, &op.destination, active_lanes(&inst, 0, &op));
            }
            ins->repeated = ins->write_count != 0;
            if (!ins->repeated) ins->barrier = 1;
        }
        for (uint32_t pc = b->first; pc <= b->last; ++pc)
            for (unsigned j = 0; j < scratch[pc].write_count; ++j) {
                uint16_t reg = scratch[pc].writes[j];
                s.written[reg / 32] |= UINT32_C(1) << reg % 32;
            }
    }

    for (uint32_t i = 0; i < count; ++i) {
        const GxpBasicBlock *b = &blocks[i];
        if (!b->reachable) continue;
        s.floor = b->first;
        GxpRepeatState state = entry_state(code, scratch[i].control);
        for (uint32_t pc = b->first; pc <= b->last; ++pc) {
            const GxpDependencyScratch *ins = &scratch[pc];
            GxpInstruction inst;
            GxpResult result = gxp_decode(code, stream, pc, &inst);
            if (result != GXP_SUCCESS) return result;
            update_control(&state, &inst);
            if (ins->barrier) {
                s.floor = pc + 1;
                continue;
            }
            GxpDependency edge = {0};
            edge.reader_block = i;
            edge.reader = pc;
            edge.number = predicate_number(inst.condition);
            if (edge.number != UINT8_MAX) {
                edge.bank = GXP_BANK_PREDICATE;
                edge.operation = edge.source = UINT8_MAX;
                read_register(&s, edge, 1);
            }
            unsigned steps = ins->repeated ? ins->write_count : inst.operation_count;
            for (unsigned j = 0; j < steps; ++j) {
                edge.operation = ins->repeated ? 0 : (uint8_t)j;
                edge.reader_iteration = ins->repeated ? (uint8_t)j : 0;
                const GxpOperation *op = &inst.operations[edge.operation];
                GxpOperation expanded;
                if (ins->repeated) {
                    if (!gxp_repeat_operation(&state, &inst, j, &expanded)) return GXP_INVALID_ARGUMENT;
                    op = &expanded;
                } else if (gxp_repeat_operation(&state, &inst, 0, &expanded)) {
                    op = &expanded;
                }
                for (edge.source = 0; edge.source < op->source_count; ++edge.source) {
                    const GxpOperand *src = &op->sources[edge.source];
                    edge.bank = src->bank;
                    edge.number = src->value;
                    read_register(&s, edge, read_mask(op, edge.source, active_lanes(&inst, edge.operation, op)));
                }
            }
            /* Both sides of VDUAL observe the state before this word. */
            for (unsigned j = 0; j < ins->write_count; ++j)
                if (ins->writes[j]) s.latest[ins->writes[j] & 255] = pc + 1;
        }
    }
    return GXP_SUCCESS;
}
