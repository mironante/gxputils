#include <gxp.h>
#include <string.h>

/* External vector operands name a base word. Internal registers instead
 * name a complete four-component vector. No implicit bit reinterpretation. */
typedef struct {
    uint32_t id[2]; /* UINT32_MAX in slot 1 marks a single full word. */
} Word;

typedef struct {
    Word regs[4][256];
    uint32_t internal[4][4];
    uint8_t written[2][256]; /* Lanes the program wrote in OUTPUT and PRIMARY. One bit per half. */
    uint8_t filled[4][256];  /* Halves of the words of each bank that a binding or an instruction fills. */
    uint32_t literals[4][256]; /* Raw bits of literals in each bank, readable as F32 or two F16. */
    uint8_t literal[4][256];
    GxpValue *values;
    size_t capacity;
    uint32_t count, binding, pc;
    GxpStream stream;
    int outputs, overflow, incomplete;
} Builder;

static uint32_t emit(Builder *b, GxpValue v) {
    if (b->count >= UINT32_MAX - 1) {
        b->overflow = 1;
        return 0;
    }
    v.stream = b->stream;
    v.instruction = b->pc;
    if (b->count < b->capacity) b->values[b->count] = v;
    return ++b->count;
}

static Word *address(Builder *b, GxpBank bank, uint32_t base, unsigned lane, int half) {
    unsigned offset = lane >> half;
    if (bank < GXP_BANK_TEMP || bank > GXP_BANK_SECONDARY || base >= 256 ||
        offset >= 256 - base) return NULL;
    return &b->regs[bank - GXP_BANK_TEMP][base + offset];
}

static void write_lane(Builder *b, GxpOperand dst, unsigned lane, uint32_t id) {
    if (dst.bank == GXP_BANK_INTERNAL && dst.value < 4) {
        b->internal[dst.value][lane] = id;
        return;
    }
    int half = dst.format == GXP_FMT_F16;
    Word *w = address(b, dst.bank, dst.value, lane, half);
    if (!w) return;
    if ((dst.bank == GXP_BANK_OUTPUT || dst.bank == GXP_BANK_PRIMARY) && b->pc != UINT32_MAX)
        b->written[dst.bank == GXP_BANK_PRIMARY][dst.value + (lane >> half)] |= (uint8_t)(half ? 1 << (lane & 1) : 3);
    uint8_t *filled = &b->filled[dst.bank - GXP_BANK_TEMP][dst.value + (lane >> half)];
    if (half && w->id[1] == UINT32_MAX) *filled = 0; /* what is left of a float has no value */
    *filled |= (uint8_t)(half ? 1 << (lane & 1) : 3);
    if (b->pc != UINT32_MAX) b->literal[dst.bank - GXP_BANK_TEMP][dst.value + (lane >> half)] = 0;
    if (!half) {
        w->id[0] = id;
        w->id[1] = UINT32_MAX;
    } else {
        if (w->id[1] == UINT32_MAX) *w = (Word){0};
        w->id[lane & 1] = id;
    }
}

static uint32_t read_lane(Builder *b, GxpOperand src, unsigned lane) {
    if (src.bank == GXP_BANK_INTERNAL && src.value < 4) return b->internal[src.value][lane];
    int half = src.format == GXP_FMT_F16;
    Word *w = address(b, src.bank, src.value, lane, half);
    /* A fragment that never writes PA0 returns the interpolated or sampled
     * value already stored there, so outputs may resolve to an input. */
    if (!w) return 0;
    unsigned number = src.value + (lane >> half);
    if (half && b->literal[src.bank - GXP_BANK_TEMP][number]) {
        /* The compiler packs two half literals into one table entry. */
        GxpOperand bits = {0};
        GxpValue v = {0};
        bits.bank = GXP_BANK_IMMEDIATE;
        bits.value = b->literals[src.bank - GXP_BANK_TEMP][number];
        bits.format = GXP_FMT_F16;
        v.kind = GXP_VALUE_CONSTANT;
        v.format = GXP_FMT_F16;
        return gxp_constant(&bits, lane & 1, &v.constant) ? emit(b, v) : 0;
    }
    if ((half && w->id[1] == UINT32_MAX) || (!half && w->id[1] != UINT32_MAX)) return 0;
    return w->id[half ? lane & 1 : 0];
}

/* Colors reserve four components and texture coordinates two even for shorter
 * vectors. Only trim an untouched suffix after a complete, resolved prefix. */
static unsigned output_width(Builder *b, const GxpBinding *row, GxpOperand reg) {
    unsigned width = row->components;
    if (b->incomplete || (row->bank != GXP_BANK_OUTPUT && row->bank != GXP_BANK_PRIMARY) ||
        !(row->varying == GXP_VARYING_COLOR || (row->varying == GXP_VARYING_TEXCOORD && width == 2)) ||
        (reg.format != GXP_FMT_F32 && reg.format != GXP_FMT_F16) || row->first > 256u - width) return width;
    const uint8_t *written = b->written[row->bank == GXP_BANK_PRIMARY];
    int half = reg.format == GXP_FMT_F16;
    unsigned n = 0;
    while (n < width && read_lane(b, reg, n)) ++n;
    for (unsigned i = n; i < width; ++i)
        if ((written[row->first + (i >> half)] & (half ? 1 << (i & 1) : 3)) || read_lane(b, reg, i)) return width;
    return n ? n : width;
}

static void binding(const GxpBinding *row, void *context) {
    Builder *b = context;
    uint32_t index = b->binding++;
    int output = row->kind == GXP_BIND_OUTPUT;
    if (!output && row->bank >= GXP_BANK_TEMP && row->bank <= GXP_BANK_SECONDARY)
        for (uint32_t i = 0; i < row->words && i < 256 && row->first < 256 - i; ++i)
            b->filled[row->bank - GXP_BANK_TEMP][row->first + i] = 3;
    if (output != b->outputs || row->components > 4) return;
    if (!output && (row->bank == GXP_BANK_NONE || row->type > 1 || !row->words)) return;
    if (row->kind == GXP_BIND_PARAMETER && row->parameter.category != GXP_CATEGORY_ATTRIBUTE &&
        row->parameter.category != GXP_CATEGORY_UNIFORM) return;
    GxpOperand reg = {0};
    reg.bank = row->bank;
    reg.format = row->type == 0 ? GXP_FMT_F32 : row->type == 1 ? GXP_FMT_F16 : GXP_FMT_NONE;
    uint32_t elements = row->kind == GXP_BIND_PARAMETER ? row->parameter.array_size : 1;
    unsigned stride = row->type == 1 ? (row->components + 1u) / 2 : row->components;
    if (elements > 1 && row->components > 1) stride = (stride + 1u) & ~1u;
    if (!stride) return;
    for (uint32_t e = 0; e < elements; ++e) {
        if (!output && (row->first >= 256 || e * stride >= 256 - row->first)) break;
        reg.value = row->first + e * stride;
        unsigned width = output ? output_width(b, row, reg) : row->components;
        for (unsigned lane = 0; lane < width; ++lane) {
            if (!output && e * stride + (lane >> (row->type == 1)) >= row->words) break;
            GxpValue v = {0};
            v.kind = output ? GXP_VALUE_OUTPUT : GXP_VALUE_INPUT;
            v.binding = index;
            v.format = reg.format;
            v.element = e;
            v.component = (uint8_t)lane;
            if (row->kind == GXP_BIND_LITERAL) {
                if (sizeof v.constant != sizeof row->literal_bits) return;
                v.kind = GXP_VALUE_CONSTANT;
                memcpy(&v.constant, &row->literal_bits, sizeof row->literal_bits);
                if (row->bank == GXP_BANK_SECONDARY && row->first < 256) {
                    b->literals[GXP_BANK_SECONDARY - GXP_BANK_TEMP][row->first] = row->literal_bits;
                    b->literal[GXP_BANK_SECONDARY - GXP_BANK_TEMP][row->first] = 1;
                }
            }
            if (output) {
                v.argument_count = 1;
                if (reg.format != GXP_FMT_NONE) v.arguments[0] = read_lane(b, reg, lane);
                emit(b, v);
            } else write_lane(b, reg, lane, emit(b, v));
        }
    }
}

static uint32_t source(Builder *b, const GxpIrOperation *op, unsigned j, unsigned lane) {
    const GxpOperand *src = &op->sources[j];
    const char *swz = src->swizzle;
    char c = !*swz ? "xyzw"[lane] : swz[1] ? swz[lane] : swz[0];
    GxpValue v = {0};
    v.format = src->format;
    v.kind = GXP_VALUE_CONSTANT;
    uint32_t id;
    if (c == '0' || c == '1' || c == '2' || c == 'h') {
        v.constant = c == 'h' ? 0.5f : (float)(c - '0');
        id = emit(b, v);
    } else {
        unsigned n = c == 'x' ? 0 : c == 'y' ? 1 : c == 'z' ? 2 : c == 'w' ? 3 : 4;
        if (n == 4) return 0;
        if (op->opcode == GXP_OP_VPCK && op->source_count == 2 && n >= 2 &&
            op->sources[1].bank != GXP_BANK_IMMEDIATE) {
            src = &op->sources[1];
            n -= 2;
        }
        if (src->bank == GXP_BANK_IMMEDIATE) id = src->value ? 0 : emit(b, v);
        else if (src->bank == GXP_BANK_CONSTANT)
            id = gxp_constant(src, n, &v.constant) ? emit(b, v) : 0;
        else id = read_lane(b, *src, n);
    }
    if (!id) return 0;
    v.argument_count = 1;
    if (src->absolute) {
        v.kind = GXP_VALUE_ABS;
        v.arguments[0] = id;
        id = emit(b, v);
    }
    if (src->negate) {
        v.kind = GXP_VALUE_NEGATE;
        v.arguments[0] = id;
        id = emit(b, v);
    }
    return id;
}

static uint32_t calculate(Builder *b, const GxpIrOperation *op, unsigned lane) {
    GxpValue v = {0};
    v.kind = GXP_VALUE_OPERATION;
    v.opcode = op->opcode;
    v.format = op->destination.format;
    v.component = (uint8_t)lane;
    if (v.format != GXP_FMT_F32 && v.format != GXP_FMT_F16) return 0;
    switch (op->kind) {
    case GXP_IR_MOVE: case GXP_IR_CONVERT:
        if (op->scale || (op->sources[0].format != GXP_FMT_F32 && op->sources[0].format != GXP_FMT_F16))
            return 0;
        v.argument_count = 1;
        v.arguments[0] = source(b, op, 0, lane);
        if (v.format == op->sources[0].format) return v.arguments[0];
        break;
    case GXP_IR_DOT: {
        unsigned width = op->reduction_width;
        for (unsigned i = 0; i < width; ++i) {
            v.arguments[i] = source(b, op, 0, i);
            v.arguments[i + width] = op->opcode == GXP_OP_VSSQ ? v.arguments[i] : source(b, op, 1, i);
        }
        v.argument_count = (uint8_t)(2 * width);
        break;
    }
    case GXP_IR_MUL: case GXP_IR_ADD: case GXP_IR_MIN: case GXP_IR_MAX:
    case GXP_IR_MAD: case GXP_IR_RCP: case GXP_IR_RSQ: case GXP_IR_LOG:
    case GXP_IR_EXP: case GXP_IR_FRACT: case GXP_IR_DDX: case GXP_IR_DDY:
        v.argument_count = op->source_count;
        for (unsigned j = 0; j < op->source_count; ++j)
            v.arguments[j] = source(b, op, j, lane);
        break;
    default: return 0;
    }
    for (unsigned j = 0; j < v.argument_count; ++j)
        if (!v.arguments[j]) return 0;
    return emit(b, v);
}

/* OR with zero copies all 32 bits, whether they hold one word or two halves. */
static int copy_word(Builder *b, const GxpIrOperation *op) {
    const GxpOperand *src = &op->sources[0], *dst = &op->destination;
    if (src->bank == GXP_BANK_CONSTANT) { /* the bits of a hardware constant */
        GxpOperand word = *src;
        GxpValue v = {0};
        word.format = GXP_FMT_F32;
        v.kind = GXP_VALUE_CONSTANT;
        v.format = GXP_FMT_F32;
        uint32_t id = gxp_constant(&word, 0, &v.constant) ? emit(b, v) : 0;
        word = *dst;
        word.format = GXP_FMT_F32;
        write_lane(b, word, 0, id);
        return id != 0;
    }
    const Word *from = address(b, src->bank, src->value, 0, 0);
    Word *to = address(b, dst->bank, dst->value, 0, 0);
    if (!from || !to) {
        uint32_t id = read_lane(b, *src, 0);
        write_lane(b, *dst, 0, id);
        return id != 0;
    }
    Word word = *from;
    uint8_t literal = b->literal[src->bank - GXP_BANK_TEMP][src->value];
    uint32_t bits = b->literals[src->bank - GXP_BANK_TEMP][src->value];
    write_lane(b, *dst, 0, word.id[0]);
    *to = word;
    b->literal[dst->bank - GXP_BANK_TEMP][dst->value] = literal;
    b->literals[dst->bank - GXP_BANK_TEMP][dst->value] = bits;
    return word.id[0] || (word.id[1] && word.id[1] != UINT32_MAX);
}

/* The SDK moves register pairs even when only some of their lanes have a value.
 * Such a lane stays unwritten, which differs from a value nobody could follow. */
static int copies_blank(Builder *b, const GxpIrOperation *op, unsigned lane) {
    const GxpOperand *src = &op->sources[0], *dst = &op->destination;
    int half = src->format == GXP_FMT_F16;
    if (op->kind != GXP_IR_MOVE || op->scale || src->format != dst->format || (!half && src->format != GXP_FMT_F32)) return 0;
    const char *swz = src->swizzle;
    char c = !*swz ? "xyzw"[lane] : swz[1] ? swz[lane] : swz[0];
    unsigned n = c == 'w' ? 3 : (unsigned)(c - 'x');
    int internal = dst->bank == GXP_BANK_INTERNAL && dst->value < 4;
    return n < 4 && address(b, src->bank, src->value, n, half) && (internal || address(b, dst->bank, dst->value, lane, half)) &&
           !(b->filled[src->bank - GXP_BANK_TEMP][src->value + (n >> half)] & (half ? 1 << (n & 1) : 3));
}

/* Half vectors are written in pairs of lanes, and the spare lane of a result
 * can read a lane that nothing has written. */
static int reads_unwritten(Builder *b, const GxpIrOperation *op, unsigned lane) {
    if (b->incomplete || op->reduction_width) return 0; /* the lane may have a value nobody could follow */
    for (unsigned j = 0; j < op->source_count; ++j) {
        const GxpOperand *src = &op->sources[j];
        const char *swz = src->swizzle;
        char c = !*swz ? "xyzw"[lane] : swz[1] ? swz[lane] : swz[0];
        unsigned n = c == 'w' ? 3 : (unsigned)(c - 'x');
        if (src->bank == GXP_BANK_INTERNAL && src->value < 4 && n < 4 && !b->internal[src->value][n]) return 1;
        if (lane & 1 && n < 4 && src->format == GXP_FMT_F16 && op->destination.format == GXP_FMT_F16 && address(b, src->bank, src->value, n, 1) &&
            !(b->filled[src->bank - GXP_BANK_TEMP][src->value + (n >> 1)] & 1 << (n & 1))) return 1;
    }
    return 0;
}

static void clear_lane(Builder *b, const GxpOperand *dst, unsigned lane) {
    int half = dst->format == GXP_FMT_F16;
    unsigned number = dst->value + (lane >> half);
    uint8_t kept = (uint8_t)(half ? ~(1u << (lane & 1)) : 0);
    write_lane(b, *dst, lane, 0);
    if (!address(b, dst->bank, dst->value, lane, half)) return;
    if (!half) *address(b, dst->bank, dst->value, lane, 0) = (Word){0};
    b->filled[dst->bank - GXP_BANK_TEMP][number] &= kept;
    if (dst->bank == GXP_BANK_OUTPUT || dst->bank == GXP_BANK_PRIMARY)
        b->written[dst->bank == GXP_BANK_PRIMARY][number] &= kept;
}

static void gap(Builder *b, GxpOpcode opcode) {
    b->incomplete = 1;
    GxpValue v = {0};
    v.kind = GXP_VALUE_GAP;
    v.opcode = opcode;
    emit(b, v);
}

/* An end marker directly before the next PHAS continues there when the
 * current phase waits on fragment selection. */
static int next_phase(GxpBytes code, GxpStream stream, uint32_t pc, unsigned wait) {
    GxpInstruction next;
    return stream == GXP_PRIMARY && wait == 1 && pc + 1 < code.size / 8 &&
           gxp_decode(code, stream, pc + 1, &next) == GXP_SUCCESS && next.operations[0].opcode == GXP_OP_PHAS;
}

/* Stop on control-flow or addressing changes we cannot model. A missing
 * operand on an otherwise known write invalidates only that result lane. */
static int run(Builder *b, GxpBytes code) {
    GxpRepeatState state = {0};
    unsigned wait = 7;
    for (b->pc = 0; b->pc < code.size / 8; ++b->pc) {
        GxpInstruction inst;
        if (gxp_decode(code, b->stream, b->pc, &inst) != GXP_SUCCESS) return 0;
        GxpOpcode opcode = inst.operations[0].opcode;
        int missing = 0;
        for (unsigned iter = 0; iter <= inst.operations[0].repeat_count; ++iter) {
            GxpIrPacket packet;
            if (gxp_lift(&inst, &state, iter, &packet) != GXP_SUCCESS ||
                packet.condition != GXP_PRED_ALWAYS) {
                gap(b, opcode);
                return 0;
            }
            const GxpIrOperation *ops = packet.operations;
            if (ops->kind == GXP_IR_REPEAT_CONTROL) {
                gxp_update_repeats(&state, &inst);
                continue;
            }
            if (ops->kind == GXP_IR_PHASE || ops->kind == GXP_IR_NOP || ops->kind == GXP_IR_EMIT)
                continue;
            uint32_t ids[2][4] = {{0}};
            unsigned masks[2] = {0}, blank[2] = {0};
            for (unsigned k = 0; k < packet.operation_count; ++k) {
                const GxpIrOperation *op = &ops[k];
                /* Control, memory and predicate effects require more than a
                 * straight-line scalar expression graph. Preserve a gap. */
                if (op->kind == GXP_IR_OPAQUE || op->opcode == GXP_OP_LIMM ||
                    (op->kind > GXP_IR_SELECT && op->kind != GXP_IR_OR)) {
                    gap(b, op->opcode);
                    return 0;
                }
                GxpBank bank = op->destination.bank;
                if ((bank < GXP_BANK_TEMP || bank > GXP_BANK_SECONDARY) && bank != GXP_BANK_INTERNAL) {
                    gap(b, opcode);
                    return 0;
                }
                if (op->kind == GXP_IR_OR && op->sources[1].bank == GXP_BANK_IMMEDIATE &&
                    !op->sources[1].value && op->destination.format == GXP_FMT_U32) {
                    if (!copy_word(b, op)) missing = 1;
                    continue; /* Bitwise operations are never dual issued. */
                }
                unsigned mask = op->write_mask;
                masks[k] = mask;
                for (unsigned lane = 0; lane < 4; ++lane) {
                    if (!(mask & (1u << lane))) continue;
                    ids[k][lane] = calculate(b, op, lane);
                    if (ids[k][lane]) continue;
                    if (copies_blank(b, op, lane) || reads_unwritten(b, op, lane))
                        blank[k] |= 1u << lane;
                    else missing = 1;
                }
                if (blank[k] && blank[k] == mask) { /* nothing at all is copied */
                    blank[k] = 0;
                    missing = 1;
                }
            }
            /* Every source of both VDUAL operations sees the old registers. */
            for (unsigned k = 0; k < packet.operation_count; ++k)
                for (unsigned lane = 0; lane < 4; ++lane)
                    if (blank[k] & (1u << lane)) clear_lane(b, &ops[k].destination, lane);
                    else if (masks[k] & (1u << lane)) write_lane(b, ops[k].destination, lane, ids[k][lane]);
        }
        if (missing) gap(b, opcode);
        if (opcode == GXP_OP_PHAS) wait = inst.operations[0].details.phase.wait;
        else if (inst.operations[0].end && !next_phase(code, b->stream, b->pc, wait)) break;
    }
    return 1;
}

GxpResult gxp_reconstruct(const GxpProgram *program, GxpValue *values, size_t capacity, size_t *count) {
    if (!count) return GXP_INVALID_ARGUMENT;
    *count = 0;
    if (!program || (!values && capacity)) return GXP_INVALID_ARGUMENT;
    Builder b = {0};
    b.values = values;
    b.capacity = capacity;
    b.pc = UINT32_MAX;
    GxpResult result = gxp_visit_bindings(program, binding, &b);
    if (result != GXP_SUCCESS) return result;
    b.stream = GXP_SECONDARY;
    if (run(&b, program->secondary)) {
        memset(b.internal, 0, sizeof b.internal);
        memset(b.regs[0], 0, sizeof b.regs[0]); /* Temporary bank. */
        memset(b.filled[0], 0, sizeof b.filled[0]);
        b.stream = GXP_PRIMARY;
        if (!run(&b, program->primary)) memset(b.regs, 0, sizeof b.regs);
    } else memset(b.regs, 0, sizeof b.regs);
    b.binding = 0;
    b.outputs = 1;
    b.pc = UINT32_MAX;
    result = gxp_visit_bindings(program, binding, &b);
    if (result != GXP_SUCCESS || b.overflow) return b.overflow ? GXP_INVALID_SIZE : result;
    *count = b.count;
    return values && capacity < b.count ? GXP_INSUFFICIENT_STORAGE : GXP_SUCCESS;
}

/* Only rewrite neutral operands for symbolic F32 display. Keep half and
 * mixed-precision boundaries and never replace an unknown times zero. */
static void simplify_mad(const GxpValue *values, GxpValue *v) {
    if (v->kind != GXP_VALUE_OPERATION || v->format != GXP_FMT_F32 || v->argument_count != 3)
        return;
    switch (v->opcode) {
    case GXP_OP_VMAD: case GXP_OP_VMAD2: case GXP_OP_VMAD3: case GXP_OP_VMAD4:
    case GXP_OP_FMAD: break;
    default: return;
    }
    for (unsigned j = 0; j < 3; ++j)
        if (!v->arguments[j] || values[v->arguments[j] - 1].format != v->format) return;
    const GxpValue *addend = &values[v->arguments[2] - 1];
    if (addend->kind == GXP_VALUE_CONSTANT && addend->constant == 0) {
        v->opcode = v->opcode == GXP_OP_FMAD ? GXP_OP_FMUL : GXP_OP_VMUL;
    } else {
        unsigned j;
        for (j = 0; j < 2; ++j) {
            const GxpValue *factor = &values[v->arguments[j] - 1];
            if (factor->kind == GXP_VALUE_CONSTANT && factor->constant == 1) break;
        }
        if (j == 2) return;
        v->opcode = v->opcode == GXP_OP_FMAD ? GXP_OP_FADD : GXP_OP_VADD;
        v->arguments[0] = v->arguments[1 - j];
        v->arguments[1] = v->arguments[2];
    }
    v->argument_count = 2;
    v->arguments[2] = 0;
}

static uint32_t simplify(GxpValue *values, GxpValue *v) {
    simplify_mad(values, v);
    if (v->kind == GXP_VALUE_NEGATE || v->kind == GXP_VALUE_ABS) {
        if (v->argument_count != 1 || !v->arguments[0]) return 0;
        const GxpValue *a = &values[v->arguments[0] - 1];
        if (v->format != a->format) return 0;
        if (a->kind == GXP_VALUE_CONSTANT) {
            v->constant = a->constant;
            if (v->kind == GXP_VALUE_NEGATE || v->constant < 0) v->constant = -v->constant;
            else if (v->constant == 0) v->constant = 0;
            v->kind = GXP_VALUE_CONSTANT;
            v->argument_count = 0;
            v->arguments[0] = 0;
        } else if (a->kind == v->kind && a->argument_count == 1) {
            if (v->kind == GXP_VALUE_ABS) return v->arguments[0];
            /* The inner sign may also convert, as when a half reads a float lane. */
            return a->arguments[0] && values[a->arguments[0] - 1].format == v->format ? a->arguments[0] : 0;
        }
        return 0;
    }
    if (v->kind != GXP_VALUE_OPERATION || v->argument_count != 2 ||
        !v->arguments[0] || !v->arguments[1]) return 0;
    for (unsigned j = 0; j < 2; ++j) {
        const GxpValue *c = &values[v->arguments[j] - 1];
        uint32_t other = v->arguments[1 - j];
        if (c->kind != GXP_VALUE_CONSTANT || c->format != v->format ||
            values[other - 1].format != v->format) continue;
        if ((v->opcode == GXP_OP_VMUL || v->opcode == GXP_OP_FMUL) && c->constant == 1)
            return other;
        if ((v->opcode == GXP_OP_VADD || v->opcode == GXP_OP_FADD) && c->constant == 0)
            return other;
    }
    return 0;
}

/* Intern pure scalar expressions by ordered operands. The hash only selects
 * candidates. Bound probing even for adversarial graphs or a full table. */
static uint32_t common_value(const GxpValue *values, uint32_t id, uint32_t *table, size_t n) {
    const GxpValue *v = &values[id - 1];
    if (v->kind != GXP_VALUE_OPERATION && v->kind != GXP_VALUE_CONSTANT &&
        v->kind != GXP_VALUE_NEGATE && v->kind != GXP_VALUE_ABS) return 0;
    uint32_t hash = (uint32_t)v->kind * 257u + (uint32_t)v->format * 17u + (uint32_t)v->opcode;
    if (v->kind == GXP_VALUE_CONSTANT) {
        const unsigned char *bytes = (const unsigned char *)&v->constant;
        for (size_t i = 0; i < sizeof v->constant; ++i) hash = hash * 16777619u ^ bytes[i];
    }
    for (unsigned i = 0; i < v->argument_count; ++i) {
        if (!v->arguments[i]) return 0;
        hash = hash * 16777619u ^ v->arguments[i];
    }
    size_t slot = hash % n;
    for (unsigned probe = 0; probe < 32; ++probe) {
        if (!table[slot]) {
            table[slot] = id;
            return 0;
        }
        const GxpValue *a = &values[table[slot] - 1];
        if (a->kind == v->kind && a->format == v->format && a->opcode == v->opcode &&
            a->argument_count == v->argument_count &&
            !memcmp(a->arguments, v->arguments, v->argument_count * sizeof(uint32_t)) &&
            (v->kind != GXP_VALUE_CONSTANT || !memcmp(&a->constant, &v->constant, sizeof v->constant)))
            return table[slot];
        if (++slot == n) slot = 0;
    }
    return 0;
}

GxpResult gxp_simplify_values(GxpValue *values, size_t *count, uint32_t *scratch,
                             size_t capacity) {
    if (!count || (*count && (!values || !scratch))) return GXP_INVALID_ARGUMENT;
    size_t n = *count;
    if (n >= UINT32_MAX || n > SIZE_MAX / sizeof *values) return GXP_INVALID_SIZE;
    if (capacity < n) return GXP_INSUFFICIENT_STORAGE;
    /* Check the whole graph before mutating any of it. */
    for (size_t i = 0; i < n; ++i) {
        if (values[i].argument_count > 8) return GXP_INVALID_ARGUMENT;
        for (unsigned j = 0; j < values[i].argument_count; ++j)
            if (values[i].arguments[j] > i) return GXP_INVALID_ARGUMENT;
    }
    if (n) memset(scratch, 0, n * sizeof *scratch);
    for (size_t i = 0; i < n; ++i) {
        GxpValue *v = &values[i];
        for (unsigned j = 0; j < v->argument_count; ++j) {
            if (!v->arguments[j]) continue;
            const GxpValue *a = &values[v->arguments[j] - 1];
            if (a->argument_count == UINT8_MAX) v->arguments[j] = a->arguments[0];
        }
        uint32_t replacement = simplify(values, v);
        if (!replacement) replacement = common_value(values, (uint32_t)i + 1, scratch, n);
        if (replacement) {
            /* This unreachable record now forwards directly to a canonical ID.
             * It cannot be an output or gap and is discarded during compaction. */
            v->argument_count = UINT8_MAX;
            v->arguments[0] = replacement;
        }
    }
    /* Reuse the hash table first for liveness, then for compact IDs. */
    if (n) memset(scratch, 0, n * sizeof *scratch);
    for (size_t i = n; i > 0; --i) {
        const GxpValue *v = &values[i - 1];
        if (v->kind == GXP_VALUE_OUTPUT || v->kind == GXP_VALUE_GAP) scratch[i - 1] = 1;
        if (!scratch[i - 1]) continue;
        for (unsigned j = 0; j < v->argument_count; ++j)
            if (v->arguments[j]) scratch[v->arguments[j] - 1] = 1;
    }
    size_t kept = 0;
    for (size_t i = 0; i < n; ++i) {
        if (!scratch[i]) continue;
        GxpValue v = values[i];
        for (unsigned j = 0; j < v.argument_count; ++j)
            if (v.arguments[j]) v.arguments[j] = scratch[v.arguments[j] - 1];
        values[kept++] = v;
        scratch[i] = (uint32_t)kept;
    }
    *count = kept;
    return GXP_SUCCESS;
}
