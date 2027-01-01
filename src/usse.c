#include <gxp.h>
#include <stdio.h>
#include <string.h>

/* Bit positions count from the low end of the little-endian instruction. */
static unsigned bits(uint64_t word, unsigned low, unsigned width) {
    return (unsigned)(word >> low) & ((1u << width) - 1);
}

static const char *const predicate_names[] = {"", "p0", "p1", "p2", "p3", "!p0", "!p1", "pn", "!p2"};
static const GxpPredicate vector_predicates[] = {
    GXP_PRED_ALWAYS, GXP_PRED_P0, GXP_PRED_P1, GXP_PRED_P2,
    GXP_PRED_NOT_P0, GXP_PRED_NOT_P1, GXP_PRED_NOT_P2, GXP_PRED_PN
};
static const GxpPredicate short_pred[] = {GXP_PRED_ALWAYS, GXP_PRED_P0, GXP_PRED_P1, GXP_PRED_NOT_P0};
static const GxpPredicate mad_pred[] = {GXP_PRED_ALWAYS, GXP_PRED_P0, GXP_PRED_NOT_P0, GXP_PRED_PN};
static const char *const opcode_names[] = {
    ".word", "VMAD2", "VMUL", "VADD", "VFRC", "VDSX", "VDSY", "VMIN",
    "VMAX", "VDP", "VMAD3", "VMAD4", "VDP3", "VDP4", "VMAD", "VSSQ",
    "VMOV", "FRSQ", "FRCP", "FMAD", "FADD", "FMUL", "FSUBFLR", "FEXP",
    "FLOG", "VRCP", "VRSQ", "VLOG", "VEXP", "VMOVC", "VMOVCU8", "VPCK",
    "VTST", "VTSTMSK", "AND", "OR", "XOR", "SHL", "ROL", "SHR",
    "ASR", "RLP", "SOP2", "SOP3", "SOP2M", "I8MAD", "I16MAD", "I32MAD",
    "I8MAD2", "I32MAD2", "SMP", "LDA", "LDL", "LDT", "LD?", "STA",
    "STL", "STT", "ST?", "PHAS", "EMIT", "LIMM", "SMLSI", "SMBO",
    "KILL", "DEPTHF", "PCOEFF", "PTOFF", "NOP", "RET", "BR", "BA", "SMP_SPEC", "WDF",
};

static GxpOperand operand(GxpBank bank, uint32_t value) {
    GxpOperand result = {0};
    result.bank = bank;
    result.value = value;
    return result;
}

static void select_lanes(GxpOperand *src, const char *selection, unsigned modifier) {
    unsigned count = 0;
    for (; count < 4 && selection[count]; ++count) src->swizzle[count] = selection[count];
    src->swizzle[count] = 0;
    src->negate = (uint8_t)(modifier & 1);
    src->absolute = (uint8_t)(modifier >> 1);
}

static void set_format(GxpOperation *op, GxpFormat format) {
    op->destination.format = format;
    for (unsigned i = 0; i < op->source_count; ++i) op->sources[i].format = format;
}
static const char *const modifiers[] = {"", "-", "abs:", "-abs:"};
static const char *const lanes[] = {
    "xxxx", "yyyy", "zzzz", "wwww", "xyzw", "yzww", "xyzz", "xxyz",
    "xyxy", "xywz", "zxyw", "zwzw", "yzxz", "xxyy", "xzww", "xyz1"
};
static const char *const masks[] = {
    "-", "x", "y", "xy", "z", "xz", "yz", "xyz",
    "w", "xw", "yw", "xyw", "zw", "xzw", "yzw", "xyzw"
};

static const char *vector_lanes(unsigned four, unsigned ext, unsigned index) {
    static const char *const four_ext[] = {
        "yzxw", "zwxy", "xzwy", "yyww", "wyzw", "wzwz", "xyzx", "zzww",
        "xwzx", "yyyx", "yyyz", "xzyw", "xxxy", "zyxw", "yyzz", "zzzy"
    };
    static const char *const three[] = {
        "xxx", "yyy", "zzz", "www", "xyz", "yzw", "xxy", "xyx",
        "yyx", "yyz", "zxy", "xzy", "yzx", "zyx", "zzy", "xy1"
    };
    static const char *const three_ext[] = {
        "xyy", "yxy", "xxz", "yxx", "xy0", "x10", "000", "111",
        "hhh", "222", "x00", "?", "?", "?", "?", "?"
    };
    if (four) return ext ? four_ext[index] : lanes[index];
    return ext ? three_ext[index] : three[index];
}

static void swizzle(char dst[5], unsigned value) {
    for (unsigned i = 0; i < 4; ++i) dst[i] = "xyzw012h"[bits(value, 3 * i, 3)];
    dst[4] = 0;
}

static void format_register(char dst[16], GxpOperand reg) {
    static const char *const prefixes[] = {"", "r", "o", "pa", "sa", "idx1:", "idx2:", "index",
                                           "i", "c", "global", "#", "p"};
    if (reg.bank == GXP_BANK_NONE || (unsigned)reg.bank > GXP_BANK_PREDICATE) {
        memcpy(dst, "?", 2);
        return;
    }
    /* Every decode names several registers, so avoid a format call for each. */
    for (const char *prefix = prefixes[reg.bank]; *prefix; ++prefix) *dst++ = *prefix;
    char digits[10];
    unsigned count = 0;
    uint32_t value = reg.value;
    do digits[count++] = (char)('0' + value % 10); while (value /= 10);
    while (count) *dst++ = digits[--count];
    *dst = 0;
}

/* The high temporary registers alias internal registers. Special and immediate
 * sources keep their encoded numbers even in double-register instructions. */
static GxpOperand reg(char dst[16], GxpStream stream, int dest, unsigned bank,
                      unsigned number, unsigned width, int paired) {
    static const GxpBank writes[] = {GXP_BANK_TEMP, GXP_BANK_OUTPUT, GXP_BANK_PRIMARY, GXP_BANK_INDEXED1,
                                     GXP_BANK_SECONDARY, GXP_BANK_NONE, GXP_BANK_INDEX, GXP_BANK_INDEXED2};
    static const GxpBank reads[] = {GXP_BANK_TEMP, GXP_BANK_OUTPUT, GXP_BANK_PRIMARY, GXP_BANK_SECONDARY,
                                    GXP_BANK_INDEXED1, GXP_BANK_NONE, GXP_BANK_IMMEDIATE, GXP_BANK_INDEXED2};
    GxpBank kind = dest ? writes[bank] : reads[bank];
    if (bank == 5) {
        kind = (number & 64) ? GXP_BANK_GLOBAL : GXP_BANK_CONSTANT;
        number &= 63;
    } else if (dest || bank != 6) {
        unsigned limit = (1u << width) - (paired ? 8 : 4);
        if (paired) number *= 2;
        if (bank == 0 && number >= limit) {
            kind = GXP_BANK_INTERNAL;
            number = (number - limit) >> paired;
        } else if (stream == GXP_SECONDARY && kind == GXP_BANK_PRIMARY) {
            kind = GXP_BANK_SECONDARY;
        }
    }
    GxpOperand result = operand(kind, number);
    format_register(dst, result);
    return result;
}

/* Each constant slot stores 64 bits, read as two F32 or four F16 components.
 * Slots 0..33 hold F32 values: 0 and 1, powers of two from 2 to 65536 and from
 * 1/2 to 1/65536, then e, sqrt(2), pi, integer range scales and sine series
 * coefficients. Slots 34..49 repeat the useful ones in half precision. */
static const uint32_t constants[50][2] = {
    {0x00000000, 0x00000000}, {0x00000000, 0x3f800000}, {0x3f800000, 0x00000000}, {0x3f800000, 0x3f800000},
    {0x40000000, 0x40800000}, {0x41000000, 0x41800000}, {0x42000000, 0x42800000}, {0x43000000, 0x43800000},
    {0x44000000, 0x44800000}, {0x45000000, 0x45800000}, {0x46000000, 0x46800000}, {0x47000000, 0x47800000},
    {0x3f000000, 0x3e800000}, {0x3e000000, 0x3d800000}, {0x3d000000, 0x3c800000}, {0x3c000000, 0x3b800000},
    {0x3b000000, 0x3a800000}, {0x3a000000, 0x39800000}, {0x39000000, 0x38800000}, {0x38000000, 0x37800000},
    {0x402df854, 0x3ebc5ab2}, {0x3fb504f3, 0x3f3504f3}, {0x40490fdb, 0x3fc90fdb}, {0x3f490fdb, 0x3ec90fdb},
    {0x40c90fdb, 0x41490fdb}, {0x41c90fdb, 0x00000000}, {0x37800000, 0x38000000}, {0x37800080, 0x38000100},
    {0x35d00d01, 0x37b60b61}, {0x39888889, 0x3b2aaaab}, {0x3caaaaab, 0x3e000000}, {0x3f000000, 0x3f800000},
    {0x00000000, 0x3c000000}, {0x00000000, 0x00000000}, {0x3c003c00, 0x3c003c00}, {0x44004000, 0x4c004800},
    {0x54005000, 0x5c005800}, {0x64006000, 0x6c006800}, {0x74007000, 0x00007800}, {0x34003800, 0x2c003000},
    {0x24002800, 0x1c002000}, {0x14001800, 0x0c001000}, {0x04000800, 0x00000000}, {0x35e2416f, 0x00000000},
    {0x39a83da8, 0x00000000}, {0x3e484248, 0x36483a48}, {0x4a484648, 0x00004e48}, {0x00000000, 0x00000000},
    {0x00000000, 0x19550c44}, {0x30002555, 0x3c003800}
};

int gxp_constant(const GxpOperand *operand, unsigned component, float *value) {
    if (!operand || !value || component > 3) return 0;
    int half = operand->format == GXP_FMT_F16;
    if (!half && operand->format != GXP_FMT_F32) return 0;
    unsigned word = component >> half;
    uint32_t raw;
    if (operand->bank == GXP_BANK_IMMEDIATE && !word) {
        raw = operand->value;
    } else if (operand->bank == GXP_BANK_CONSTANT && word < 2 &&
               operand->value < sizeof constants / sizeof *constants) {
        raw = constants[operand->value][word];
    } else return 0;
    if (half) {
        /* Rebias a binary16 value. Subnormal halves are normal floats. */
        unsigned h = raw >> (16 * (component & 1)) & 0xffff;
        unsigned exponent = h >> 10 & 31, fraction = h & 1023;
        raw = (h & 0x8000u) << 16;
        if (exponent == 31) raw |= 0x7f800000u | fraction << 13;
        else if (exponent) raw |= (exponent + 112) << 23 | fraction << 13;
        else if (fraction) {
            exponent = 113;
            while (!(fraction & 1024)) { fraction <<= 1; --exponent; }
            raw |= exponent << 23 | (fraction & 1023) << 13;
        }
    }
    memcpy(value, &raw, sizeof *value);
    return 1;
}

#define FIELD(low, width) bits(w, low, width)
#define FLAG(pos) FIELD(pos, 1)
/* A set first character asks for the operand text. See gxp_disasm. */
#define ARGS(...) ((void)(out->operands[0] && snprintf(out->operands, sizeof out->operands, __VA_ARGS__)))

static const char *dual_lanes(unsigned four, unsigned ext, unsigned index) {
    static const char *const constants[2][4] = {
        {"000", "hhh", "111", "222"}, {"0000", "hhhh", "1111", "2222"}
    };
    static const char *const extra[] = {"xzy", "yzx", "zyx", "zzy", "xy1"};
    if (!ext && index >= 12) return constants[four][index - 12];
    if (ext && four && index >= 11) return lanes[index];
    if (ext && !four && index >= 6) return index < 11 ? extra[index - 6] : "?";
    return vector_lanes(four, ext, index);
}

/* Slot U is banked. Slots 0..2 refer to internal registers. The second
 * operation gets the slots left by the first, in encoding-specific order. */
static int decode_dual(uint64_t w, GxpStream stream, GxpDual *out, GxpOperation operations[2]) {
    static const GxpOpcode names[] = {
        GXP_OP_VMAD, GXP_OP_VDP, GXP_OP_VSSQ, GXP_OP_VMUL, GXP_OP_VADD, GXP_OP_VMOV, GXP_OP_FRSQ, GXP_OP_FRCP,
        GXP_OP_FMAD, GXP_OP_FADD, GXP_OP_FMUL, GXP_OP_FSUBFLR, GXP_OP_FEXP, GXP_OP_FLOG
    };
    static const unsigned arity[] = {3,2,1,2,2,1,1,1,3,2,2,2,1,1};
    static const char *const first[3][4] = {
        {"U","0","1","2"}, {"U1","0U","01",NULL}, {"U12","0U2","01U","012"}
    };
    /* Rows indexed by (primary arity - 1, secondary arity - 1). */
    static const char *const second[3][3][4] = {
        {{"0","U","U","U"}, {"01","U1","0U","1U"}, {"012","U12","0U2","0U1"}},
        {{"0","1","U",NULL}, {"02","12","2U",NULL}},
        {{"0","1","2","U"}}
    };
    if (!out) return 0;
    *out = (GxpDual){0};
    if (FIELD(60, 4) != 2 || (stream != GXP_PRIMARY && stream != GXP_SECONDARY)) return 0;
    unsigned four = FLAG(59), half = FLAG(53), config = FIELD(16, 2);
    unsigned op[2] = {FIELD(44, 3) + 8 * (!four && FLAG(54)), FIELD(18, 3) + 8 * FLAG(43)};
    if (op[0] >= 14 || op[1] >= 14 || !op[1]) return 0;
    unsigned n = arity[op[0]], m = arity[op[1]];
    const char *layout[] = {first[n - 1][config], second[n - 1][m - 1][config]};
    if (!layout[0] || !layout[1]) return 0;

    unsigned internal[] = {FIELD(10, 2), FIELD(12, 2), n == 1 ? 2 : FIELD(14, 2)};
    const char *swz[] = {
        dual_lanes(four, 0, FIELD(38, 4)), dual_lanes(four, FLAG(52), FIELD(34, 4)),
        four ? "xyzw" : "xyz", dual_lanes(four, n == 1 && FLAG(15), FIELD(48, 4))
    };
    unsigned mod[] = {0, FLAG(58), 0, FLAG(47) + 2 * (n == 1 && FLAG(14))};
    GxpDual result = {0};
    result.half_precision = (uint8_t)half;
    result.vector_width = (uint8_t)(3 + four);
    for (unsigned k = 0; k < 2; ++k) {
        int vector_store = op[k] == 0 || (op[k] >= 3 && op[k] <= 5);
        int vector_load = op[k] <= 5;
        GxpDualOperation *operation = &result.operations[k];
        GxpOperation *ir = &operations[k];
        ir->opcode = names[op[k]];
        operation->mnemonic = opcode_names[ir->opcode];
        char *dest = operation->dst;
        unsigned mask;
        if (FLAG(42) != k) {
            ir->destination = reg(dest, stream, 1, FIELD(32, 2), FIELD(21, 7), 7 + vector_store, vector_store);
            int internal_dest = FIELD(32, 2) == 0 && FIELD(21, 7) >= 124;
            mask = internal_dest ? (four ? 15 : 7)
                : (vector_store ? (half ? 15 : 3) : (half ? 3 : 1));
        } else {
            ir->destination = operand(GXP_BANK_INTERNAL, FIELD(28, 2));
            snprintf(dest, sizeof operation->dst, "i%u", FIELD(28, 2));
            mask = FIELD(7, 3) + 8 * (four && FLAG(54));
        }
        ir->write_mask = operation->write_mask = (uint8_t)mask;
        for (const char *p = layout[k]; *p; ++p) {
            unsigned slot = *p == 'U' ? 3u : (unsigned)(*p - '0');
            if (*swz[slot] == '?') return 0;
            GxpDualSource *source = &operation->sources[operation->source_count++];
            source->slot = (GxpDualSlot)slot;
            source->negate = (uint8_t)(mod[slot] & 1);
            source->absolute = (uint8_t)(mod[slot] >> 1);
            snprintf(source->swizzle, sizeof source->swizzle, "%.*s", vector_load ? 4 : 1, swz[slot]);
            GxpOperand *input = &ir->sources[ir->source_count++];
            if (slot == 3)
                *input = reg(source->reg, stream, 0, FIELD(30, 2), FIELD(0, 7), 7 + vector_load, vector_load);
            else {
                *input = operand(GXP_BANK_INTERNAL, internal[slot]);
                snprintf(source->reg, sizeof source->reg, "i%u", internal[slot]);
            }
            select_lanes(input, source->swizzle, mod[slot]);
        }
        set_format(ir, half ? GXP_FMT_F16 : GXP_FMT_F32);
    }
    *out = result;
    return 1;
}

int gxp_decode_dual(uint64_t w, GxpStream stream, GxpDual *out) {
    GxpOperation operations[2] = {0};
    return decode_dual(w, stream, out, operations);
}

static void dual(GxpInstruction *out, GxpStream stream) {
    uint64_t w = out->word;
    out->mnemonic = "VDUAL";
    out->condition = mad_pred[FIELD(56, 2)];
    out->status = GXP_USSE_PARTIAL;
    ARGS("op1=%u op2=%u config=%u", FIELD(44, 3) + 8 * (!FLAG(59) && FLAG(54)),
         FIELD(18, 3) + 8 * FLAG(43), FIELD(16, 2));
    GxpDual pair;
    if (!decode_dual(w, stream, &pair, out->operations)) {
        out->operations[0] = out->operations[1] = (GxpOperation){0};
        return;
    }
    out->operation_count = 2;
    char part[2][92];
    for (unsigned k = 0; k < 2; ++k) {
        const GxpDualOperation *op = &pair.operations[k];
        int used = snprintf(part[k], sizeof part[k], "%s %s.%s", op->mnemonic, op->dst, masks[op->write_mask]);
        for (unsigned j = 0; j < op->source_count; ++j) {
            const GxpDualSource *src = &op->sources[j];
            if (used < 0 || (size_t)used >= sizeof part[k]) return;
            int count = snprintf(part[k] + used, sizeof part[k] - used, ", %s%s.%s",
                                 modifiers[src->negate + 2 * src->absolute], src->reg, src->swizzle);
            if (count < 0 || (size_t)count >= sizeof part[k] - used) return;
            used += count;
        }
    }
    ARGS("%s %s || %s", pair.half_precision ? "F16" : "F32", part[0], part[1]);
    out->status = GXP_USSE_DECODED;
}

static void bitwise(GxpInstruction *out, GxpStream stream) {
    GxpOperation *ir = out->operations;
    static const GxpOpcode ops[4][2] = {
        {GXP_OP_AND,GXP_OP_OR}, {GXP_OP_XOR,GXP_OP_XOR}, {GXP_OP_SHL,GXP_OP_ROL}, {GXP_OP_SHR,GXP_OP_ASR}
    };
    uint64_t w = out->word;
    unsigned width = FLAG(34) ? 16 : 32;
    unsigned rot = FIELD(38, 5) % width;
    unsigned bank = FIELD(28, 2) + 4 * FLAG(48);
    out->condition = (GxpPredicate)(FIELD(56, 3));
    ir->opcode = ops[FIELD(59, 3) - 2][FLAG(35)];
    char dst[16], a[16], b[16], rhs[40];
    ir->destination = reg(dst, stream, 1, FIELD(32, 2) + 4 * FLAG(51), FIELD(21, 7), 7, 0);
    ir->sources[0] = reg(a, stream, 0, FIELD(30, 2) + 4 * FLAG(49), FIELD(7, 7), 7, 0);
    if (bank == 6) {
        uint32_t value = FIELD(0, 7) | FIELD(14, 7) << 7 | FIELD(36, 2) << 14;
        if (rot) value = (value << rot) | (value >> (width - rot));
        if (FLAG(43)) value = ~value;
        if (width == 16) value &= 0xffff;
        ir->sources[1] = operand(GXP_BANK_IMMEDIATE, value);
        snprintf(rhs, sizeof rhs, "#0x%x", (unsigned)value);
    } else {
        ir->sources[1] = reg(b, stream, 0, bank, FIELD(0, 7), 7, 0);
        ir->sources[1].rotate = (uint8_t)rot;
        ir->sources[1].invert = FLAG(43);
        snprintf(rhs, sizeof rhs, "%srol(%s,%u)", FLAG(43) ? "~" : "", b, rot);
    }
    ir->source_count = 2;
    ir->repeat_count = FIELD(44, 4);
    ir->end = FLAG(50);
    set_format(ir, width == 16 ? GXP_FMT_U16 : GXP_FMT_U32);
    ARGS("U%u %s, %s, %s repeat=%u%s", width, dst, a, rhs, FIELD(44, 4), FLAG(50) ? " end" : "");
}

static int slot_offset(uint64_t w, unsigned slot, unsigned iteration) {
    unsigned value = FIELD(24 - 8 * slot, 8);
    if (FLAG(35 - slot)) return (int)bits(value, 2 * (iteration % 4), 2);
    int step = value < 128 ? (int)value : (int)value - 256;
    return step * (int)iteration;
}

unsigned gxp_update_repeats(GxpRepeatState *state, const GxpInstruction *instruction) {
    if (!state || !instruction) return 0;
    uint64_t w = instruction->word;
    unsigned op = FIELD(59, 5);
    if (op == 31 && FIELD(52, 2) == 1 && FIELD(56, 3) == 2) {
        state->control = w;
        state->invalidated = 0;
        return 0;
    }
    if (instruction->status == GXP_USSE_UNKNOWN ||
        (op == 31 && ((FIELD(52, 3) == 0 && FIELD(38, 3) <= 2) ||
                      (FIELD(52, 2) == 1 && FIELD(56, 3) == 3)))) {
        /* A branch or unsupported addressing change breaks linear tracking. */
        state->control = 0;
        state->invalidated = 1;
        return 0;
    }
    if (!state->control) return 0;
    unsigned repeats;
    if (op == 3 && FIELD(47, 2) == 3) repeats = FIELD(44, 2);
    else if (op == 7 || op == 9 || op == 15) repeats = FIELD(44, 2);
    else if (op == 16 || (op >= 19 && op <= 21) || op == 26) repeats = FIELD(44, 3);
    else if (op == 30) repeats = FIELD(44, 4);
    else if (op == 6 || op == 8 || (op >= 10 && op <= 13)) repeats = FIELD(44, 4);
    else return 0;
    if (!repeats) return 0;
    for (unsigned i = 0; i <= repeats; ++i)
        for (unsigned slot = 0; slot < 4; ++slot)
            state->offsets[i][slot] = (int16_t)slot_offset(state->control, slot, i);
    return repeats + 1;
}

/* Apply offsets after bank aliasing. gpi is 1 for explicit internal inputs,
 * which advance only in internal and combined modes, -1 for vector
 * destinations and 0 for other operands. These follow the external rule even
 * when they name an internal register. Special banks take unscaled SMLSI steps. */
static void advance(GxpOperand *reg, const GxpRepeatState *state, unsigned slot,
                    unsigned mode, unsigned i, int scale, int gpi, unsigned limit) {
    if (reg->bank == GXP_BANK_IMMEDIATE || reg->bank == GXP_BANK_NONE) return;
    int internal = reg->bank == GXP_BANK_INTERNAL;
    int special = reg->bank == GXP_BANK_GLOBAL || reg->bank == GXP_BANK_CONSTANT;
    int step = 0;
    if (mode == 3) {
        if (gpi > 0) return;
        if (state->invalidated || (i >= 4 && bits(state->control, 35 - slot, 1))) {
            reg->bank = GXP_BANK_NONE;
            return;
        }
        step = state->control ? slot_offset(state->control, slot, i) : (int)i;
        if (!internal && !special) step *= scale;
    } else if (internal) {
        if (gpi > 0 ? mode == 1 || mode == 2 : mode != 1) step = (int)i;
    } else if (mode == 0 || mode == 2) step = 4 * (int)i;
    int64_t number = (int64_t)reg->value + step;
    if (number < 0 || number > (internal ? 3 : special ? 63 : (int)limit)) reg->bank = GXP_BANK_NONE;
    else reg->value = (uint32_t)number;
}

int gxp_repeat_operation(const GxpRepeatState *state, const GxpInstruction *instruction,
                         unsigned i, GxpOperation *out) {
    if (!out) return 0;
    *out = (GxpOperation){0};
    if (!state || !instruction || instruction->status != GXP_USSE_DECODED ||
        instruction->operation_count != 1) return 0;
    const GxpOperation *op = instruction->operations;
    unsigned major = bits(instruction->word, 59, 5);
    if (i > op->repeat_count || i >= 16 || op->source_count > 3) return 0;
    /* Entry 0 of a swizzled control also moves instructions without a repeat count. */
    int single = !op->repeat_count, vector = major >= 1 && major <= 3;
    if (single && (state->invalidated || !bits(state->control, 32, 4))) return 0;
    if (!(vector && (single || major == 3)) && (major < 6 || major == 9 || major > 13)) return 0;
    *out = *op;
    out->repeat_count = 0;
    unsigned mode = major == 3 && !single ? op->repeat_mode : 3;
    int dot = major == 3 && op->source_count == 2;
    GxpFormat fmt = op->sources[0].format;
    int floating = fmt == GXP_FMT_F16 || fmt == GXP_FMT_F32;
    unsigned limit = major == 6 ? 255 : 127;
    int scale = vector || major == 6 || ((major == 7 || major == 8) && floating) ? 2 : 1;
    if (dot) {
        unsigned mask = op->write_mask;
        unsigned shift = i % 4;
        out->write_mask = (uint8_t)(((mask << shift) | (mask >> (4 - shift))) & 15);
    } else {
        int dst_scale = major == 3 ? 4 : major == 8 ? 1 : scale;
        advance(&out->destination, state, 0, mode, i, dst_scale, vector ? -1 : 0, limit);
    }
    for (unsigned j = 0; j < op->source_count; ++j) {
        unsigned slot = j + (op->source_count == 3 ? 1 : 2);
        advance(&out->sources[j], state, slot, mode, i, scale, vector && slot != 2, limit);
    }
    return 1;
}

unsigned gxp_repeat_registers(const GxpRepeatState *state, const GxpInstruction *instruction,
                              GxpStream stream, GxpRepeatRow rows[16]) {
    if (!rows || (stream != GXP_PRIMARY && stream != GXP_SECONDARY)) return 0;
    unsigned i = 0;
    GxpOperation op;
    while (i < 16 && gxp_repeat_operation(state, instruction, i, &op)) {
        GxpRepeatRow *row = &rows[i++];
        *row = (GxpRepeatRow){0};
        row->mask = bits(instruction->word, 59, 5) >= 10 ? "" : masks[op.write_mask & 15];
        format_register(row->dst, op.destination);
        char *slots[] = {row->src0, row->src1, row->src2};
        for (unsigned j = 0; j < op.source_count; ++j)
            if (op.sources[j].bank != GXP_BANK_IMMEDIATE)
                format_register(slots[j + (op.source_count == 3 ? 0 : 1)], op.sources[j]);
    }
    return i;
}

static void smlsi(GxpInstruction *out) {
    GxpOperation *ir = out->operations;
    uint64_t w = out->word;
    char slots[4][20];
    for (unsigned i = 0; i < 4; ++i) {
        if (FLAG(35 - i))
            snprintf(slots[i], sizeof slots[i], "[%d,%d,%d,%d]", slot_offset(w, i, 0),
                     slot_offset(w, i, 1), slot_offset(w, i, 2), slot_offset(w, i, 3));
        else
            snprintf(slots[i], sizeof slots[i], "%+d", slot_offset(w, i, 1));
    }
    ir->opcode = GXP_OP_SMLSI;
    for (unsigned i = 0; i < 4; ++i) {
        ir->details.smlsi.swizzled[i] = FLAG(35 - i);
        ir->details.smlsi.value[i] = FIELD(24 - 8 * i, 8);
    }
    ARGS("dst=%s src0=%s src1=%s src2=%s limits=%u,%u,%u", slots[0], slots[1], slots[2],
         slots[3], FIELD(44, 4), FIELD(40, 4), FIELD(36, 4));
}


/* Many scalar, texture and control instructions share four 7-bit slots.
 * The source-zero selector has its own bank map. */
typedef struct {
    char dst[16], s0[16], s1[16], s2[16];
    GxpOperand destination, sources[3];
} Slots;

static Slots slots(uint64_t w, GxpStream stream, unsigned ext0, int paired) {
    Slots s;
    s.destination = reg(s.dst, stream, 1, FIELD(32, 2) + 4 * FLAG(51), FIELD(21, 7), 7 + paired, paired);
    s.sources[0] = reg(s.s0, stream, 0, 2 * FLAG(34) + ext0, FIELD(14, 7), 7 + paired, paired);
    s.sources[1] = reg(s.s1, stream, 0, FIELD(30, 2) + 4 * FLAG(49), FIELD(7, 7), 7 + paired, paired);
    s.sources[2] = reg(s.s2, stream, 0, FIELD(28, 2) + 4 * FLAG(48), FIELD(0, 7), 7 + paired, paired);
    return s;
}

/* Bit 6 of a direct register in a packed colour operation selects C10 lanes. */
static void packed_slot(GxpOperand *o, char text[16]) {
    int direct = o->bank >= GXP_BANK_TEMP && o->bank <= GXP_BANK_SECONDARY;
    if (!direct && o->bank != GXP_BANK_IMMEDIATE) return;
    o->format = direct && (o->value & 64) ? GXP_FMT_C10 : GXP_FMT_U8;
    o->value &= 63;
    format_register(text, *o);
}
static void packed_slots(Slots *s) {
    packed_slot(&s->destination, s->dst);
    packed_slot(&s->sources[0], s->s0);
    packed_slot(&s->sources[1], s->s1);
    packed_slot(&s->sources[2], s->s2);
}

static void use_slots(GxpOperation *ir, const Slots *s, int dest, unsigned first, unsigned count) {
    if (dest) ir->destination = s->destination;
    ir->source_count = (uint8_t)count;
    for (unsigned i = 0; i < count; ++i) ir->sources[i] = s->sources[first + i];
}

static void test_alu(GxpInstruction *out, GxpStream stream, int masked) {
    GxpOperation *ir = out->operations;
    static const char *const ops[4][16] = {
        {NULL,NULL,"VADD","VFRC","VRCP","VRSQ","VLOG","VEXP",
         "VDP","VMIN","VMAX","VDSX","VDSY","VMUL","VSUB",NULL},
        {NULL,NULL,NULL,NULL,NULL,NULL,"IADD16","ISUB16","IMUL16","IADDU16",
         "ISUBU16","IMULU16","IADD32","IADDU32","ISUB32","ISUBU32"},
        {"IADD8","ISUB8","IADDU8","ISUBU8","IMUL8","FPMUL8","IMULU8","FPADD8","FPSUB8"},
        {"AND","OR","XOR","SHL","SHR","ROL",NULL,"ASR"}
    };
    uint64_t w = out->word;
    unsigned group = FIELD(18, 2), op = FIELD(14, 4);
    unsigned channel = FIELD(36, 3), mask_type = FIELD(36, 2);
    const char *name = ops[group][op];
    ir->opcode = masked ? GXP_OP_VTSTMSK : GXP_OP_VTST;
    ir->details.test.group = (uint8_t)group;
    ir->details.test.alu = (uint8_t)op;
    ir->details.test.channel = masked ? 0 : (uint8_t)channel;
    ir->details.test.mask_type = masked ? (uint8_t)mask_type : 0;
    ir->details.test.sign = FIELD(42, 2);
    ir->details.test.zero = FIELD(40, 2);
    ir->details.test.combine_and = FLAG(39);
    ir->details.test.write_back = FLAG(20);
    out->condition = (GxpPredicate)(FIELD(56, 3));
    if (!name || (masked ? mask_type == 3 : channel >= 4)) {
        out->status = GXP_USSE_PARTIAL;
        ARGS("alu=%u:%u channel=%u", group, op, channel);
        return;
    }
    Slots s = slots(w, stream, 0, group == 0);
    use_slots(ir, &s, masked || FLAG(20), 1, 2);
    ir->repeat_count = FIELD(44, 2);
    ir->sources[0].negate = FLAG(50);
    if (!masked) ir->predicate_destination = operand(GXP_BANK_PREDICATE, FIELD(34, 2));
    if (!group) {
        if (FLAG(46)) select_lanes(&ir->sources[1], "xxxx", 0);
        ir->sources[0].format = ir->sources[1].format = FLAG(47) ? GXP_FMT_F32 : GXP_FMT_F16;
    }
    char target[48];
    if (masked)
        snprintf(target, sizeof target, "%s mask_type=%u", s.dst, mask_type);
    else
        snprintf(target, sizeof target, "p%u channel=%u dst=%s", FIELD(34, 2), channel, s.dst);
    static const char *const compare[3][3] = {
        {"always", "eq", "ne"}, {"negative", "le", "lt"}, {"positive", "ge", "gt"}
    };
    unsigned sign = FIELD(42, 2), zero = FIELD(40, 2);
    const char *condition = "?";
    if (sign < 3 && zero < 3) condition = compare[sign][zero];
    else out->status = GXP_USSE_PARTIAL;
    ARGS("%s%s %s, %s%s, %s%s test=%s sign=%u zero=%u combine=%s wb=%u repeat=%u",
         name, group ? "" : (FLAG(47) ? ".F32" : ".F16"), target, FLAG(50) ? "-" : "",
         s.s1, s.s2, !group && FLAG(46) ? ".xxxx" : "", condition, sign, zero,
         FLAG(39) ? "and" : "or", FLAG(20), FIELD(44, 2));
}

static void packed(GxpInstruction *out, GxpStream stream, unsigned op) {
    GxpOperation *ir = out->operations;
    static const char *const combine[] = {"add","sub","min","max"};
    uint64_t w = out->word;
    Slots s = slots(w, stream, 0, 0);
    packed_slots(&s);
    out->condition = short_pred[FIELD(57, 2)];
    use_slots(ir, &s, 1, op == 17 ? 0 : 1, op == 17 ? 3 : 2);
    ir->end = FLAG(50);
    if (op == 16) ir->repeat_count = FIELD(44, 3);
    if (op == 18) ir->write_mask = (uint8_t)(FIELD(44, 3) | FLAG(43) << 3);
    unsigned sel1 = FIELD(38, 3), sel2 = FIELD(35, 3);
    const char *end = FLAG(50) ? " end" : "";
    if (op == 16) {
        ir->opcode = GXP_OP_SOP2;
        ARGS("%s, %s, %s color=%s(%u,%u) alpha=%s(%u,%u) cmod=%u%u amod=%u%u srcmod=%u%u dstmod=%u repeat=%u%s",
             s.dst, s.s1, s.s2, combine[FIELD(18, 2)], sel1, sel2, combine[FIELD(16, 2)],
             FIELD(52, 2), FIELD(41, 2), FLAG(56), FLAG(47), FLAG(43), FLAG(34),
             FLAG(20), FLAG(15), FLAG(14), FIELD(44, 3), end);
    } else if (op == 17) {
        ir->opcode = GXP_OP_SOP3;
        if (FLAG(53) || FIELD(42, 2)) out->status = GXP_USSE_PARTIAL;
        ARGS("%s, %s, %s, %s color=%s(%u,%u) alpha=%s(%u) cmod=%u%u amod=%u dstmod=%u%s",
             s.dst, s.s0, s.s1, s.s2, combine[FIELD(52, 2)], sel1, sel2, combine[FIELD(41, 2)],
             FIELD(44, 2), FLAG(56), FLAG(47), FLAG(46), FLAG(43), end);
    } else {
        ir->opcode = GXP_OP_SOP2M;
        if (FLAG(40)) out->status = GXP_USSE_PARTIAL;
        ARGS("%s.%s, %s, %s color=%s alpha=%s sel=%u,%u mod=%u%u%s", s.dst,
             masks[ir->write_mask], s.s1, s.s2, combine[FIELD(52, 2)], combine[FIELD(41, 2)],
             sel1, sel2, FLAG(56), FLAG(47), end);
    }
}

static void integer_mad(GxpInstruction *out, GxpStream stream, unsigned op) {
    GxpOperation *ir = out->operations;
    uint64_t w = out->word;
    Slots s = slots(w, stream, op == 26 && FLAG(47), 0);
    if (op == 19 || op == 25) packed_slots(&s);
    out->condition = short_pred[FIELD(57, 2)];
    unsigned count = FIELD(44, 3);
    if (op != 25) {
        use_slots(ir, &s, 1, 0, 3);
        ir->repeat_count = (uint8_t)count;
        ir->end = FLAG(50);
    }
    if (op == 19 || op == 25) {
        ir->saturate = FLAG(43);
        if (op == 19) ir->sources[0].negate = FLAG(35);
    } else if (op == 26) {
        set_format(ir, FLAG(41) ? GXP_FMT_S32 : GXP_FMT_U32);
        ir->sources[1].negate = FLAG(40);
        ir->sources[2].negate = FLAG(39);
    } else {
        ir->saturate = FLAG(42);
        if (op == 20) {
            set_format(ir, FLAG(43) ? GXP_FMT_S16 : GXP_FMT_U16);
            ir->sources[2].negate = FLAG(53);
        } else set_format(ir, FLAG(43) ? GXP_FMT_S32 : GXP_FMT_U32);
    }
    const char *end = FLAG(50) ? " end" : "";
    switch (op) {
    case 19:
        ir->opcode = GXP_OP_I8MAD;
        ARGS("U8%s %s, %s%s, %s, %s csel=%u,%u,%u asel=%u cmod=%u%u%u amod=%u%u%u repeat=%u%s",
             FLAG(43) ? ".sat" : "", s.dst, FLAG(35) ? "-" : "", s.s0, s.s1, s.s2,
             FIELD(52, 2), FLAG(37), FLAG(36), FLAG(41), FLAG(42), FLAG(56), FLAG(47),
             FLAG(38), FLAG(39), FLAG(40), count, end);
        break;
    case 20:
        ir->opcode = GXP_OP_I16MAD;
        ARGS("%s%s %s, %s, %s, %s%s fmt=%u,%u upper8=%u,%u abs=%u shift=%u repeat=%u%s",
             FLAG(43) ? "S16" : "U16", FLAG(42) ? ".sat" : "", s.dst, s.s0, s.s1,
             FLAG(53) ? "-" : "", s.s2, FIELD(38, 2), FIELD(40, 2), FLAG(52), FLAG(37),
             FLAG(56), FIELD(35, 2), count, end);
        break;
    case 21:
        ir->opcode = GXP_OP_I32MAD;
        ARGS("%s%s %s, %s, %s, %s high=%u,%u,%u src2_type=%u repeat=%u%s",
             FLAG(43) ? "S32" : "U32", FLAG(42) ? ".sat" : "", s.dst, s.s0, s.s1, s.s2,
             FLAG(56), FLAG(53), FLAG(52), FIELD(38, 2), count, end);
        break;
    case 25:
        /* SDK mad.u8 displays src1 * src2 + src0. Color and alpha may
         * independently substitute src1 for the addend. Keep raw selectors. */
        ir->opcode = GXP_OP_I8MAD2;
        ir->destination = s.destination;
        ir->source_count = 3;
        for (unsigned j = 0; j < 3; ++j) ir->sources[j] = s.sources[(j + 1) % 3];
        ir->sources[2].negate = FLAG(35);
        ir->repeat_count = (uint8_t)count;
        ir->write_mask = 15;
        ir->details.mad8.color_select = (uint8_t)(FIELD(52, 2) | FLAG(37) << 2 | FLAG(36) << 3);
        ir->details.mad8.alpha_select = FLAG(41);
        ir->details.mad8.color_complement = (uint8_t)(FLAG(56) | FLAG(47) << 1 | FLAG(42) << 2);
        ir->details.mad8.alpha_complement = (uint8_t)(FLAG(39) | FLAG(40) << 1 | FLAG(38) << 2);
        out->status = GXP_USSE_PARTIAL;
        ARGS("U8%s %s, %s, %s, %s%s csel=%u asel=%u cmod=%u amod=%u repeat=%u",
             FLAG(43) ? ".sat" : "", s.dst, s.s1, s.s2, FLAG(35) ? "-" : "", s.s0,
             ir->details.mad8.color_select, ir->details.mad8.alpha_select,
             ir->details.mad8.color_complement, ir->details.mad8.alpha_complement, count);
        break;
    case 26:
        ir->opcode = GXP_OP_I32MAD2;
        out->condition = (GxpPredicate)(FIELD(56, 3));
        if (FLAG(53) || FIELD(42, 2) || FIELD(35, 4)) out->status = GXP_USSE_PARTIAL;
        ARGS("%s %s, %s, %s%s, %s%s sn=%u repeat=%u%s", FLAG(41) ? "S32" : "U32",
             s.dst, s.s0, FLAG(40) ? "-" : "", s.s1, FLAG(39) ? "-" : "", s.s2,
             FIELD(52, 2), count, end);
        break;
    }
}

static void sample_texture(GxpInstruction *out, GxpStream stream) {
    GxpOperation *ir = out->operations;
    static const char *const dim[] = {"1D", "2D", "cube", "reserved"};
    static const char *const lod[] = {"implicit", "bias", "explicit", "grad"};
    static const char *const mode[] = {"sample", "gather4", "info", "gather4.uv"};
    static const char *const coord[] = {"F32", "F16", "C10", "C10"};
    static const char *const format[] = {"native", "?", "F16", "F32"};
    uint64_t w = out->word;
    Slots s = slots(w, stream, FLAG(50), 1);
    const char *bank = FLAG(39) ? (stream == GXP_PRIMARY ? "pa" : "sa") : "r";
    out->condition = (GxpPredicate)(FIELD(56, 3));
    ir->opcode = GXP_OP_SMP;
    ir->details.sample.dimension = FIELD(42, 2);
    ir->details.sample.mode = FIELD(37, 2);
    ir->details.sample.lod = FIELD(40, 2);
    ir->details.sample.mask = FIELD(44, 2);
    ir->details.sample.drc = FIELD(32, 2);
    ir->details.sample.minpack = FLAG(51);
    use_slots(ir, &s, 0, 0, 3);
    ir->destination = operand(!FLAG(39) ? GXP_BANK_TEMP :
        (stream == GXP_PRIMARY ? GXP_BANK_PRIMARY : GXP_BANK_SECONDARY), FIELD(21, 7));
    ir->sources[0].format = FIELD(35, 2) >= 2 ? GXP_FMT_C10 : FLAG(35) ? GXP_FMT_F16 : GXP_FMT_F32;
    if (FIELD(40, 2) == 1 || FIELD(40, 2) == 2) ir->sources[2].format = ir->sources[0].format;
    if (FLAG(47)) ir->destination.format = FLAG(46) ? GXP_FMT_F32 : GXP_FMT_F16;
    if (FIELD(46, 2) == 1 || FIELD(42, 2) == 3) out->status = GXP_USSE_PARTIAL;
    ARGS("%s.%s %s%u, coord=%s.%s sampler=%s lod=%s aux=%s fmt=%s mask=%u drc=%u%s",
         dim[FIELD(42, 2)], mode[FIELD(37, 2)], bank, FIELD(21, 7), s.s0,
         coord[FIELD(35, 2)], s.s1, lod[FIELD(40, 2)], s.s2, format[FIELD(46, 2)],
         FIELD(44, 2), FIELD(32, 2), FLAG(51) ? " minpack" : "");
}

static void memory(GxpInstruction *out, GxpStream stream, int store) {
    GxpOperation *ir = out->operations;
    static const GxpOpcode names[2][4] = {{GXP_OP_LDA,GXP_OP_LDL,GXP_OP_LDT,GXP_OP_LD},{GXP_OP_STA,GXP_OP_STL,GXP_OP_STT,GXP_OP_ST}};
    static const char *const width[] = {"32","16","8","?"};
    uint64_t w = out->word;
    Slots s = slots(w, stream, FLAG(50), 0);
    unsigned addr = FIELD(42, 2), type = FIELD(36, 2);
    ir->opcode = names[store][addr];
    use_slots(ir, &s, 0, 0, 3);
    if (!store) ir->destination = operand(stream == GXP_SECONDARY ? GXP_BANK_SECONDARY :
        (FLAG(39) ? GXP_BANK_PRIMARY : GXP_BANK_TEMP), FIELD(21, 7));
    ir->transfer_count = (uint8_t)(FIELD(44, 4) + 1);
    ir->details.memory.mode = FIELD(40, 2);
    ir->details.memory.moe = FLAG(53);
    ir->details.memory.range = FLAG(38);
    ir->details.memory.decrement = FLAG(35);
    ir->details.memory.drc = FLAG(32);
    ir->transfer_bits = type < 3 ? (uint8_t)(32u >> type) : 0;
    out->condition = (GxpPredicate)(FIELD(56, 3));
    if (addr == 3 || type == 3) out->status = GXP_USSE_PARTIAL;
    const char *bank = stream == GXP_SECONDARY ? "sa" : (FLAG(39) ? "pa" : "r");
    char data[16];
    if (store) snprintf(data, sizeof data, "%s", s.s2);
    else snprintf(data, sizeof data, "%s%u", bank, FIELD(21, 7));
    ARGS("%s %s, base=%s offset=%s extra=%s mode=%u %s=%u range=%u dec=%u cache=%u%u drc=%u",
         width[type], data, s.s0, s.s1, store ? "0" : s.s2, FIELD(40, 2), FLAG(53) ? "moe" : "fetch",
         FIELD(44, 4) + 1, FLAG(38), FLAG(35), FLAG(51), FLAG(33), FLAG(32));
}

static void special(GxpInstruction *out, GxpStream stream) {
    GxpOperation *ir = out->operations;
    uint64_t w = out->word;
    unsigned op = FIELD(56, 3), category = FIELD(52, 2), flow = FIELD(38, 3);
    Slots s = slots(w, stream, FLAG(51), 0);
    const char *end = FLAG(50) ? " end" : "";
    if (op == 2 && FIELD(52, 3) == 4) {
        ir->opcode = GXP_OP_PHAS;
        ir->details.phase.immediate = FLAG(50);
        ir->details.phase.temps = FIELD(32, 8);
        ir->details.phase.wait = FIELD(40, 3);
        ir->details.phase.mode = FLAG(45);
        ir->details.phase.rate = FLAG(50) ? FIELD(43, 2) : FLAG(44);
        ir->details.phase.no_schedule = !FLAG(50) && FLAG(43);
        ir->end = FLAG(51);
        if (ir->details.phase.immediate) {
            ir->source_count = 1;
            ir->sources[0] = operand(GXP_BANK_IMMEDIATE, FIELD(0, 20));
        } else use_slots(ir, &s, 0, 1, 2);
        if (FLAG(50)) {
            ARGS("addr=0x%x temps=%u wait=%u mode=%u rate=%u%s", FIELD(0, 20), FIELD(32, 8),
                 FIELD(40, 3), FLAG(45), FIELD(43, 2), FLAG(51) ? " end" : "");
        } else {
            ARGS("%s, %s temps=%u wait=%u mode=%u nosched=%u%s", s.s1, s.s2,
                 FIELD(32, 8), FIELD(40, 3), FLAG(45), FLAG(43), FLAG(51) ? " end" : "");
        }
    } else if (op == 3 && category == 2) {
        unsigned sideband = FIELD(54, 2) << 12 | FIELD(35, 6) << 6 | FIELD(22, 6);
        ir->opcode = GXP_OP_EMIT;
        ir->details.emit.sideband = (uint16_t)sideband;
        ir->details.emit.target = FIELD(46, 2);
        ir->details.emit.task = FIELD(44, 2);
        ir->details.emit.increment = FIELD(32, 2);
        ir->details.emit.free_partition = FLAG(21);
        ir->details.emit.no_schedule = FLAG(43);
        use_slots(ir, &s, 0, 0, 3);
        ir->end = FLAG(50);
        ARGS("target=%u %s, %s, %s sideband=0x%x task/mte=%u incp=%u freep=%u%s%s",
             FIELD(46, 2), s.s0, s.s1, s.s2, sideband, FIELD(44, 2), FIELD(32, 2),
             FLAG(21), FLAG(43) ? " nosched" : "", end);
        if (FIELD(41, 2)) out->status = GXP_USSE_PARTIAL;
    } else if (op == 4 && category == 2) {
        uint32_t value = FIELD(0, 21) | FIELD(36, 5) << 21 | (uint32_t)FIELD(44, 6) << 26;
        ir->opcode = GXP_OP_LIMM;
        ir->destination = s.destination;
        ir->sources[0] = operand(GXP_BANK_IMMEDIATE, value);
        ir->source_count = 1;
        ir->end = FLAG(50);
        out->condition = (GxpPredicate)(FIELD(41, 3));
        ARGS("%s, #0x%08x%s", s.dst, (unsigned)value, end);
    } else if (op == 2 && category == 1) {
        smlsi(out);
    } else if (op == 3 && category == 1) {
        ir->opcode = GXP_OP_SMBO;
        for (unsigned i = 0; i < 4; ++i) ir->details.smbo.base[i] = (uint16_t)FIELD(36 - 12 * i, 12);
        ARGS("dst=%u src0=%u src1=%u src2=%u", FIELD(36, 12), FIELD(24, 12),
             FIELD(12, 12), FIELD(0, 12));
    } else if (op == 1 && category == 3) {
        ir->opcode = GXP_OP_KILL;
        /* KILL numbers its predicates differently from the short form. */
        static const GxpPredicate kill[] = {GXP_PRED_ALWAYS, GXP_PRED_NOT_P0, GXP_PRED_NOT_P1, GXP_PRED_P0};
        out->condition = kill[FIELD(41, 2)];
        if (FIELD(43, 9) || FIELD(28, 13) != 0x06f) out->status = GXP_USSE_PARTIAL;
    } else if (op == 3 && category == 3) {
        ir->opcode = GXP_OP_DEPTHF;
        ir->details.depth.feedback = FIELD(35, 2);
        ir->details.depth.two_sided = FLAG(37);
        out->condition = short_pred[FIELD(41, 2)];
        use_slots(ir, &s, 0, 0, 3);
        ir->end = FLAG(50);
        ARGS("%s, %s, %s feedback=%u two_sided=%u%s", s.s0, s.s1, s.s2,
             FIELD(35, 2), FLAG(37), end);
    } else if (op == 0 && category == 3) {
        ir->opcode = FLAG(47) ? GXP_OP_PTOFF : GXP_OP_PCOEFF;
        out->status = GXP_USSE_PARTIAL;
    } else if (!category && !FLAG(54) && flow == 5) {
        ir->opcode = GXP_OP_NOP;
        ir->end = FLAG(50);
        ARGS("%s%s", FLAG(43) ? "nosched" : "", FLAG(50) ? (FLAG(43) ? " end" : "end") : "");
    } else if (!category && !FLAG(54) && flow == 2) {
        ir->opcode = GXP_OP_RET;
        out->condition = (GxpPredicate)(op);
    } else if (!category && !FLAG(54) && flow < 2) {
        int offset = (int)FIELD(0, 20);
        if (flow && FLAG(19)) offset -= 1 << 20;
        ir->branch_target = offset;
        ir->details.branch.save_link = FLAG(41);
        ir->details.branch.pwait = FLAG(45);
        ir->details.branch.exception = FLAG(51);
        ir->details.branch.monitor = FLAG(42);
        ir->details.branch.any = FLAG(21);
        ir->details.branch.all = FLAG(20);
        ir->opcode = flow ? GXP_OP_BR : GXP_OP_BA;
        out->condition = (GxpPredicate)(op);
        ARGS("%s=%d%s%s%s%s%s%s", flow ? "offset" : "address", offset,
             FLAG(41) ? " savelink" : "", FLAG(45) ? " pwait" : "",
             FLAG(51) ? " exception" : "", FLAG(42) ? " monitor" : "",
             FLAG(21) ? " any" : "", FLAG(20) ? " all" : "");
    } else {
        out->status = GXP_USSE_UNKNOWN;
        ARGS("SPEC op=%u category=%u special=%u", op, category, FLAG(54));
    }
}

static GxpResult decode(GxpBytes code, GxpStream stream, size_t index, GxpInstruction *out, char text) {
    if (!out) return GXP_INVALID_ARGUMENT;
    *out = (GxpInstruction){0};
    out->operands[0] = text;
    if ((!code.data && code.size) || (stream != GXP_PRIMARY && stream != GXP_SECONDARY))
        return GXP_INVALID_ARGUMENT;
    if (code.size % 8) return GXP_INVALID_SIZE;
    if (index >= code.size / 8) return GXP_OUT_OF_RANGE;

    uint64_t w = 0;
    for (unsigned i = 0; i < 8; ++i) w |= (uint64_t)code.data[index * 8 + i] << (8 * i);
    out->word = w;
    GxpOperation *ir = out->operations;
    out->status = GXP_USSE_DECODED;
    unsigned op = FIELD(59, 5), pred = FIELD(56, 3);
    unsigned db = FIELD(32, 2) + 4 * FLAG(51);
    unsigned a = FIELD(30, 2) + 4 * FLAG(49);
    unsigned b = FIELD(28, 2) + 4 * FLAG(48);
    char dst[16], src1[16], src2[16], select[5];

    switch (op) {
    case 0: {
        static const char *const extra[3][4] = {
            {"xyzw", "yzxw", "xyww", "zwxy"},
            {"xyzw", "xyyz", "yyww", "wyzw"},
            {"xyzw", "xzww", "xxyz", "xyzz"}
        };
        unsigned s0 = FIELD(18, 2) + FLAG(53) * 4;
        unsigned s1 = FIELD(20, 2) + FLAG(44) * 4;
        unsigned s2 = FIELD(45, 3);
        char src0[16];
        ir->opcode = GXP_OP_VMAD2;
        out->condition = mad_pred[pred & 3];
        ir->destination = reg(dst, stream, 1, db, FIELD(22, 6), 7, 1);
        ir->sources[0] = reg(src0, stream, 0, FLAG(34) * 2, FIELD(12, 6), 7, 1);
        ir->sources[1] = reg(src1, stream, 0, a, FIELD(6, 6), 7, 1);
        ir->sources[2] = reg(src2, stream, 0, b, FIELD(0, 6), 7, 1);
        ir->source_count = 3;
        ir->write_mask = FIELD(39, 4);
        set_format(ir, FLAG(58) ? GXP_FMT_F16 : GXP_FMT_F32);
        select_lanes(&ir->sources[0], s0 < 4 ? lanes[s0] : extra[0][s0 - 4], 2 * FLAG(50));
        select_lanes(&ir->sources[1], s1 < 4 ? lanes[s1] : extra[1][s1 - 4], FIELD(37, 2));
        select_lanes(&ir->sources[2], s2 < 4 ? lanes[s2] : extra[2][s2 - 4], FIELD(35, 2));
        ARGS("%s.%s, %s%s.%s, %s%s.%s, %s%s.%s", dst, masks[FIELD(39, 4)],
             modifiers[2 * FLAG(50)], src0, s0 < 4 ? lanes[s0] : extra[0][s0 - 4],
             modifiers[FIELD(37, 2)], src1, s1 < 4 ? lanes[s1] : extra[1][s1 - 4],
             modifiers[FIELD(35, 2)], src2, s2 < 4 ? lanes[s2] : extra[2][s2 - 4]);
        break;
    }
    case 1:
    case 2: {
        static const GxpOpcode names[] = {GXP_OP_VMUL, GXP_OP_VADD, GXP_OP_VFRC, GXP_OP_VDSX, GXP_OP_VDSY, GXP_OP_VMIN, GXP_OP_VMAX, GXP_OP_VDP};
        ir->opcode = names[FIELD(12, 3)];
        out->condition = vector_predicates[pred];
        ir->destination = reg(dst, stream, 1, db, FIELD(22, 6), 7, 1);
        ir->sources[0] = reg(src1, stream, 0, a, FIELD(6, 6), 7, 1);
        ir->sources[1] = reg(src2, stream, 0, b, FIELD(0, 6), 7, 1);
        swizzle(select, FIELD(15, 7) | FIELD(34, 2) << 7 | FLAG(50) << 9 | FIELD(53, 2) << 10);
        ir->source_count = 2;
        ir->write_mask = FIELD(39, 4);
        set_format(ir, op == 1 ? GXP_FMT_F32 : GXP_FMT_F16);
        select_lanes(&ir->sources[0], select, FIELD(37, 2));
        select_lanes(&ir->sources[1], lanes[FIELD(44, 4)], 2 * FLAG(36));
        ARGS("%s %s.%s, %s%s.%s, %s%s.%s", op == 1 ? "F32" : "F16", dst,
             masks[FIELD(39, 4)], modifiers[FIELD(37, 2)], src1, select,
             modifiers[FLAG(36) * 2], src2, lanes[FIELD(44, 4)]);
        break;
    }
    case 3: {
        unsigned four = FLAG(52);
        const char *suffix = FLAG(50) ? " end" : "";
        const char *mod = modifiers[FLAG(38) + 2 * FLAG(37)];
        out->condition = vector_predicates[pred];
        ir->destination = reg(dst, stream, 1, db, FIELD(22, 6), 7, 1);
        ir->sources[FLAG(53)] = reg(src1, stream, 0, a, FIELD(0, 6), 7, 1);
        ir->write_mask = FIELD(39, 4);
        ir->repeat_count = FIELD(44, 2);
        ir->repeat_mode = FIELD(47, 2);
        ir->end = FLAG(50);
        if (FLAG(53)) {
            ir->opcode = four ? GXP_OP_VMAD4 : GXP_OP_VMAD3;
            const char *s0 = vector_lanes(four, FLAG(34), FIELD(18, 4));
            const char *s1 = vector_lanes(four, FLAG(10), FIELD(6, 4));
            const char *s2 = vector_lanes(four, FLAG(54), FIELD(14, 4));
            ir->source_count = 3;
            ir->sources[0] = operand(GXP_BANK_INTERNAL, FIELD(28, 2));
            ir->sources[2] = operand(GXP_BANK_INTERNAL, FIELD(12, 2));
            select_lanes(&ir->sources[0], s0, FLAG(11) + 2 * FLAG(46));
            select_lanes(&ir->sources[1], s1, FLAG(38) + 2 * FLAG(37));
            select_lanes(&ir->sources[2], s2, FLAG(36) + 2 * FLAG(35));
            if (*s0 == '?' || *s1 == '?' || *s2 == '?') out->status = GXP_USSE_PARTIAL;
            ARGS("%s.%s, %si%u.%s, %s%s.%s, %si%u.%s repeat=%u mode=%u%s",
                 dst, masks[FIELD(39, 4)], modifiers[FLAG(11) + 2 * FLAG(46)], FIELD(28, 2),
                 s0, mod, src1, s1, modifiers[FLAG(36) + 2 * FLAG(35)], FIELD(12, 2),
                 s2, FIELD(44, 2), FIELD(47, 2), suffix);
        } else {
            ir->opcode = four ? GXP_OP_VDP4 : GXP_OP_VDP3;
            ir->details.dot.clip_enabled = FLAG(54);
            ir->details.dot.clip_plane = FIELD(34, 3);
            swizzle(select, FIELD(6, 12));
            if (!four) select[3] = 0;
            ir->source_count = 2;
            ir->sources[1] = operand(GXP_BANK_INTERNAL, FIELD(28, 2));
            select_lanes(&ir->sources[0], select, FLAG(38) + 2 * FLAG(37));
            select_lanes(&ir->sources[1], vector_lanes(four, 0, FIELD(18, 4)), 2 * FLAG(46));
            char clip[16] = "";
            if (FLAG(54)) snprintf(clip, sizeof clip, " clip=%u", FIELD(34, 3));
            ARGS("%s.%s, %s%s.%s, %si%u.%s repeat=%u mode=%u%s%s", dst, masks[FIELD(39, 4)],
                 mod, src1, select, modifiers[2 * FLAG(46)], FIELD(28, 2),
                 vector_lanes(four, 0, FIELD(18, 4)), FIELD(44, 2), FIELD(47, 2), clip, suffix);
        }
        set_format(ir, GXP_FMT_F32);
        break;
    }
    case 4:
    case 5:
        dual(out, stream);
        break;
    case 6: {
        static const GxpOpcode ops[] = {GXP_OP_VRCP, GXP_OP_VRSQ, GXP_OP_VLOG, GXP_OP_VEXP};
        static const char *const types[] = {"F32", "F16", "C10", "?"};
        ir->opcode = ops[FIELD(41, 2)];
        out->condition = (GxpPredicate)(pred);
        ir->destination = reg(dst, stream, 1, db, FIELD(21, 7), 8, 1);
        ir->sources[0] = reg(src1, stream, 0, a, FIELD(7, 7), 8, 1);
        static const GxpFormat formats[] = {GXP_FMT_F32, GXP_FMT_F16, GXP_FMT_C10, GXP_FMT_NONE};
        ir->source_count = 1;
        ir->write_mask = FIELD(0, 4);
        ir->repeat_count = FIELD(44, 4);
        ir->end = FLAG(50);
        ir->destination.format = formats[FIELD(53, 2)];
        ir->sources[0].format = formats[FIELD(39, 2)];
        char component[] = {"xyzw"[FIELD(35, 2)], 0};
        select_lanes(&ir->sources[0], component, FIELD(37, 2));
        ARGS("%s %s.%s, %s %s%s.%c repeat=%u%s", types[FIELD(53, 2)], dst,
             masks[FIELD(0, 4)], types[FIELD(39, 2)], modifiers[FIELD(37, 2)],
             src1, "xyzw"[FIELD(35, 2)], FIELD(44, 4), FLAG(50) ? " end" : "");
        if (FIELD(53, 2) == 3 || FIELD(39, 2) == 3) out->status = GXP_USSE_PARTIAL;
        break;
    }
    case 7: {
        static const char *const types[] = {"S8", "S16", "S32", "C10", "F16", "F32", "U8", "U16"};
        unsigned fmt = FIELD(40, 3);
        int paired = fmt >= 3 && fmt <= 5;
        out->condition = (GxpPredicate)(pred);
        unsigned move = FIELD(46, 2);
        if (fmt >= 6) out->status = GXP_USSE_PARTIAL;
        const char *swz = paired ? lanes[FIELD(35, 4)] : "x";
        ir->destination = reg(dst, stream, 1, db, FIELD(18, 6), paired ? 7 : 6, paired);
        ir->sources[move != 0] = reg(src1, stream, 0, a, FIELD(6, 6), paired ? 7 : 6, paired);
        static const GxpFormat formats[] = {GXP_FMT_S8, GXP_FMT_S16, GXP_FMT_S32, GXP_FMT_C10,
                                            GXP_FMT_F16, GXP_FMT_F32, GXP_FMT_U8, GXP_FMT_U16};
        ir->write_mask = FIELD(24, 4);
        if (fmt == 2) {
            if (FIELD(24, 4) == 15 && FIELD(35, 4) == 4) ir->write_mask = 1;
            else out->status = GXP_USSE_PARTIAL;
        }
        ir->repeat_count = FIELD(44, 2);
        ir->source_count = move ? 3 : 1;
        ir->end = FLAG(50);
        select_lanes(&ir->sources[move != 0], swz, 0);
        if (move == 3) {
            out->status = GXP_USSE_UNKNOWN;
        } else if (move) {
            static const char *const compare[] = {"==", "!=", "<", "<="};
            char src0[16];
            ir->sources[0] = reg(src0, stream, 0, 2 * FLAG(34), FIELD(12, 6), paired ? 7 : 6, paired);
            ir->sources[2] = reg(src2, stream, 0, b, FIELD(0, 6), paired ? 7 : 6, paired);
            ir->comparison = (GxpComparison)(GXP_COMPARE_EQ + FLAG(54) * 2 + FLAG(39));
            select_lanes(&ir->sources[0], FLAG(53) ? swz : paired ? "xyzw" : "x", 0);
            select_lanes(&ir->sources[2], swz, 0);
            ir->opcode = move == 1 ? GXP_OP_VMOVC : GXP_OP_VMOVCU8;
            ARGS("%s %s.%s, %s.%s %s 0 ? %s.%s : %s.%s repeat=%u%s", types[fmt], dst,
                 masks[FIELD(24, 4)], src0, FLAG(53) ? swz : (paired ? "xyzw" : "x"),
                 compare[FLAG(54) * 2 + FLAG(39)], src1, swz, src2, swz, FIELD(44, 2), FLAG(50) ? " end" : "");
        } else {
            ir->opcode = GXP_OP_VMOV;
            ARGS("%s %s.%s, %s.%s repeat=%u%s", types[fmt], dst, masks[FIELD(24, 4)],
                 src1, swz, FIELD(44, 2), FLAG(50) ? " end" : "");
        }
        set_format(ir, formats[fmt]);
        break;
    }
    case 8: {
        static const char *const types[] = {"U8", "S8", "O8", "U16", "S16", "F16", "F32", "C10"};
        unsigned fmt = FIELD(41, 3);
        ir->opcode = GXP_OP_VPCK;
        out->condition = (GxpPredicate)(pred);
        ir->destination = reg(dst, stream, 1, db, FIELD(21, 7), 7, 0);
        unsigned first = fmt == 6 ? FLAG(7) : FLAG(1);
        if (fmt == 6) {
            ir->sources[0] = reg(src1, stream, 0, a, FIELD(8, 6), 7, 1);
            ir->sources[1] = reg(src2, stream, 0, b, FIELD(1, 6), 7, 1);
        } else {
            if ((fmt == 7 && FIELD(38, 3) < 5) || (fmt < 5 && FIELD(38, 3) == 7))
                out->status = GXP_USSE_PARTIAL;
            if (fmt == 5 || fmt == 7) ir->sources[0] = reg(src1, stream, 0, a, FIELD(8, 6), 7, 1);
            else ir->sources[0] = reg(src1, stream, 0, a, FIELD(7, 7), 7, 0);
        }
        static const GxpFormat formats[] = {GXP_FMT_U8, GXP_FMT_S8, GXP_FMT_O8, GXP_FMT_U16,
                                            GXP_FMT_S16, GXP_FMT_F16, GXP_FMT_F32, GXP_FMT_C10};
        ir->source_count = fmt == 6 ? 2 : 1;
        ir->write_mask = FIELD(34, 4);
        ir->scale = FLAG(18);
        ir->end = FLAG(50);
        ir->repeat_count = FIELD(44, 4);
        set_format(ir, formats[fmt]);
        ir->destination.format = formats[FIELD(38, 3)];
        char packed_lanes[] = {"xyzw"[first * 2 + FLAG(0)], "xyzw"[FIELD(16, 2)],
                               "xyzw"[FIELD(14, 2)], "xyzw"[FIELD(19, 2)], 0};
        /* Conversions between normalized U8 and floats keep positional selectors. */
        unsigned to = FIELD(38, 3);
        int unorm = FLAG(18) && ((fmt == 0 && (to == 5 || to == 6)) || (to == 0 && (fmt == 5 || fmt == 6)));
        if (!unorm && (fmt < 5 || to < 5 || (fmt == 7 && to == 7))) {
            char order[4];
            memcpy(order, packed_lanes, sizeof order);
            for (unsigned lane = 0, k = 0; lane < 4; ++lane)
                packed_lanes[lane] = order[FIELD(34, 4) >> lane & 1 ? k++ : 0];
        }
        select_lanes(&ir->sources[0], packed_lanes, 0);
        ARGS("%s %s.%s, %s %s%s%s.%s repeat=%u%s%s",
                 types[FIELD(38, 3)], dst, masks[FIELD(34, 4)], types[fmt], src1, fmt == 6 ? "+" : "",
                 fmt == 6 ? src2 : "", packed_lanes, FIELD(44, 4),
                 FLAG(18) ? " scale" : "", FLAG(50) ? " end" : "");
        break;
    }
    case 9:
    case 15:
        test_alu(out, stream, op == 15);
        break;
    case 10:
    case 11:
    case 12:
    case 13:
        bitwise(out, stream);
        break;
    case 14: {
        Slots s = slots(w, stream, 0, 0);
        ir->opcode = GXP_OP_RLP;
        use_slots(ir, &s, 1, 1, 1);
        set_format(ir, FLAG(34) ? GXP_FMT_U16 : GXP_FMT_U32);
        ir->write_mask = FLAG(34) ? 3 : 1;
        ir->sources[1] = operand(GXP_BANK_PREDICATE, FIELD(14, 2));
        ir->source_count = 2;
        ir->repeat_count = FIELD(44, 4);
        out->condition = (GxpPredicate)(pred);
        out->status = GXP_USSE_PARTIAL;
        ARGS("%s %s, %s, p%u repeat=%u", FLAG(34) ? "U16" : "U32", s.dst, s.s1,
             FIELD(14, 2), ir->repeat_count);
        break;
    }
    case 16:
    case 17:
    case 18:
        packed(out, stream, op);
        break;
    case 19:
    case 20:
    case 21:
    case 25:
    case 26:
        integer_mad(out, stream, op);
        break;
    case 28:
        sample_texture(out, stream);
        break;
    case 29:
    case 30:
        memory(out, stream, op == 30);
        break;
    case 31:
        if ((w & ~UINT64_C(0x80100000000)) == UINT64_C(0xf920000000000000)) {
            /* Waits for what was issued on one counter. Directly behind a sample it belongs to that sample. */
            unsigned drc = FIELD(32,1);
            if (stream == GXP_PRIMARY && index && code.data[index*8-1] == 0xe0 && (code.data[index*8-4]&3) == drc) {
                ir->opcode = GXP_OP_SMP_SPEC;
                ir->details.sample.drc = (uint8_t)drc;
                ARGS("op=1 category=2 bit43=%u", FLAG(43));
            } else {
                ir->opcode = GXP_OP_WDF;
                ir->details.memory.drc = (uint8_t)drc;
                ARGS("drc=%u", drc);
            }
        } else special(out, stream);
        break;
    default:
        out->status = GXP_USSE_UNKNOWN;
        break;
    }
    out->predicate = predicate_names[out->condition];
    if (op != 4 && op != 5) {
        out->mnemonic = opcode_names[ir->opcode];
        if (ir->opcode == GXP_OP_VMAD2) out->mnemonic = FLAG(58) ? "VMAD2.F16" : "VMAD2.F32";
        out->operation_count = ir->opcode != GXP_OP_UNKNOWN;
        if (!out->operation_count) *ir = (GxpOperation){0};
    }
    return GXP_SUCCESS;
}

GxpResult gxp_disasm(GxpBytes code, GxpStream stream, size_t index, GxpInstruction *out) {
    GxpResult result = decode(code, stream, index, out, 1);
    if (out && out->operands[0] == 1) out->operands[0] = 0;
    return result;
}

GxpResult gxp_decode(GxpBytes code, GxpStream stream, size_t index, GxpInstruction *out) {
    return decode(code, stream, index, out, 0);
}
