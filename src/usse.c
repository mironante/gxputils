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
static void reg(char dst[16], GxpStream stream, int dest, unsigned bank,
                unsigned number, unsigned width, int paired) {
    static const char *const writes[] = {"r", "o", "pa", "idx1:", "sa", "special", "index", "idx2:"};
    static const char *const reads[] = {"r", "o", "pa", "sa", "idx1:", "special", "#", "idx2:"};
    const char *prefix = dest ? writes[bank] : reads[bank];
    if (bank == 5) {
        prefix = (number & 64) ? "global" : "c";
        number &= 63;
    } else if (dest || bank != 6) {
        unsigned limit = (1u << width) - (paired ? 8 : 4);
        if (paired) number *= 2;
        if (bank == 0 && number >= limit) {
            prefix = "i";
            number = (number - limit) >> paired;
        } else if (stream == GXP_SECONDARY) {
            prefix = "sa";
        }
    }
    snprintf(dst, 16, "%s%u", prefix, number);
}

#define FIELD(low, width) bits(w, low, width)
#define FLAG(pos) FIELD(pos, 1)
#define ARGS(...) snprintf(out->operands, sizeof out->operands, __VA_ARGS__)

static void special(GxpInstruction *out) {
    uint64_t w = out->word;
    unsigned op = FIELD(56, 3), category = FIELD(52, 3);
    if (op == 2 && category == 4 && FLAG(50)) {
        out->mnemonic = "PHAS";
        ARGS("addr=0x%x temps=%u wait=%u%s", FIELD(0, 20), FIELD(32, 8),
             FIELD(40, 3), FLAG(51) ? " end" : "");
        if (FIELD(43, 3)) out->status = GXP_USSE_PARTIAL;
    } else if ((op == 2 || op == 3) && FIELD(52, 2) == 1) {
        out->status = GXP_USSE_PARTIAL;
        if (op == 2) {
            out->mnemonic = "SMLSI";
            ARGS("mode=0x%x increments=0x%02x,0x%02x,0x%02x,0x%02x",
                 FIELD(32, 4), FIELD(24, 8), FIELD(16, 8), FIELD(8, 8), FIELD(0, 8));
        } else {
            out->mnemonic = "SMBO";
            ARGS("bases=%u,%u,%u,%u", FIELD(36, 12), FIELD(24, 12), FIELD(12, 12), FIELD(0, 12));
        }
    } else if (category == 0 && FIELD(38, 3) == 5) {
        out->mnemonic = "NOP";
    } else if (category == 0 && FIELD(39, 2) == 0) {
        out->mnemonic = "BR";
        out->predicate = predicates[op];
        out->status = GXP_USSE_PARTIAL;
        ARGS("type=%u offset=0x%x", FLAG(38), FIELD(0, 20));
    } else {
        out->status = GXP_USSE_UNKNOWN;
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
        static const char *const short_pred[] = {"", "p0", "p1", "!p0"};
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
            if (FLAG(54)) out->status = GXP_USSE_PARTIAL;
            ARGS("%s.%s, %s%s.%s, %si%u.%s repeat=%u mode=%u%s", dst, masks[FIELD(39, 4)],
                 mod, src1, select, modifiers[2 * FLAG(46)], FIELD(28, 2),
                 vector_lanes(four, 0, FIELD(18, 4)), FIELD(44, 2), FIELD(47, 2), suffix);
        }
        break;
    }
    case 4:
    case 5:
        out->mnemonic = "VDUAL";
        out->status = GXP_USSE_PARTIAL;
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
        if (FIELD(46, 2)) {
            out->mnemonic = "VMOV";
            out->status = GXP_USSE_PARTIAL;
            ARGS("move_type=%u", FIELD(46, 2));
            break;
        }
        out->mnemonic = "VMOV";
        reg(dst, stream, 1, db, FIELD(18, 6), paired ? 7 : 6, paired);
        reg(src1, stream, 0, a, FIELD(6, 6), paired ? 7 : 6, paired);
        ARGS("%s %s.%s, %s.%s repeat=%u", types[fmt], dst, masks[FIELD(24, 4)],
             src1, paired ? lanes[FIELD(35, 4)] : "x", FIELD(44, 2));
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
    case 10:
        out->mnemonic = "VBW";
        out->predicate = predicates[pred];
        out->status = GXP_USSE_PARTIAL;
        ARGS("op2=%u", FLAG(35));
        break;
    case 28:
        out->mnemonic = "SMP";
        out->predicate = predicates[pred];
        out->status = GXP_USSE_PARTIAL;
        ARGS("dst=%u src0=%u src1=%u src2=%u dim=%u lod=%u", FIELD(21, 7),
             FIELD(14, 7), FIELD(7, 7), FIELD(0, 7), FIELD(42, 2), FIELD(40, 2));
        break;
    case 31:
        special(out);
        break;
    default:
        out->status = GXP_USSE_UNKNOWN;
        break;
    }
    return GXP_SUCCESS;
}
