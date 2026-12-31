#include <gxp.h>
#include <string.h>

static GxpIrKind kind(const GxpOperation *op) {
    switch (op->opcode) {
    case GXP_OP_VMOV: case GXP_OP_LIMM: return GXP_IR_MOVE;
    case GXP_OP_VPCK: return GXP_IR_CONVERT;
    case GXP_OP_FADD: case GXP_OP_VADD: return GXP_IR_ADD;
    case GXP_OP_FMUL: case GXP_OP_VMUL: return GXP_IR_MUL;
    case GXP_OP_FMAD: case GXP_OP_VMAD: case GXP_OP_VMAD2:
    case GXP_OP_VMAD3: case GXP_OP_VMAD4: return GXP_IR_MAD;
    case GXP_OP_VDP: case GXP_OP_VDP3: case GXP_OP_VDP4: case GXP_OP_VSSQ: return GXP_IR_DOT;
    case GXP_OP_VMIN: return GXP_IR_MIN;
    case GXP_OP_VMAX: return GXP_IR_MAX;
    case GXP_OP_VFRC: case GXP_OP_FSUBFLR: return GXP_IR_FRACT;
    case GXP_OP_FRCP: case GXP_OP_VRCP: return GXP_IR_RCP;
    case GXP_OP_FRSQ: case GXP_OP_VRSQ: return GXP_IR_RSQ;
    case GXP_OP_FLOG: case GXP_OP_VLOG: return GXP_IR_LOG;
    case GXP_OP_FEXP: case GXP_OP_VEXP: return GXP_IR_EXP;
    case GXP_OP_VMOVC: case GXP_OP_VMOVCU8: return GXP_IR_SELECT;
    case GXP_OP_AND: return GXP_IR_AND;
    case GXP_OP_OR: return GXP_IR_OR;
    case GXP_OP_XOR: return GXP_IR_XOR;
    case GXP_OP_SHL: return GXP_IR_SHL;
    case GXP_OP_SHR: return GXP_IR_SHR;
    case GXP_OP_ASR: return GXP_IR_ASR;
    case GXP_OP_ROL: return GXP_IR_ROL;
    case GXP_OP_VDSX: return GXP_IR_DDX;
    case GXP_OP_VDSY: return GXP_IR_DDY;
    case GXP_OP_BR: case GXP_OP_BA: return op->details.branch.save_link ? GXP_IR_CALL : GXP_IR_BRANCH;
    case GXP_OP_RET: return GXP_IR_RETURN;
    case GXP_OP_KILL: return GXP_IR_KILL;
    case GXP_OP_PHAS: return GXP_IR_PHASE;
    case GXP_OP_EMIT: return GXP_IR_EMIT;
    case GXP_OP_SMLSI: return GXP_IR_REPEAT_CONTROL;
    case GXP_OP_NOP: return GXP_IR_NOP;
    case GXP_OP_VTST: return GXP_IR_TEST;
    case GXP_OP_VTSTMSK: return GXP_IR_TEST_MASK;
    case GXP_OP_SMP: return GXP_IR_SAMPLE;
    case GXP_OP_SMP_SPEC: case GXP_OP_WDF: return GXP_IR_SAMPLE_SPEC;
    case GXP_OP_LDA: case GXP_OP_LDL: case GXP_OP_LDT: return GXP_IR_LOAD;
    case GXP_OP_STA: case GXP_OP_STL: case GXP_OP_STT: return GXP_IR_STORE;
    default: return GXP_IR_OPAQUE;
    }
}

static int direct(const GxpOperand *operand) {
    return operand->bank != GXP_BANK_NONE && operand->bank != GXP_BANK_INDEXED1 &&
           operand->bank != GXP_BANK_INDEXED2 && !memchr(operand->swizzle, '?', 5);
}

/* Banks that hold a coordinate or a level of detail. */
static int is_storage(GxpBank bank) {
    return bank == GXP_BANK_PRIMARY || bank == GXP_BANK_SECONDARY || bank == GXP_BANK_TEMP || bank == GXP_BANK_INTERNAL;
}

/* Whether both sources of a derivative name the same lanes. Others are not known to have a meaning. */
static int is_repeated(const GxpOperation *op) {
    const GxpOperand *a = &op->sources[0], *b = &op->sources[1];
    if (op->source_count != 2 || a->bank != b->bank || a->value != b->value || a->format != b->format || a->negate != b->negate || a->absolute != b->absolute) return 0;
    for (unsigned i = 0; i < 4; ++i) if (op->write_mask >> i & 1 && a->swizzle[a->swizzle[1] ? i : 0] != b->swizzle[b->swizzle[1] ? i : 0]) return 0;
    return 1;
}

static void normalize(GxpIrOperation *dst, const GxpOperation *op, unsigned major) {
    GxpIrKind k = kind(op);
    if (k == GXP_IR_OPAQUE || ((k == GXP_IR_DDX || k == GXP_IR_DDY) && !is_repeated(op))) return;
    if (k < GXP_IR_BRANCH) {
        if (!direct(&op->destination)) return;
        for (unsigned j = 0; j < op->source_count; ++j)
            if (!direct(&op->sources[j])) return;
    }
    dst->kind = k;
    dst->predicate_destination = op->predicate_destination;
    dst->transfer_count = op->transfer_count;
    dst->transfer_bits = op->transfer_bits;
    dst->destination = op->destination;
    dst->source_count = op->source_count;
    memcpy(dst->sources, op->sources, sizeof dst->sources);
    dst->write_mask = op->write_mask;
    dst->comparison = op->comparison;
    dst->details = op->details;
    dst->branch_target = op->branch_target;
    dst->scale = op->scale;
    dst->saturate = op->saturate;
    if (op->opcode == GXP_OP_LIMM)
        dst->destination.format = dst->sources[0].format = GXP_FMT_U32;
    if (op->opcode == GXP_OP_LIMM || (k >= GXP_IR_AND && k <= GXP_IR_ROL))
        dst->write_mask = 1;
    if (k == GXP_IR_DDX || k == GXP_IR_DDY) dst->source_count = 1;
    if (k == GXP_IR_SAMPLE) {
        dst->write_mask = 0;
        int level = op->details.sample.lod > 0;
        if (op->details.sample.dimension == 1 && !op->details.sample.mode &&
            !op->details.sample.mask && !op->details.sample.minpack &&
            op->sources[0].format == GXP_FMT_F32 && is_storage(op->sources[0].bank) &&
            op->sources[1].bank == GXP_BANK_SECONDARY &&
            ((level && is_storage(op->sources[2].bank)) ||
             (op->details.sample.lod < 3 && op->sources[2].bank == GXP_BANK_IMMEDIATE && !op->sources[2].value)) &&
            (op->destination.format == GXP_FMT_F16 || op->destination.format == GXP_FMT_F32))
            dst->write_mask = 15;
    }
    if (k == GXP_IR_DOT) {
        dst->reduction_width = major == 4 || op->opcode == GXP_OP_VDP3 ? 3 : 4;
        if (op->opcode == GXP_OP_VSSQ) {
            dst->sources[1] = dst->sources[0];
            dst->source_count = 2;
        }
    }
    // The packed mask feeds four byte tests in a conditional move.
    if (op->opcode == GXP_OP_VTSTMSK && !op->details.test.group && !op->details.test.mask_type) {
        dst->destination.format = GXP_FMT_U8;
        dst->write_mask = 15;
    }
    /* Mask type 2 stores 1.0 or 0.0 in each lane of the compared type. */
    if (op->opcode == GXP_OP_VTSTMSK && !op->details.test.group && op->details.test.mask_type == 2) {
        int half = op->sources[0].format == GXP_FMT_F16;
        dst->destination.format = half ? GXP_FMT_F16 : GXP_FMT_F32;
        dst->write_mask = half || op->destination.bank == GXP_BANK_INTERNAL ? 15 : 3;
    }
    if (op->opcode == GXP_OP_VMOVCU8) dst->sources[0].format = GXP_FMT_U8;
    /* VMAD2 and moves enable whole words of a half vector, using bits x and z.
     * V16NMAD arithmetic and packs enable each half lane separately. */
    if ((!major || major == 7) && dst->destination.bank != GXP_BANK_INTERNAL &&
        dst->destination.format == GXP_FMT_F16) {
        unsigned mask = dst->write_mask;
        dst->write_mask = (uint8_t)((mask & 1 ? 3 : 0) | (mask & 4 ? 12 : 0));
    }
}

GxpResult gxp_lift(const GxpInstruction *inst, const GxpRepeatState *state,
                   unsigned iteration, GxpIrPacket *out) {
    if (!out) return GXP_INVALID_ARGUMENT;
    *out = (GxpIrPacket){0};
    if (!inst || !state || inst->operation_count > 2) return GXP_INVALID_ARGUMENT;
    const GxpOperation *ops = inst->operations;
    if (iteration > ops->repeat_count || iteration >= 16) return GXP_OUT_OF_RANGE;
    out->word = inst->word;
    out->condition = inst->condition;
    out->status = inst->status;
    out->iteration = (uint8_t)iteration;
    out->operation_count = inst->operation_count ? inst->operation_count : 1;
    out->end = iteration == ops->repeat_count && ops->end;
    for (unsigned k = 0; k < inst->operation_count; ++k) {
        if (ops[k].source_count > 3) return GXP_INVALID_ARGUMENT;
        out->operations[k].opcode = ops[k].opcode;
    }
    if (inst->status != GXP_USSE_DECODED) return GXP_SUCCESS;
    GxpOperation expanded;
    if (gxp_repeat_operation(state, inst, iteration, &expanded)) ops = &expanded;
    else if (ops->repeat_count) return GXP_SUCCESS;
    for (unsigned k = 0; k < inst->operation_count; ++k)
        normalize(&out->operations[k], &ops[k], (unsigned)(inst->word >> 59));
    return GXP_SUCCESS;
}
