#include <gxp.h>
#include <stdio.h>

/* Bit positions count from the low end of the little-endian instruction. */
static unsigned bits(uint64_t word, unsigned low, unsigned width) {
    return (unsigned)(word >> low) & ((1u << width) - 1);
}

static const char *const predicates[] = {"", "p0", "p1", "p2", "p3", "!p0", "!p1", "pn"};
static const char *const vector_predicates[] = {"", "p0", "p1", "p2", "!p0", "!p1", "!p2", "pn"};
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

/* The high temporary registers alias internal registers. Special and immediate
 * sources keep their encoded numbers even in double-register instructions. */
static void register_at(char dst[16], GxpStream stream, int dest, unsigned bank,
                        unsigned number, unsigned width, int paired, int external, int internal) {
    static const char *const writes[] = {"r", "o", "pa", "idx1:", "sa", "special", "index", "idx2:"};
    static const char *const reads[] = {"r", "o", "pa", "sa", "idx1:", "special", "#", "idx2:"};
    const char *prefix = dest ? writes[bank] : reads[bank];
    unsigned maximum = 127;
    int offset = external;
    if (bank == 5) {
        prefix = (number & 64) ? "global" : "c";
        number &= 63;
        maximum = 63;
        offset = internal;
    } else if (dest || bank != 6) {
        unsigned limit = (1u << width) - (paired ? 8 : 4);
        if (paired) number *= 2;
        if (bank == 0 && number >= limit) {
            prefix = "i";
            number = (number - limit) >> paired;
            maximum = 3;
            offset = internal;
        } else if (stream == GXP_SECONDARY) {
            prefix = "sa";
        }
    }
    int index = (int)number + offset;
    if (offset && (index < 0 || (unsigned)index > maximum))
        snprintf(dst, 16, "?");
    else
        snprintf(dst, 16, "%s%u", prefix, (unsigned)index);
}

static void reg(char dst[16], GxpStream stream, int dest, unsigned bank,
                unsigned number, unsigned width, int paired) {
    register_at(dst, stream, dest, bank, number, width, paired, 0, 0);
}

#define FIELD(low, width) bits(w, low, width)
#define FLAG(pos) FIELD(pos, 1)
#define ARGS(...) snprintf(out->operands, sizeof out->operands, __VA_ARGS__)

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
int gxp_decode_dual(uint64_t w, GxpStream stream, GxpDual *out) {
    static const char *const names[] = {
        "VMAD", "VDP", "VSSQ", "VMUL", "VADD", "VMOV", "FRSQ", "FRCP",
        "FMAD", "FADD", "FMUL", "FSUBFLR", "FEXP", "FLOG"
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
        operation->mnemonic = names[op[k]];
        char *dest = operation->dst;
        unsigned mask;
        if (FLAG(42) != k) {
            reg(dest, stream, 1, FIELD(32, 2), FIELD(21, 7), 7 + vector_store, vector_store);
            int internal_dest = FIELD(32, 2) == 0 && FIELD(21, 7) >= 124;
            mask = internal_dest ? (four ? 15 : 7)
                : (vector_store ? (half ? 15 : 3) : (half ? 3 : 1));
        } else {
            snprintf(dest, sizeof operation->dst, "i%u", FIELD(28, 2));
            mask = FIELD(7, 3) + 8 * (four && FLAG(54));
        }
        operation->write_mask = (uint8_t)mask;
        for (const char *p = layout[k]; *p; ++p) {
            unsigned slot = *p == 'U' ? 3u : (unsigned)(*p - '0');
            if (*swz[slot] == '?') return 0;
            GxpDualSource *source = &operation->sources[operation->source_count++];
            source->slot = (GxpDualSlot)slot;
            source->negate = (uint8_t)(mod[slot] & 1);
            source->absolute = (uint8_t)(mod[slot] >> 1);
            snprintf(source->swizzle, sizeof source->swizzle, "%.*s", vector_load ? 4 : 1, swz[slot]);
            if (slot == 3)
                reg(source->reg, stream, 0, FIELD(30, 2), FIELD(0, 7), 7 + vector_load, vector_load);
            else
                snprintf(source->reg, sizeof source->reg, "i%u", internal[slot]);
        }
    }
    *out = result;
    return 1;
}

static void dual(GxpInstruction *out, GxpStream stream) {
    static const char *const pred[] = {"", "p0", "p1", "!p0"};
    uint64_t w = out->word;
    out->mnemonic = "VDUAL";
    out->predicate = pred[FIELD(56, 2)];
    out->status = GXP_USSE_PARTIAL;
    ARGS("op1=%u op2=%u config=%u", FIELD(44, 3) + 8 * (!FLAG(59) && FLAG(54)),
         FIELD(18, 3) + 8 * FLAG(43), FIELD(16, 2));
    GxpDual pair;
    if (!gxp_decode_dual(w, stream, &pair)) return;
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
    static const char *const ops[4][2] = {
        {"AND","OR"}, {"XOR","XOR"}, {"SHL","ROL"}, {"SHR","ASR"}
    };
    uint64_t w = out->word;
    unsigned width = FLAG(34) ? 16 : 32;
    unsigned rot = FIELD(38, 5) % width;
    unsigned bank = FIELD(28, 2) + 4 * FLAG(48);
    out->predicate = predicates[FIELD(56, 3)];
    out->mnemonic = ops[FIELD(59, 3) - 2][FLAG(35)];
    char dst[16], a[16], b[16], rhs[40];
    reg(dst, stream, 1, FIELD(32, 2) + 4 * FLAG(51), FIELD(21, 7), 7, 0);
    reg(a, stream, 0, FIELD(30, 2) + 4 * FLAG(49), FIELD(7, 7), 7, 0);
    if (bank == 6) {
        uint32_t value = FIELD(0, 7) | FIELD(14, 7) << 7 | FIELD(36, 2) << 14;
        if (rot) value = (value << rot) | (value >> (width - rot));
        if (FLAG(43)) value = ~value;
        if (width == 16) value &= 0xffff;
        snprintf(rhs, sizeof rhs, "#0x%x", (unsigned)value);
    } else {
        reg(b, stream, 0, bank, FIELD(0, 7), 7, 0);
        snprintf(rhs, sizeof rhs, "%srol(%s,%u)", FLAG(43) ? "~" : "", b, rot);
    }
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

/* Fixed vector modes advance external vectors by four words, internal
 * registers by one. In SMLSI mode only ordinary banks use the multiplier. */
static void trace_reg(char dst[16], const GxpRepeatState *state, GxpStream stream,
                      unsigned slot, unsigned bank, unsigned number, int paired,
                      unsigned mode, unsigned i, int scale) {
    if (slot && bank == 6) return;
    int external = mode == 0 || mode == 2 ? (int)i * 4 : 0;
    int internal = mode == 1 || mode == 2 ? (int)i : 0;
    if (mode == 3) {
        if (state->invalidated || (i >= 4 && bits(state->control, 35 - slot, 1))) {
            snprintf(dst, 16, "?");
            return;
        }
        internal = state->control ? slot_offset(state->control, slot, i) : (int)i;
        external = internal * scale;
    }
    register_at(dst, stream, !slot, bank, number, paired < 0 ? 6 : 7, paired > 0, external, internal);
}

static void trace_gpi(char dst[16], unsigned index) {
    if (index > 3) snprintf(dst, 16, "?");
    else snprintf(dst, 16, "i%u", index);
}

unsigned gxp_repeat_registers(const GxpRepeatState *state, const GxpInstruction *instruction,
                              GxpStream stream, GxpRepeatRow rows[16]) {
    if (!state || !instruction || !rows || instruction->status != GXP_USSE_DECODED ||
        (stream != GXP_PRIMARY && stream != GXP_SECONDARY)) return 0;
    uint64_t w = instruction->word;
    unsigned op = FIELD(59, 5);
    if (op != 3 && op != 7 && op != 8 && (op < 10 || op > 13)) return 0;
    unsigned repeats = FIELD(44, op == 3 || op == 7 ? 2 : 4);
    if (!repeats) return 0;
    unsigned db = FIELD(32, 2) + 4 * FLAG(51);
    unsigned a = FIELD(30, 2) + 4 * FLAG(49);
    unsigned b = FIELD(28, 2) + 4 * FLAG(48);
    for (unsigned i = 0; i <= repeats; ++i) {
        GxpRepeatRow *row = &rows[i];
        *row = (GxpRepeatRow){.mask = ""};
        if (op == 3) {
            unsigned mode = FIELD(47, 2), mask = FIELD(39, 4);
            unsigned step = mode == 1 || mode == 2 ? i : 0;
            trace_reg(row->src1, state, stream, 2, a, FIELD(0, 6), 1, mode, i, 2);
            if (FLAG(53)) {
                trace_reg(row->dst, state, stream, 0, db, FIELD(22, 6), 1, mode, i, 4);
                trace_gpi(row->src0, FIELD(28, 2) + step);
                trace_gpi(row->src2, FIELD(12, 2) + step);
            } else {
                /* Dot products rotate the mask on a fixed destination. */
                reg(row->dst, stream, 1, db, FIELD(22, 6), 7, 1);
                mask = ((mask << i) | (mask >> (4 - i))) & 15;
                trace_gpi(row->src2, FIELD(28, 2) + step);
            }
            row->mask = masks[mask];
        } else if (op == 7) {
            unsigned fmt = FIELD(40, 3);
            /* Narrow moves use six-bit scalar numbers. */
            int paired = fmt >= 3 && fmt <= 5 ? 1 : -1;
            int scale = fmt == 4 || fmt == 5 ? 2 : 1;
            row->mask = masks[FIELD(24, 4)];
            trace_reg(row->dst, state, stream, 0, db, FIELD(18, 6), paired, 3, i, scale);
            trace_reg(row->src1, state, stream, 2, a, FIELD(6, 6), paired, 3, i, scale);
            if (FIELD(46, 2)) {
                trace_reg(row->src0, state, stream, 1, 2 * FLAG(34) + FLAG(50),
                          FIELD(12, 6), paired, 3, i, scale);
                trace_reg(row->src2, state, stream, 3, b, FIELD(0, 6), paired, 3, i, scale);
            }
        } else if (op == 8) {
            unsigned fmt = FIELD(41, 3);
            int paired = fmt == 5 || fmt == 6;
            row->mask = masks[FIELD(34, 4)];
            trace_reg(row->dst, state, stream, 0, db, FIELD(21, 7), 0, 3, i, 1);
            trace_reg(row->src1, state, stream, 2, a, paired ? FIELD(8, 6) : FIELD(7, 7),
                      paired, 3, i, paired ? 2 : 1);
            if (fmt == 6) trace_reg(row->src2, state, stream, 3, b, FIELD(1, 6), 1, 3, i, 2);
        } else {
            trace_reg(row->dst, state, stream, 0, db, FIELD(21, 7), 0, 3, i, 1);
            trace_reg(row->src1, state, stream, 2, a, FIELD(7, 7), 0, 3, i, 1);
            trace_reg(row->src2, state, stream, 3, b, FIELD(0, 7), 0, 3, i, 1);
        }
    }
    return repeats + 1;
}

static void smlsi(GxpInstruction *out) {
    uint64_t w = out->word;
    char slots[4][20];
    for (unsigned i = 0; i < 4; ++i) {
        if (FLAG(35 - i))
            snprintf(slots[i], sizeof slots[i], "[%d,%d,%d,%d]", slot_offset(w, i, 0),
                     slot_offset(w, i, 1), slot_offset(w, i, 2), slot_offset(w, i, 3));
        else
            snprintf(slots[i], sizeof slots[i], "%+d", slot_offset(w, i, 1));
    }
    out->mnemonic = "SMLSI";
    ARGS("dst=%s src0=%s src1=%s src2=%s limits=%u,%u,%u", slots[0], slots[1], slots[2],
         slots[3], FIELD(44, 4), FIELD(40, 4), FIELD(36, 4));
}

static const char *const short_pred[] = {"", "p0", "p1", "!p0"};

/* Many scalar, texture and control instructions share four 7-bit slots.
 * The source-zero selector has its own bank map. */
typedef struct {
    char dst[16], s0[16], s1[16], s2[16];
} Slots;

static Slots slots(uint64_t w, GxpStream stream, unsigned ext0, int paired) {
    Slots s;
    reg(s.dst, stream, 1, FIELD(32, 2) + 4 * FLAG(51), FIELD(21, 7), 7 + paired, paired);
    reg(s.s0, stream, 0, 2 * FLAG(34) + ext0, FIELD(14, 7), 7 + paired, paired);
    reg(s.s1, stream, 0, FIELD(30, 2) + 4 * FLAG(49), FIELD(7, 7), 7 + paired, paired);
    reg(s.s2, stream, 0, FIELD(28, 2) + 4 * FLAG(48), FIELD(0, 7), 7 + paired, paired);
    return s;
}

static void test_alu(GxpInstruction *out, GxpStream stream, int masked) {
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
    out->mnemonic = masked ? "VTSTMSK" : "VTST";
    out->predicate = predicates[FIELD(56, 3)];
    if (!name || (masked ? mask_type == 3 : channel >= 4)) {
        out->status = GXP_USSE_PARTIAL;
        ARGS("alu=%u:%u channel=%u", group, op, channel);
        return;
    }
    Slots s = slots(w, stream, 0, group == 0);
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
    static const char *const combine[] = {"add","sub","min","max"};
    uint64_t w = out->word;
    Slots s = slots(w, stream, 0, 0);
    out->predicate = short_pred[FIELD(57, 2)];
    unsigned sel1 = FIELD(38, 3), sel2 = FIELD(35, 3);
    const char *end = FLAG(50) ? " end" : "";
    if (op == 16) {
        out->mnemonic = "SOP2";
        ARGS("%s, %s, %s color=%s(%u,%u) alpha=%s(%u,%u) cmod=%u%u amod=%u%u srcmod=%u%u dstmod=%u repeat=%u%s",
             s.dst, s.s1, s.s2, combine[FIELD(18, 2)], sel1, sel2, combine[FIELD(16, 2)],
             FIELD(52, 2), FIELD(41, 2), FLAG(56), FLAG(47), FLAG(43), FLAG(34),
             FLAG(20), FLAG(15), FLAG(14), FIELD(44, 3), end);
    } else if (op == 17) {
        out->mnemonic = "SOP3";
        if (FLAG(53) || FIELD(42, 2)) out->status = GXP_USSE_PARTIAL;
        ARGS("%s, %s, %s, %s color=%s(%u,%u) alpha=%s(%u) cmod=%u%u amod=%u dstmod=%u%s",
             s.dst, s.s0, s.s1, s.s2, combine[FIELD(52, 2)], sel1, sel2, combine[FIELD(41, 2)],
             FIELD(44, 2), FLAG(56), FLAG(47), FLAG(46), FLAG(43), end);
    } else {
        out->mnemonic = "SOP2M";
        if (FLAG(40)) out->status = GXP_USSE_PARTIAL;
        ARGS("%s.%s, %s, %s color=%s alpha=%s sel=%u,%u mod=%u%u%s", s.dst,
             masks[FIELD(43, 4)], s.s1, s.s2, combine[FIELD(52, 2)], combine[FIELD(41, 2)],
             sel1, sel2, FLAG(56), FLAG(47), end);
    }
}

static void integer_mad(GxpInstruction *out, GxpStream stream, unsigned op) {
    uint64_t w = out->word;
    Slots s = slots(w, stream, op == 26 && FLAG(47), 0);
    out->predicate = short_pred[FIELD(57, 2)];
    unsigned count = FIELD(44, 3);
    const char *end = FLAG(50) ? " end" : "";
    switch (op) {
    case 19:
        out->mnemonic = "I8MAD";
        ARGS("U8%s %s, %s%s, %s, %s csel=%u,%u,%u asel=%u cmod=%u%u%u amod=%u%u%u repeat=%u%s",
             FLAG(43) ? ".sat" : "", s.dst, FLAG(35) ? "-" : "", s.s0, s.s1, s.s2,
             FIELD(52, 2), FLAG(37), FLAG(36), FLAG(41), FLAG(42), FLAG(56), FLAG(47),
             FLAG(38), FLAG(39), FLAG(40), count, end);
        break;
    case 20:
        out->mnemonic = "I16MAD";
        ARGS("%s%s %s, %s, %s, %s%s fmt=%u,%u upper8=%u,%u abs=%u shift=%u repeat=%u%s",
             FLAG(43) ? "S16" : "U16", FLAG(42) ? ".sat" : "", s.dst, s.s0, s.s1,
             FLAG(53) ? "-" : "", s.s2, FIELD(38, 2), FIELD(40, 2), FLAG(52), FLAG(37),
             FLAG(56), FIELD(35, 2), count, end);
        break;
    case 21:
        out->mnemonic = "I32MAD";
        ARGS("%s%s %s, %s, %s, %s high=%u,%u,%u src2_type=%u repeat=%u%s",
             FLAG(43) ? "S32" : "U32", FLAG(42) ? ".sat" : "", s.dst, s.s0, s.s1, s.s2,
             FLAG(56), FLAG(53), FLAG(52), FIELD(38, 2), count, end);
        break;
    case 25:
        /* The wiki confirms only the predicate, format and saturation bit. */
        out->mnemonic = "I8MAD2";
        out->status = GXP_USSE_PARTIAL;
        ARGS("U8%s", FLAG(43) ? ".sat" : "");
        break;
    case 26:
        out->mnemonic = "I32MAD2";
        out->predicate = predicates[FIELD(56, 3)];
        if (FLAG(53) || FIELD(42, 2) || FIELD(35, 4)) out->status = GXP_USSE_PARTIAL;
        ARGS("%s %s, %s, %s%s, %s%s sn=%u repeat=%u%s", FLAG(41) ? "S32" : "U32",
             s.dst, s.s0, FLAG(40) ? "-" : "", s.s1, FLAG(39) ? "-" : "", s.s2,
             FIELD(52, 2), count, end);
        break;
    }
}

static void sample_texture(GxpInstruction *out, GxpStream stream) {
    static const char *const dim[] = {"1D", "2D", "cube", "reserved"};
    static const char *const lod[] = {"implicit", "bias", "explicit", "grad"};
    static const char *const mode[] = {"sample", "gather4", "info", "gather4.uv"};
    static const char *const coord[] = {"F32", "F16", "C10", "C10"};
    static const char *const format[] = {"native", "?", "F16", "F32"};
    uint64_t w = out->word;
    Slots s = slots(w, stream, FLAG(50), 1);
    const char *bank = FLAG(39) ? (stream == GXP_PRIMARY ? "pa" : "sa") : "r";
    out->predicate = predicates[FIELD(56, 3)];
    out->mnemonic = "SMP";
    if (FIELD(46, 2) == 1 || FIELD(42, 2) == 3) out->status = GXP_USSE_PARTIAL;
    ARGS("%s.%s %s%u, coord=%s.%s sampler=%s lod=%s aux=%s fmt=%s mask=%u drc=%u%s",
         dim[FIELD(42, 2)], mode[FIELD(37, 2)], bank, FIELD(21, 7), s.s0,
         coord[FIELD(35, 2)], s.s1, lod[FIELD(40, 2)], s.s2, format[FIELD(46, 2)],
         FIELD(44, 2), FIELD(32, 2), FLAG(51) ? " minpack" : "");
}

static void memory(GxpInstruction *out, GxpStream stream, int store) {
    static const char *const names[2][4] = {{"LDA","LDL","LDT","LD?"},{"STA","STL","STT","ST?"}};
    static const char *const width[] = {"32","16","8","?"};
    uint64_t w = out->word;
    Slots s = slots(w, stream, FLAG(50), 0);
    unsigned addr = FIELD(42, 2), type = FIELD(36, 2);
    out->mnemonic = names[store][addr];
    out->predicate = predicates[FIELD(56, 3)];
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
    uint64_t w = out->word;
    unsigned op = FIELD(56, 3), category = FIELD(52, 2), flow = FIELD(38, 3);
    Slots s = slots(w, stream, FLAG(51), 0);
    const char *end = FLAG(50) ? " end" : "";
    if (op == 2 && FIELD(52, 3) == 4) {
        out->mnemonic = "PHAS";
        if (FLAG(50)) {
            ARGS("addr=0x%x temps=%u wait=%u mode=%u rate=%u%s", FIELD(0, 20), FIELD(32, 8),
                 FIELD(40, 3), FLAG(45), FIELD(43, 2), FLAG(51) ? " end" : "");
        } else {
            ARGS("%s, %s temps=%u wait=%u mode=%u nosched=%u%s", s.s1, s.s2,
                 FIELD(32, 8), FIELD(40, 3), FLAG(45), FLAG(43), FLAG(51) ? " end" : "");
        }
    } else if (op == 3 && category == 2) {
        unsigned sideband = FIELD(54, 2) << 12 | FIELD(35, 6) << 6 | FIELD(22, 6);
        out->mnemonic = "EMIT";
        ARGS("target=%u %s, %s, %s sideband=0x%x task/mte=%u incp=%u freep=%u%s%s",
             FIELD(46, 2), s.s0, s.s1, s.s2, sideband, FIELD(44, 2), FIELD(32, 2),
             FLAG(21), FLAG(43) ? " nosched" : "", end);
        if (FIELD(41, 2)) out->status = GXP_USSE_PARTIAL;
    } else if (op == 4 && category == 2) {
        uint32_t value = FIELD(0, 21) | FIELD(36, 5) << 21 | (uint32_t)FIELD(44, 6) << 26;
        out->mnemonic = "LIMM";
        out->predicate = predicates[FIELD(41, 3)];
        ARGS("%s, #0x%08x%s", s.dst, (unsigned)value, end);
    } else if (op == 2 && category == 1) {
        smlsi(out);
    } else if (op == 3 && category == 1) {
        out->mnemonic = "SMBO";
        ARGS("dst=%u src0=%u src1=%u src2=%u", FIELD(36, 12), FIELD(24, 12),
             FIELD(12, 12), FIELD(0, 12));
    } else if (op == 1 && category == 3) {
        out->mnemonic = "KILL";
        out->predicate = short_pred[FIELD(41, 2)];
        if (FIELD(43, 9) || FIELD(28, 13) != 0x06f) out->status = GXP_USSE_PARTIAL;
    } else if (op == 3 && category == 3) {
        out->mnemonic = "DEPTHF";
        out->predicate = short_pred[FIELD(41, 2)];
        reg(s.s0, stream, 0, 2 * FLAG(34) + FLAG(51), FIELD(14, 7), 7, 1);
        ARGS("%s, %s, %s feedback=%u two_sided=%u%s", s.s0, s.s1, s.s2,
             FIELD(35, 2), FLAG(37), end);
    } else if (op == 0 && category == 3) {
        out->mnemonic = FLAG(47) ? "PTOFF" : "PCOEFF";
        out->status = GXP_USSE_PARTIAL;
    } else if (!category && !FLAG(54) && flow == 5) {
        out->mnemonic = "NOP";
        ARGS("%s%s", FLAG(43) ? "nosched" : "", FLAG(50) ? (FLAG(43) ? " end" : "end") : "");
    } else if (!category && !FLAG(54) && flow == 2) {
        out->mnemonic = "RET";
        out->predicate = predicates[op];
    } else if (!category && !FLAG(54) && flow < 2) {
        int offset = (int)FIELD(0, 20);
        if (flow && FLAG(19)) offset -= 1 << 20;
        out->mnemonic = flow ? "BR" : "BA";
        out->predicate = predicates[op];
        ARGS("%s=%d%s%s%s%s%s%s", flow ? "offset" : "address", offset,
             FLAG(41) ? " savelink" : "", FLAG(45) ? " pwait" : "",
             FLAG(51) ? " exception" : "", FLAG(42) ? " monitor" : "",
             FLAG(21) ? " any" : "", FLAG(20) ? " all" : "");
    } else {
        out->status = GXP_USSE_UNKNOWN;
        ARGS("SPEC op=%u category=%u special=%u", op, category, FLAG(54));
    }
}

GxpResult gxp_disasm(GxpBytes code, GxpStream stream, size_t index, GxpInstruction *out) {
    if (!out) return GXP_INVALID_ARGUMENT;
    *out = (GxpInstruction){0};
    if ((!code.data && code.size) || (stream != GXP_PRIMARY && stream != GXP_SECONDARY))
        return GXP_INVALID_ARGUMENT;
    if (code.size % 8) return GXP_INVALID_SIZE;
    if (index >= code.size / 8) return GXP_OUT_OF_RANGE;

    uint64_t w = 0;
    for (unsigned i = 0; i < 8; ++i) w |= (uint64_t)code.data[index * 8 + i] << (8 * i);
    out->word = w;
    out->mnemonic = ".word";
    out->predicate = "";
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
        out->mnemonic = FLAG(58) ? "VMAD2.F16" : "VMAD2.F32";
        out->predicate = short_pred[pred & 3];
        reg(dst, stream, 1, db & 3, FIELD(22, 6), 7, 1);
        reg(src0, stream, 0, FLAG(34) * 2, FIELD(12, 6), 7, 1);
        reg(src1, stream, 0, a, FIELD(6, 6), 7, 1);
        reg(src2, stream, 0, b, FIELD(0, 6), 7, 1);
        ARGS("%s.%s, %s%s.%s, %s%s.%s, %s%s.%s", dst, masks[FIELD(39, 4)],
             modifiers[2 * FLAG(50)], src0, s0 < 4 ? lanes[s0] : extra[0][s0 - 4],
             modifiers[FIELD(37, 2)], src1, s1 < 4 ? lanes[s1] : extra[1][s1 - 4],
             modifiers[FIELD(35, 2)], src2, s2 < 4 ? lanes[s2] : extra[2][s2 - 4]);
        break;
    }
    case 1:
    case 2: {
        static const char *const names[] = {"VMUL", "VADD", "VFRC", "VDSX", "VDSY", "VMIN", "VMAX", "VDP"};
        out->mnemonic = names[FIELD(12, 3)];
        out->predicate = vector_predicates[pred];
        reg(dst, stream, 1, db, FIELD(22, 6), 7, 1);
        reg(src1, stream, 0, a, FIELD(6, 6), 7, 1);
        reg(src2, stream, 0, b, FIELD(0, 6), 7, 1);
        swizzle(select, FIELD(15, 7) | FIELD(34, 2) << 7 | FLAG(50) << 9 | FIELD(53, 2) << 10);
        ARGS("%s %s.%s, %s%s.%s, %s%s.%s", op == 1 ? "F32" : "F16", dst,
             masks[FIELD(39, 4)], modifiers[FIELD(37, 2)], src1, select,
             modifiers[FLAG(36) * 2], src2, lanes[FIELD(44, 4)]);
        break;
    }
    case 3: {
        unsigned four = FLAG(52);
        const char *suffix = FLAG(50) ? " end" : "";
        const char *mod = modifiers[FLAG(38) + 2 * FLAG(37)];
        out->predicate = vector_predicates[pred];
        reg(dst, stream, 1, db, FIELD(22, 6), 7, 1);
        reg(src1, stream, 0, a, FIELD(0, 6), 7, 1);
        if (FLAG(53)) {
            out->mnemonic = four ? "VMAD4" : "VMAD3";
            const char *s0 = vector_lanes(four, FLAG(34), FIELD(18, 4));
            const char *s1 = vector_lanes(four, FLAG(10), FIELD(6, 4));
            const char *s2 = vector_lanes(four, FLAG(54), FIELD(14, 4));
            if (*s0 == '?' || *s1 == '?' || *s2 == '?') out->status = GXP_USSE_PARTIAL;
            ARGS("%s.%s, %si%u.%s, %s%s.%s, %si%u.%s repeat=%u mode=%u%s",
                 dst, masks[FIELD(39, 4)], modifiers[FLAG(11) + 2 * FLAG(46)], FIELD(28, 2),
                 s0, mod, src1, s1, modifiers[FLAG(36) + 2 * FLAG(35)], FIELD(12, 2),
                 s2, FIELD(44, 2), FIELD(47, 2), suffix);
        } else {
            out->mnemonic = four ? "VDP4" : "VDP3";
            swizzle(select, FIELD(6, 12));
            if (!four) select[3] = 0;
            char clip[16] = "";
            if (FLAG(54)) snprintf(clip, sizeof clip, " clip=%u", FIELD(34, 3));
            ARGS("%s.%s, %s%s.%s, %si%u.%s repeat=%u mode=%u%s%s", dst, masks[FIELD(39, 4)],
                 mod, src1, select, modifiers[2 * FLAG(46)], FIELD(28, 2),
                 vector_lanes(four, 0, FIELD(18, 4)), FIELD(44, 2), FIELD(47, 2), clip, suffix);
        }
        break;
    }
    case 4:
    case 5:
        dual(out, stream);
        break;
    case 6: {
        static const char *const ops[] = {"VRCP", "VRSQ", "VLOG", "VEXP"};
        static const char *const types[] = {"F32", "F16", "C10", "?"};
        out->mnemonic = ops[FIELD(41, 2)];
        out->predicate = predicates[pred];
        reg(dst, stream, 1, db, FIELD(21, 7), 8, 1);
        reg(src1, stream, 0, a, FIELD(7, 7), 8, 1);
        ARGS("%s %s.%s, %s %s%s.%c repeat=%u", types[FIELD(53, 2)], dst,
             masks[FIELD(0, 4)], types[FIELD(39, 2)], modifiers[FIELD(37, 2)],
             src1, "xyzw"[FIELD(35, 2)], FIELD(44, 4));
        if (FIELD(53, 2) == 3 || FIELD(39, 2) == 3) out->status = GXP_USSE_PARTIAL;
        break;
    }
    case 7: {
        static const char *const types[] = {"S8", "S16", "S32", "C10", "F16", "F32", "U8", "U16"};
        unsigned fmt = FIELD(40, 3);
        int paired = fmt >= 3 && fmt <= 5;
        out->predicate = predicates[pred];
        unsigned move = FIELD(46, 2);
        if (fmt >= 6) out->status = GXP_USSE_PARTIAL;
        const char *swz = paired ? lanes[FIELD(35, 4)] : "x";
        reg(dst, stream, 1, db, FIELD(18, 6), paired ? 7 : 6, paired);
        reg(src1, stream, 0, a, FIELD(6, 6), paired ? 7 : 6, paired);
        if (move == 3) {
            out->status = GXP_USSE_UNKNOWN;
        } else if (move) {
            static const char *const compare[] = {"==", "!=", "<", "<="};
            char src0[16];
            reg(src0, stream, 0, 2 * FLAG(34) + FLAG(50), FIELD(12, 6), paired ? 7 : 6, paired);
            reg(src2, stream, 0, b, FIELD(0, 6), paired ? 7 : 6, paired);
            out->mnemonic = move == 1 ? "VMOVC" : "VMOVCU8";
            ARGS("%s %s.%s, %s.%s %s 0 ? %s.%s : %s.%s repeat=%u", types[fmt], dst,
                 masks[FIELD(24, 4)], src0, FLAG(53) ? swz : (paired ? "xyzw" : "x"),
                 compare[FLAG(54) * 2 + FLAG(39)], src1, swz, src2, swz, FIELD(44, 2));
        } else {
            out->mnemonic = "VMOV";
            ARGS("%s %s.%s, %s.%s repeat=%u%s", types[fmt], dst, masks[FIELD(24, 4)],
                 src1, swz, FIELD(44, 2), FLAG(50) ? " end" : "");
        }
        break;
    }
    case 8: {
        static const char *const types[] = {"U8", "S8", "O8", "U16", "S16", "F16", "F32", "C10"};
        unsigned fmt = FIELD(41, 3);
        out->mnemonic = "VPCK";
        out->predicate = predicates[pred];
        reg(dst, stream, 1, db, FIELD(21, 7), 7, 0);
        unsigned first = fmt == 6 ? FLAG(7) : FLAG(1);
        if (fmt == 6) {
            reg(src1, stream, 0, a, FIELD(8, 6), 7, 1);
            reg(src2, stream, 0, b, FIELD(1, 6), 7, 1);
        } else {
            if ((fmt == 7 && FIELD(38, 3) < 5) || (fmt < 5 && FIELD(38, 3) == 7))
                out->status = GXP_USSE_PARTIAL;
            if (fmt == 5) reg(src1, stream, 0, a, FIELD(8, 6), 7, 1);
            else reg(src1, stream, 0, a, FIELD(7, 7), 7, 0);
        }
        ARGS("%s %s.%s, %s %s%s%s.%c%c%c%c repeat=%u%s%s",
                 types[FIELD(38, 3)], dst, masks[FIELD(34, 4)], types[fmt], src1, fmt == 6 ? "+" : "",
                 fmt == 6 ? src2 : "", "xyzw"[first * 2 + FLAG(0)], "xyzw"[FIELD(16, 2)],
                 "xyzw"[FIELD(14, 2)], "xyzw"[FIELD(19, 2)], FIELD(44, 4),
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
    case 14:
        out->mnemonic = "RLP";
        out->predicate = predicates[pred];
        out->status = GXP_USSE_PARTIAL;
        ARGS("U32");
        break;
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
        special(out, stream);
        break;
    default:
        out->status = GXP_USSE_UNKNOWN;
        break;
    }
    return GXP_SUCCESS;
}
