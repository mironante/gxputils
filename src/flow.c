#include <gxp.h>

static GxpFlowExit classify(const GxpInstruction *inst) {
    const GxpOperation *op = inst->operations;
    if (!inst->operation_count) return GXP_FLOW_UNKNOWN;
    switch (op->opcode) {
    case GXP_OP_BR:
    case GXP_OP_BA:
        return op->details.branch.save_link ? GXP_FLOW_CALL : GXP_FLOW_BRANCH;
    case GXP_OP_RET: return GXP_FLOW_RETURN;
    case GXP_OP_KILL: return GXP_FLOW_KILL;
    case GXP_OP_PHAS: return GXP_FLOW_NEXT; /* Phase metadata, not a stream exit. */
    default: return op->end ? GXP_FLOW_END : GXP_FLOW_NEXT;
    }
}

/* A fragment program with a pixel test runs in phases. PHAS names the event
 * that starts the next phase, and seven means that no phase follows. An end
 * marker before another PHAS therefore continues instead of leaving. */
static int next_phase(GxpBytes code, GxpStream stream, uint32_t pc, unsigned wait) {
    GxpInstruction next;
    return stream == GXP_PRIMARY && wait == 1 && pc + 1 < code.size / 8 &&
           gxp_disasm(code, stream, pc + 1, &next) == GXP_SUCCESS &&
           next.operations[0].opcode == GXP_OP_PHAS;
}

/* Compilers can skip a shared output pack by branching past the last word.
 * Accept that exit only after a complete half vector was packed into PA0. */
static int writes_color(GxpBytes code, GxpStream stream, uint32_t pc) {
    GxpInstruction inst;
    if (gxp_disasm(code, stream, pc, &inst) != GXP_SUCCESS || inst.status != GXP_USSE_DECODED) return 0;
    const GxpOperation *op = inst.operations;
    return op->opcode == GXP_OP_VPCK && inst.condition == GXP_PRED_ALWAYS && !op->repeat_count &&
           op->destination.bank == GXP_BANK_PRIMARY && !op->destination.value &&
           op->destination.format == GXP_FMT_F16 && op->write_mask == 15;
}

static uint32_t find_block(const GxpBasicBlock *blocks, uint32_t count, uint32_t pc) {
    uint32_t lo = 0, hi = count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (blocks[mid].first < pc) lo = mid + 1;
        else hi = mid;
    }
    return lo < count && blocks[lo].first == pc ? lo : UINT32_MAX;
}

/* Iterative DFS. States 1 through 3 are active nodes, recording which edge to
 * try next. An edge to an active ancestor closes a cycle, even for self-loops. */
static void traverse(GxpBasicBlock *blocks, uint32_t count) {
    uint32_t index = 0;
    blocks[0].reachable = 1;
    while (index != UINT32_MAX) {
        GxpBasicBlock *b = &blocks[index];
        uint32_t next;
        if (b->reachable == 1) {
            b->reachable = 2;
            next = b->target;
        } else if (b->reachable == 2 && b->fallthrough) {
            b->reachable = 3;
            next = index + 1;
        } else {
            b->reachable = 4;
            index = b->parent;
            continue;
        }
        if (next == UINT32_MAX) continue;
        if (!blocks[next].reachable) {
            blocks[next].parent = index;
            blocks[next].reachable = 1;
            index = next;
        } else if (blocks[next].reachable != 4) {
            blocks[next].loop_header = 1;
        }
    }
    for (uint32_t i = 0; i < count; ++i) blocks[i].reachable = blocks[i].reachable != 0;
}

GxpResult gxp_control_flow(GxpBytes code, GxpStream stream, GxpBasicBlock *blocks,
                           size_t capacity, size_t *count) {
    if (!count) return GXP_INVALID_ARGUMENT;
    *count = 0;
    if ((stream != GXP_PRIMARY && stream != GXP_SECONDARY) ||
        (code.size && (!code.data || !blocks))) return GXP_INVALID_ARGUMENT;
    size_t words = code.size / 8;
    if (code.size % 8 || words >= UINT32_MAX || words > SIZE_MAX / sizeof *blocks ||
        capacity < words) return GXP_INVALID_SIZE;
    if (!words) return GXP_SUCCESS;

    /* Before compaction, first is a leader flag and target is a stream PC. */
    for (size_t i = 0; i < words; ++i) blocks[i] = (GxpBasicBlock){0};
    blocks[0].first = 1;
    unsigned wait = 7;
    for (uint32_t pc = 0; pc < words; ++pc) {
        GxpInstruction inst;
        GxpResult result = gxp_disasm(code, stream, pc, &inst);
        if (result != GXP_SUCCESS) return result;
        const GxpOperation *op = inst.operations;
        GxpBasicBlock *b = &blocks[pc];
        b->parent = b->target = UINT32_MAX;
        b->exit_kind = classify(&inst);
        if (op->opcode == GXP_OP_PHAS) wait = op->details.phase.wait;
        else if (b->exit_kind == GXP_FLOW_END && inst.condition == GXP_PRED_ALWAYS &&
                 next_phase(code, stream, pc, wait)) b->exit_kind = GXP_FLOW_NEXT;
        b->incomplete = inst.status != GXP_USSE_DECODED;
        if (b->exit_kind == GXP_FLOW_BRANCH || b->exit_kind == GXP_FLOW_CALL) {
            int64_t target = op->branch_target;
            if (op->opcode == GXP_OP_BR) target += pc;
            if (target >= 0 && (uint64_t)target < words) {
                b->target = (uint32_t)target;
                blocks[b->target].first = 1;
            } else if (target == (int64_t)words && pc && stream == GXP_PRIMARY &&
                       op->opcode == GXP_OP_BR && inst.condition == GXP_PRED_ALWAYS &&
                       b->exit_kind == GXP_FLOW_BRANCH) {
                if (writes_color(code, stream, pc-1)) b->exit_kind = GXP_FLOW_END;
                else b->incomplete = 1;
            } else b->incomplete = 1;
        }
        if (pc + 1 < words) {
            if (b->exit_kind != GXP_FLOW_NEXT) blocks[pc + 1].first = 1;
            b->fallthrough = b->exit_kind == GXP_FLOW_NEXT || b->exit_kind == GXP_FLOW_CALL ||
                b->exit_kind == GXP_FLOW_UNKNOWN || inst.condition != GXP_PRED_ALWAYS;
        }
    }

    uint32_t n = 0, start = 0;
    uint8_t incomplete = 0;
    for (uint32_t pc = 0; pc < words; ++pc) {
        incomplete |= blocks[pc].incomplete;
        if (pc + 1 < words && !blocks[pc + 1].first) continue;
        GxpBasicBlock b = blocks[pc];
        b.first = start;
        b.last = pc;
        b.incomplete = incomplete;
        blocks[n++] = b;
        start = pc + 1;
        incomplete = 0;
    }
    for (uint32_t i = 0; i < n; ++i)
        if (blocks[i].target != UINT32_MAX)
            blocks[i].target = find_block(blocks, n, blocks[i].target);
    traverse(blocks, n);
    *count = n;
    return GXP_SUCCESS;
}
