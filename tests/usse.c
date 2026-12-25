#include <gxp.h>
#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%d: %s\n", __LINE__, #expr); return 1; } } while (0)

static void encode(uint8_t *p, uint64_t word) {
    for (unsigned i = 0; i < 8; ++i) p[i] = (uint8_t)(word >> (i * 8));
}

/* Build test words from isolated fields, independently of the library. */
#define F(n, offset) ((uint64_t)(n) << (offset))
#define MAJOR(n) F(n, 59)
#define SPECIAL(op, cat) (MAJOR(31) | F(op, 56) | F(cat, 52))

static int check_formats(void) {
    static const struct {
        uint64_t word;
        GxpDecodeStatus status;
        const char *name, *operand;
    } cases[] = {
        {MAJOR(0), GXP_USSE_DECODED, "VMAD2.F32", "r0"},
        {MAJOR(1), GXP_USSE_DECODED, "VMUL", "F32"},
        {MAJOR(2) | F(6,12), GXP_USSE_DECODED, "VMAX", "F16"},
        {MAJOR(3) | F(1,54) | F(5,34), GXP_USSE_DECODED, "VDP3", "clip=5"},
        {MAJOR(4) | F(5,44) | F(5,18), GXP_USSE_DECODED, "VDUAL", "|| VMOV"},
        {MAJOR(5) | F(5,44) | F(5,18), GXP_USSE_DECODED, "VDUAL", "xxxx"},
        {MAJOR(6) | F(3,41), GXP_USSE_DECODED, "VEXP", "F32"},
        {MAJOR(7) | F(1,46) | F(1,54) | F(3,12), GXP_USSE_DECODED, "VMOVC", "r3.x < 0"},
        {MAJOR(7) | F(2,46) | F(1,39) | F(1,50), GXP_USSE_DECODED, "VMOVCU8", "o0.x != 0"},
        {MAJOR(7) | F(3,46), GXP_USSE_UNKNOWN, ".word", ""},
        {MAJOR(7) | F(6,40), GXP_USSE_PARTIAL, "VMOV", "U8"},
        {MAJOR(8) | F(2,7), GXP_USSE_DECODED, "VPCK", "U8 r2."},
        {MAJOR(8) | F(7,41), GXP_USSE_PARTIAL, "VPCK", "C10"},
        {MAJOR(9) | F(1,47) | F(14,14) | F(2,34), GXP_USSE_DECODED, "VTST", "VSUB.F32 p2"},
        {MAJOR(9) | F(1,18) | F(15,14), GXP_USSE_DECODED, "VTST", "ISUBU32"},
        {MAJOR(9) | F(14,14) | F(1,42) | F(2,40), GXP_USSE_DECODED, "VTST", "test=lt"},
        {MAJOR(9), GXP_USSE_PARTIAL, "VTST", "alu=0:0"},
        {MAJOR(10), GXP_USSE_DECODED, "AND", "U32"},
        {MAJOR(11), GXP_USSE_DECODED, "XOR", "U32"},
        {MAJOR(12), GXP_USSE_DECODED, "SHL", "U32"},
        {MAJOR(13), GXP_USSE_DECODED, "SHR", "U32"},
        {MAJOR(14), GXP_USSE_PARTIAL, "RLP", "U32"},
        {MAJOR(15) | F(3,18) | F(2,14), GXP_USSE_DECODED, "VTSTMSK", "XOR r0"},
        {MAJOR(15) | F(2,18) | F(3,36), GXP_USSE_PARTIAL, "VTSTMSK", "alu="},
        {MAJOR(16) | F(3,18), GXP_USSE_DECODED, "SOP2", "color=max"},
        {MAJOR(17) | F(1,52) | F(1,34), GXP_USSE_DECODED, "SOP3", "pa0, r0, r0 color=sub"},
        {MAJOR(17) | F(2,52), GXP_USSE_PARTIAL, "SOP3", "color=min"},
        {MAJOR(18) | F(1,40), GXP_USSE_PARTIAL, "SOP2M", "sel="},
        {MAJOR(18) | F(5,43), GXP_USSE_DECODED, "SOP2M", "r0.xz"},
        {MAJOR(19) | F(1,43) | F(1,35), GXP_USSE_DECODED, "I8MAD", "U8.sat r0, -r0"},
        {MAJOR(20) | F(3,42), GXP_USSE_DECODED, "I16MAD", "S16.sat"},
        {MAJOR(21) | F(1,43) | F(2,38), GXP_USSE_DECODED, "I32MAD", "src2_type=2"},
        {MAJOR(22), GXP_USSE_UNKNOWN, ".word", ""},
        {MAJOR(23), GXP_USSE_UNKNOWN, ".word", ""},
        {MAJOR(24), GXP_USSE_UNKNOWN, ".word", ""},
        {MAJOR(25) | F(1,43), GXP_USSE_PARTIAL, "I8MAD2", "U8.sat"},
        {MAJOR(26) | F(1,47) | F(1,40), GXP_USSE_DECODED, "I32MAD2", "o0, -r0"},
        {MAJOR(26) | F(1,53), GXP_USSE_PARTIAL, "I32MAD2", "sn=2"},
        {MAJOR(27), GXP_USSE_UNKNOWN, ".word", ""},
        {MAJOR(28) | F(1,42) | F(2,40) | F(3,30) | F(5,7), GXP_USSE_DECODED, "SMP", "sampler=sa10 lod=explicit"},
        {MAJOR(28) | F(3,37), GXP_USSE_DECODED, "SMP", "gather4.uv"},
        {MAJOR(28) | F(2,42) | F(3,40), GXP_USSE_DECODED, "SMP", "cube.sample"},
        {MAJOR(28) | F(3,42), GXP_USSE_PARTIAL, "SMP", "reserved"},
        {MAJOR(29) | F(2,42) | F(1,36), GXP_USSE_DECODED, "LDT", "16 r0"},
        {MAJOR(29) | F(3,42), GXP_USSE_PARTIAL, "LD?", ""},
        {MAJOR(30) | F(1,42) | F(2,36) | 7, GXP_USSE_DECODED, "STL", "8 r7"},
        {SPECIAL(0,0) | F(1,41) | 19, GXP_USSE_DECODED, "BA", "address=19 savelink"},
        {SPECIAL(2,0) | F(1,38) | 0xffffe, GXP_USSE_DECODED, "BR", "offset=-2"},
        {SPECIAL(0,0) | F(2,38), GXP_USSE_DECODED, "RET", ""},
        {SPECIAL(0,0) | F(5,38), GXP_USSE_DECODED, "NOP", ""},
        {SPECIAL(2,4) | F(1,30), GXP_USSE_DECODED, "PHAS", "o0, r0"},
        {SPECIAL(2,1) | 1, GXP_USSE_DECODED, "SMLSI", "src2=+1"},
        {SPECIAL(3,1) | F(7,36), GXP_USSE_DECODED, "SMBO", "dst=7"},
        {SPECIAL(3,2) | F(1,54) | F(2,35) | F(3,22), GXP_USSE_DECODED, "EMIT", "sideband=0x1083"},
        {SPECIAL(4,2) | F(63,44) | F(31,36) | 0x1fffff, GXP_USSE_DECODED, "LIMM", "r0, #0xffffffff"},
        {SPECIAL(1,3) | F(0x6f,28), GXP_USSE_DECODED, "KILL", ""},
        {SPECIAL(3,3) | F(1,37), GXP_USSE_DECODED, "DEPTHF", "two_sided=1"},
        {SPECIAL(0,3), GXP_USSE_PARTIAL, "PCOEFF", ""},
        {SPECIAL(0,3) | F(1,47), GXP_USSE_PARTIAL, "PTOFF", ""},
        /* Independent public vectors from open-shacccg/tests/test_usse.cpp. */
        {UINT64_C(0x38800422c5000000), GXP_USSE_DECODED, "VMOV", "F16 pa0.xz, sa0.xyzw"},
        {UINT64_C(0x48880185b007c006), GXP_USSE_DECODED, "VTST", "pa0, sa6 test=eq"},
        {UINT64_C(0xd08180042020c001), GXP_USSE_DECODED, "I32MAD2", "r1, sa3, r0, #1"},
        {UINT64_C(0xf804014000000000), GXP_USSE_DECODED, "NOP", "end"},
        {UINT64_C(0xf9300406f0000408), GXP_USSE_DECODED, "KILL", ""},
        {UINT64_C(0xf8000040000ffffa), GXP_USSE_DECODED, "BR", "offset=-6"}
    };
    uint8_t bytes[8];
    uint32_t groups = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        encode(bytes, cases[i].word);
        groups |= UINT32_C(1) << (cases[i].word >> 59);
        GxpInstruction inst;
        CHECK(gxp_disasm((GxpBytes){bytes, 8}, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
        if (inst.status != cases[i].status || strcmp(inst.mnemonic, cases[i].name) ||
            !strstr(inst.operands, cases[i].operand)) {
            fprintf(stderr, "case %u expected %s %s, got %s %s (%d)\n", (unsigned)i,
                    cases[i].name, cases[i].operand, inst.mnemonic, inst.operands, inst.status);
            return 1;
        }
    }
    CHECK(groups == UINT32_MAX);
    /* Sweep individual bit mutations on both streams, including reserved forms.
     * This checks safe decoding and formatting independently of GPU legality. */
    for (unsigned major = 0; major < 32; ++major) {
        for (unsigned bit = 0; bit < 59; ++bit) {
            for (unsigned fill = 0; fill < 2; ++fill) {
                uint64_t payload = fill ? MAJOR(1) - 1 : 0;
                uint64_t word = MAJOR(major) | (payload ^ F(1, bit));
                encode(bytes, word);
                for (unsigned stream = 0; stream < 2; ++stream) {
                    GxpInstruction inst;
                    CHECK(gxp_disasm((GxpBytes){bytes, 8}, (GxpStream)stream, 0, &inst) == GXP_SUCCESS);
                    CHECK(inst.word == word && inst.mnemonic && inst.predicate);
                    GxpRepeatState state = {0};
                    GxpIrPacket packet;
                    CHECK(gxp_lift(&inst, &state, 0, &packet) == GXP_SUCCESS);
                    CHECK(packet.word == word && packet.operation_count >= 1 && packet.operation_count <= 2);
                    if (inst.status != GXP_USSE_DECODED) CHECK(packet.operations[0].kind == GXP_IR_OPAQUE);
                    CHECK(inst.operation_count <= 2 && inst.condition <= GXP_PRED_NOT_P2);
                    if (inst.status == GXP_USSE_UNKNOWN) CHECK(!inst.operation_count);
                    if (inst.status == GXP_USSE_DECODED)
                        CHECK(inst.operation_count == (major == 4 || major == 5 ? 2 : 1));
                    for (unsigned k = 0; k < inst.operation_count; ++k) {
                        const GxpOperation *op = &inst.operations[k];
                        CHECK(op->opcode != GXP_OP_UNKNOWN && op->source_count <= 3);
                        CHECK(op->write_mask <= 15 && op->repeat_count <= 15);
                        for (unsigned j = 0; j < op->source_count; ++j) {
                            CHECK(op->sources[j].bank != GXP_BANK_NONE);
                            CHECK(op->sources[j].swizzle[4] == 0);
                        }
                    }
                    CHECK(strlen(inst.operands) < sizeof inst.operands - 1);
                }
            }
        }
    }
    return 0;
}

static unsigned dual_arity(unsigned op) {
    if (op == 0 || op == 8) return 3;
    if (op == 1 || op == 3 || op == 4 || (op >= 9 && op <= 11)) return 2;
    return 1;
}

static int check_dual(void) {
    GxpDual pair;
    CHECK(!gxp_decode_dual(0, GXP_PRIMARY, &pair));
    CHECK(!gxp_decode_dual(MAJOR(4), GXP_PRIMARY, NULL));
    /* Exercise all opcode pairs, source configurations and destination routes.
     * A valid pair fits in four distinct input slots. */
    for (unsigned a = 0; a < 16; ++a)
    for (unsigned b = 0; b < 16; ++b)
    for (unsigned config = 0; config < 4; ++config)
    for (unsigned route = 0; route < 2; ++route) {
        uint64_t w = MAJOR(4) | F(a & 7,44) | F(a >> 3,54) | F(b & 7,18) |
                     F(b >> 3,43) | F(config,16) | F(route,42) | F(5,7) | F(3,28);
        unsigned n = dual_arity(a), m = dual_arity(b);
        int valid = a < 14 && b && b < 14 && n + m <= 4 && !(n == 2 && config == 3);
        CHECK(gxp_decode_dual(w, GXP_PRIMARY, &pair) == valid);
        if (!valid) {
            CHECK(!pair.operations[0].mnemonic && !pair.operations[1].source_count);
            continue;
        }
        CHECK(pair.operations[0].source_count == n && pair.operations[1].source_count == m);
        CHECK(!strcmp(pair.operations[route].dst, "i3") && pair.operations[route].write_mask == 5);
        CHECK(!strcmp(pair.operations[1 - route].dst, "r0"));
        unsigned seen = 0;
        for (unsigned k = 0; k < 2; ++k) {
            const GxpDualOperation *op = &pair.operations[k];
            for (unsigned j = 0; j < op->source_count; ++j) {
                unsigned slot = op->sources[j].slot;
                CHECK(slot < 4 && !(seen & (1u << slot)));
                seen |= 1u << slot;
            }
        }
        CHECK((seen & 8) != 0);
    }
    /* VMOV reads U before FMAD consumes GPI0, GPI1 and implicit GPI2.
     * The primary writes i1, also an input to the secondary operation. */
    uint64_t w = MAJOR(5) | F(5,44) | F(1,43) | F(1,28) | F(1,12) |
                 F(1,14) | F(1,47) | F(1,53) | F(1,54) | F(3,7) | 7;
    CHECK(gxp_decode_dual(w, GXP_SECONDARY, &pair));
    const GxpDualOperation *p = pair.operations, *s = p + 1;
    CHECK(pair.half_precision && pair.vector_width == 4);
    CHECK(!strcmp(p->mnemonic, "VMOV") && !strcmp(p->dst, "i1") && p->write_mask == 11);
    CHECK(p->sources[0].slot == GXP_DUAL_UNIFIED && !strcmp(p->sources[0].reg, "sa14"));
    CHECK(p->sources[0].absolute && p->sources[0].negate);
    CHECK(!strcmp(s->mnemonic, "FMAD") && s->write_mask == 3);
    CHECK(!strcmp(s->sources[0].reg, "i0") && !strcmp(s->sources[1].reg, "i1"));
    CHECK(!strcmp(s->sources[2].reg, "i2") && !strcmp(s->sources[2].swizzle, "x"));
    return 0;
}

static int check_operations(void) {
    uint8_t bytes[8];
    GxpInstruction inst;
    const GxpOperation *op = inst.operations;
    GxpBytes code = {bytes, sizeof bytes};
    encode(bytes, MAJOR(1) | F(6,56) | F(5,39) | F(3,37) | F(1,32) |
                  F(2,22) | F(1,12) | F(61,6) | 4);
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(inst.condition == GXP_PRED_NOT_P2 && inst.operation_count == 1);
    CHECK(op->opcode == GXP_OP_VADD && op->source_count == 2 && op->write_mask == 5);
    CHECK(op->destination.bank == GXP_BANK_OUTPUT && op->destination.value == 4);
    CHECK(op->destination.format == GXP_FMT_F32);
    CHECK(op->sources[0].bank == GXP_BANK_INTERNAL && op->sources[0].value == 1);
    CHECK(op->sources[0].absolute && op->sources[0].negate);
    CHECK(op->sources[1].bank == GXP_BANK_TEMP && op->sources[1].value == 8);
    CHECK(!strcmp(op->sources[1].swizzle, "xxxx"));
    CHECK(gxp_disasm(code, GXP_SECONDARY, 0, &inst) == GXP_SUCCESS);
    CHECK(op->destination.bank == GXP_BANK_SECONDARY && op->sources[0].bank == GXP_BANK_INTERNAL);
    CHECK(op->sources[1].bank == GXP_BANK_SECONDARY);

    encode(bytes, MAJOR(7) | F(1,46) | F(5,40) | F(1,54) | F(1,39) |
                  F(2,44) | F(2,12) | F(3,6) | 4);
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(op->opcode == GXP_OP_VMOVC && op->comparison == GXP_COMPARE_LE);
    CHECK(op->source_count == 3 && op->repeat_count == 2);
    CHECK(op->sources[0].value == 4 && op->sources[1].value == 6 && op->sources[2].value == 8);

    encode(bytes, MAJOR(29) | F(1,36) | F(15,44) | F(1,35));
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(op->opcode == GXP_OP_LDA && op->transfer_bits == 16 && op->transfer_count == 16);
    CHECK(op->details.memory.decrement && op->source_count == 3);
    encode(bytes, SPECIAL(0,0) | F(1,41) | F(1,38) | 0xffffa);
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(op->opcode == GXP_OP_BR && op->branch_target == -6 && op->details.branch.save_link);
    CHECK(!op->source_count && op->destination.bank == GXP_BANK_NONE);

    const uint64_t words[] = {MAJOR(14), MAJOR(25) | F(1,43), SPECIAL(0,3), SPECIAL(0,3) | F(1,47)};
    const GxpOpcode ids[] = {GXP_OP_RLP, GXP_OP_I8MAD2, GXP_OP_PCOEFF, GXP_OP_PTOFF};
    for (unsigned i = 0; i < 4; ++i) {
        encode(bytes, words[i]);
        CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
        CHECK(inst.word == words[i] && inst.status == GXP_USSE_PARTIAL && inst.operation_count == 1);
        CHECK(op->opcode == ids[i] && op->source_count == (i == 0 ? 2 : i == 1 ? 3 : 0));
        CHECK(op->destination.bank == (i < 2 ? GXP_BANK_TEMP : GXP_BANK_NONE));
        CHECK(op->saturate == (i == 1));
    }
    encode(bytes, MAJOR(14) | F(1,56) | F(1,34) | F(2,14) | F(3,7) | F(5,21) | F(2,44));
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(inst.condition == GXP_PRED_P0 && op->destination.format == GXP_FMT_U16);
    CHECK(op->destination.value == 5 && op->sources[0].value == 3 && op->repeat_count == 2);
    CHECK(op->sources[1].bank == GXP_BANK_PREDICATE && op->sources[1].value == 2);
    encode(bytes, MAJOR(25) | F(3,7) | F(4,0) | F(2,14) | F(1,34) | F(1,35) | F(1,47) | F(1,41));
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(op->sources[0].value == 3 && op->sources[1].value == 4 && op->sources[2].value == 2);
    CHECK(op->sources[2].bank == GXP_BANK_PRIMARY && op->sources[2].negate);
    CHECK(op->details.mad8.color_complement == 2 && op->details.mad8.alpha_select);
    CHECK(gxp_disasm(code, GXP_PRIMARY, 1, &inst) == GXP_OUT_OF_RANGE);
    CHECK(!inst.operation_count && op->opcode == GXP_OP_UNKNOWN);
    return 0;
}

static int check_waits(void) {
    uint8_t bytes[40];
    GxpBytes code = {bytes, sizeof bytes};
    GxpInstruction inst;
    encode(bytes, MAJOR(29));
    encode(bytes+8, MAJOR(29) | F(1,32));
    encode(bytes+16, SPECIAL(1,2));
    encode(bytes+24, SPECIAL(1,2) | F(1,32));
    encode(bytes+32, SPECIAL(1,2));
    for (unsigned j = 0; j < 2; ++j) {
        CHECK(gxp_disasm(code,GXP_SECONDARY,2+j,&inst) == GXP_SUCCESS);
        CHECK(inst.operations[0].opcode == GXP_OP_WDF && inst.operations[0].details.memory.drc == j);
    }
    CHECK(gxp_disasm(code,GXP_SECONDARY,4,&inst) == GXP_SUCCESS && inst.status == GXP_USSE_UNKNOWN);
    encode(bytes, MAJOR(28));
    encode(bytes+8, MAJOR(29));
    CHECK(gxp_disasm(code,GXP_PRIMARY,2,&inst) == GXP_SUCCESS && inst.operations[0].opcode == GXP_OP_WDF);
    encode(bytes+16, SPECIAL(1,2) | F(1,43));
    CHECK(gxp_disasm(code,GXP_PRIMARY,2,&inst) == GXP_SUCCESS && inst.operations[0].opcode == GXP_OP_WDF);
    encode(bytes, MAJOR(29));
    CHECK(gxp_disasm(code,GXP_PRIMARY,2,&inst) == GXP_SUCCESS && inst.status == GXP_USSE_UNKNOWN);
    encode(bytes+16, SPECIAL(1,2));
    encode(bytes+8, SPECIAL(0,0) | F(1,38) | 1);
    CHECK(gxp_disasm(code,GXP_SECONDARY,2,&inst) == GXP_SUCCESS && inst.status == GXP_USSE_UNKNOWN);
    encode(bytes, MAJOR(28) | F(1,32));
    encode(bytes+8, SPECIAL(1,2) | F(1,43) | F(1,32));
    CHECK(gxp_disasm(code,GXP_PRIMARY,1,&inst) == GXP_SUCCESS);
    CHECK(inst.operations[0].opcode == GXP_OP_SMP_SPEC && inst.operations[0].details.sample.drc == 1);
    encode(bytes+8, SPECIAL(1,2));
    CHECK(gxp_disasm(code,GXP_PRIMARY,1,&inst) == GXP_SUCCESS && inst.status == GXP_USSE_UNKNOWN);
    return 0;
}

static int constants(void) {
    GxpOperand source = {0};
    float value = 7.0f;
    source.bank = GXP_BANK_CONSTANT;
    source.format = GXP_FMT_F32;
    source.value = 1;
    CHECK(gxp_constant(&source,0,&value) && value == 0.0f);
    CHECK(gxp_constant(&source,1,&value) && value == 1.0f);
    source.value = 12;
    CHECK(gxp_constant(&source,0,&value) && value == 0.5f);
    CHECK(gxp_constant(&source,1,&value) && value == 0.25f);

    /* A slot has two F32 or four F16 components. */
    CHECK(!gxp_constant(&source,2,&value) && value == 0.25f);
    source.format = GXP_FMT_F16;
    source.value = 35;
    for (unsigned i = 0; i < 4; ++i)
        CHECK(gxp_constant(&source,i,&value) && value == (float)(2u << i));
    CHECK(!gxp_constant(&source,4,&value));
    source.value = 50;
    CHECK(!gxp_constant(&source,0,&value));

    /* Halves with a sign, the smallest subnormal, and infinity. */
    source.bank = GXP_BANK_IMMEDIATE;
    source.value = 0x0001c000;
    CHECK(gxp_constant(&source,0,&value) && value == -2.0f);
    CHECK(gxp_constant(&source,1,&value) && value == 1.0f/16777216.0f);
    source.value = 0x7c00;
    CHECK(gxp_constant(&source,0,&value) && value > 3.4e38f);
    source.format = GXP_FMT_F32;
    source.value = 0x3fc00000;
    CHECK(gxp_constant(&source,0,&value) && value == 1.5f);
    CHECK(!gxp_constant(&source,1,&value));
    source.format = GXP_FMT_U32;
    CHECK(!gxp_constant(&source,0,&value));
    source.format = GXP_FMT_F32;
    source.bank = GXP_BANK_TEMP;
    CHECK(!gxp_constant(&source,0,&value) && !gxp_constant(NULL,0,&value) && !gxp_constant(&source,0,NULL));
    return 0;
}

/* KILL has its own predicate numbers. */
static int kill_predicates(void) {
    static const GxpPredicate expected[] = {GXP_PRED_ALWAYS, GXP_PRED_NOT_P0, GXP_PRED_NOT_P1, GXP_PRED_P0};
    uint8_t bytes[8];
    GxpBytes code = {bytes, sizeof bytes};
    GxpInstruction inst;
    for (unsigned i = 0; i < 4; ++i) {
        encode(bytes, SPECIAL(1,3) | F(0x6f,28) | F(i,41));
        CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
        CHECK(inst.status == GXP_USSE_DECODED && inst.operations[0].opcode == GXP_OP_KILL);
        CHECK(inst.condition == expected[i]);
    }
    return 0;
}

int main(void) {
    CHECK(!check_waits());
    CHECK(check_operations() == 0);
    CHECK(check_dual() == 0);
    CHECK(check_formats() == 0);
    CHECK(constants() == 0);
    CHECK(kill_predicates() == 0);
    uint8_t bytes[17] = {0};
    GxpBytes code = {bytes + 1, 16};
    GxpInstruction inst;
    CHECK(gxp_disasm(code, GXP_PRIMARY, 2, &inst) == GXP_OUT_OF_RANGE);
    CHECK(gxp_disasm(code, GXP_PRIMARY, SIZE_MAX, &inst) == GXP_OUT_OF_RANGE);
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, NULL) == GXP_INVALID_ARGUMENT);
    CHECK(gxp_disasm((GxpBytes){NULL, 8}, GXP_PRIMARY, 0, &inst) == GXP_INVALID_ARGUMENT);
    CHECK(gxp_disasm((GxpBytes){bytes, 7}, GXP_PRIMARY, 0, &inst) == GXP_INVALID_SIZE);

    uint64_t add = (1ULL << 59) | (4ULL << 56) | (4ULL << 44) | (3ULL << 39)
                 | (1ULL << 32) | (2ULL << 30) | (1ULL << 12) | 2;
    encode(bytes + 9, add);
    CHECK(gxp_disasm(code, GXP_PRIMARY, 1, &inst) == GXP_SUCCESS);
    CHECK(inst.word == add && inst.status == GXP_USSE_DECODED);
    CHECK(!strcmp(inst.mnemonic, "VADD") && !strcmp(inst.predicate, "!p0"));
    CHECK(!strcmp(inst.operands, "F32 o0.xy, pa0.xxxx, r4.xyzw"));
    CHECK(gxp_disasm(code, GXP_SECONDARY, 1, &inst) == GXP_SUCCESS);
    CHECK(!strcmp(inst.operands, "F32 sa0.xy, sa0.xxxx, sa4.xyzw"));

    encode(bytes + 1, (8ULL << 59) | (6ULL << 41) | (15ULL << 34) | (1ULL << 16)
                    | (2ULL << 14) | (3ULL << 19) | 2);
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(!strcmp(inst.mnemonic, "VPCK"));
    CHECK(!strcmp(inst.operands, "U8 r0.xyzw, F32 r0+r2.xyzw repeat=0"));
    encode(bytes + 1, (3ULL << 59) | (1ULL << 39) | (4ULL << 18) | (1ULL << 6));
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(!strcmp(inst.mnemonic, "VDP3"));
    CHECK(!strcmp(inst.operands, "r0.x, r0.yxx, i0.xyz repeat=0 mode=0"));
    encode(bytes + 1, (3ULL << 59) | (1ULL << 53) | (1ULL << 52) | (2ULL << 39));
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(!strcmp(inst.mnemonic, "VMAD4"));
    CHECK(!strcmp(inst.operands, "r0.y, i0.xxxx, r0.xxxx, i0.xxxx repeat=0 mode=0"));
    encode(bytes + 1, (31ULL << 59) | (2ULL << 56) | (4ULL << 52) | (1ULL << 50) | 7);
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(!strcmp(inst.mnemonic, "PHAS") && strstr(inst.operands, "addr=0x7"));
    encode(bytes + 1, (28ULL << 59) | 1);
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(inst.status == GXP_USSE_DECODED && !strcmp(inst.mnemonic, "SMP"));
    CHECK(strstr(inst.operands, "1D.sample") && strstr(inst.operands, "lod=implicit"));
    uint64_t dual = (4ULL << 59) | (5ULL << 44) | (4ULL << 48) |
                    (4ULL << 38) | (2ULL << 18) | (7ULL << 7) | 3;
    encode(bytes + 1, dual);
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(inst.status == GXP_USSE_DECODED && !strcmp(inst.mnemonic, "VDUAL"));
    CHECK(!strcmp(inst.operands, "F32 VMOV i0.xyz, r6.xyz || VSSQ r0.x, i0.xyz"));
    CHECK(inst.operation_count == 2 && inst.operations[0].opcode == GXP_OP_VMOV);
    CHECK(inst.operations[1].opcode == GXP_OP_VSSQ && inst.operations[1].write_mask == 1);
    CHECK(inst.operations[0].destination.bank == GXP_BANK_INTERNAL);
    CHECK(inst.operations[1].sources[0].bank == GXP_BANK_INTERNAL);
    encode(bytes + 1, dual | (1ULL << 42) | (1ULL << 59) | (1ULL << 54));
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(!strcmp(inst.operands, "F32 VMOV r0.xy, r6.xyzw || VSSQ i0.xyzw, i0.xyzw"));
    encode(bytes + 1, (4ULL << 59) | (3ULL << 44) | (1ULL << 18) | (3ULL << 16));
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(inst.status == GXP_USSE_PARTIAL);

    uint64_t bw = (10ULL << 59) | (1ULL << 48) | (2ULL << 28) | (1ULL << 35);
    encode(bytes + 1, bw | (31ULL << 38) | 3);
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(!strcmp(inst.mnemonic, "OR") && !strcmp(inst.operands, "U32 r0, r0, #0x80000001 repeat=0"));
    CHECK(inst.operations[0].sources[1].bank == GXP_BANK_IMMEDIATE);
    CHECK(inst.operations[0].sources[1].value == UINT32_C(0x80000001));
    encode(bytes + 1, bw | (1ULL << 34) | (1ULL << 43) | (16ULL << 38) | (1ULL << 14));
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(!strcmp(inst.operands, "U16 r0, r0, #0xff7f repeat=0"));
    encode(bytes + 1, (13ULL << 59) | (1ULL << 35) | (1ULL << 38) | 4);
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(!strcmp(inst.mnemonic, "ASR") && strstr(inst.operands, "rol(r4,1)"));

    GxpRepeatState state = {0};
    encode(bytes + 1, (0xfa1ULL << 52) | (1ULL << 32) | 0xfe01031b);
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(!strcmp(inst.mnemonic, "SMLSI") && strstr(inst.operands, "dst=-2"));
    CHECK(strstr(inst.operands, "src2=[3,2,1,0]"));
    CHECK(!gxp_update_repeats(&state, &inst));
    encode(bytes + 1, bw | (15ULL << 44));
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(gxp_update_repeats(&state, &inst) == 16);
    CHECK(state.offsets[1][0] == -2 && state.offsets[2][2] == 6);
    CHECK(state.offsets[0][3] == 3 && state.offsets[3][3] == 0);
    CHECK(state.offsets[15][0] == -30);
    GxpRepeatRow rows[16];
    CHECK(gxp_repeat_registers(&state, &inst, GXP_PRIMARY, rows) == 16);
    CHECK(!strcmp(rows[1].dst, "?") && !strcmp(rows[1].src1, "r3") && !*rows[1].src2);
    encode(bytes + 1, MAJOR(10) | F(4,44));
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(gxp_repeat_registers(&state, &inst, GXP_PRIMARY, rows) == 5);
    CHECK(!strcmp(rows[0].src2, "r3") && !strcmp(rows[4].src2, "?"));

    encode(bytes + 1, MAJOR(7) | F(5,40) | F(1,44) | F(4,18) | F(1,6));
    CHECK(gxp_disasm(code, GXP_SECONDARY, 0, &inst) == GXP_SUCCESS);
    CHECK(gxp_repeat_registers(&state, &inst, GXP_SECONDARY, rows) == 2);
    CHECK(!strcmp(rows[1].dst, "sa4") && !strcmp(rows[1].src1, "sa8"));
    encode(bytes + 1, MAJOR(8) | F(6,41) | F(1,44) | F(126,21) | F(2,8));
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(gxp_repeat_registers(&state, &inst, GXP_PRIMARY, rows) == 2);
    CHECK(!strcmp(rows[1].dst, "i0") && !strcmp(rows[1].src1, "r10"));
    CHECK(!strcmp(rows[0].src2, "r6") && !strcmp(rows[1].src2, "r4"));

    GxpInstruction ret;
    encode(bytes + 1, SPECIAL(0,0) | F(2,38));
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &ret) == GXP_SUCCESS);
    CHECK(!gxp_update_repeats(&state, &ret) && state.invalidated);
    CHECK(gxp_repeat_registers(&state, &inst, GXP_PRIMARY, rows) == 2);
    CHECK(!strcmp(rows[1].dst, "?"));
    state = (GxpRepeatState){0};
    CHECK(gxp_repeat_registers(&state, &inst, GXP_PRIMARY, rows) == 2);
    CHECK(!strcmp(rows[1].dst, "i3") && !strcmp(rows[1].src1, "r6"));
    for (unsigned mode = 0; mode < 4; ++mode) {
        encode(bytes + 1, MAJOR(3) | F(3,44) | F(8,39) | F(mode,47));
        CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
        CHECK(gxp_repeat_registers(&state, &inst, GXP_PRIMARY, rows) == 4);
        CHECK(!strcmp(rows[3].dst, "r0") && !strcmp(rows[1].mask, "x"));
        CHECK(!strcmp(rows[3].src1, mode == 3 ? "r6" : mode == 1 ? "r0" : "r12"));
        CHECK(!strcmp(rows[3].src2, mode == 1 || mode == 2 ? "i3" : "i0"));
    }
    encode(bytes + 1, MAJOR(3) | F(1,53) | F(1,44) | F(3,47));
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(gxp_repeat_registers(&state, &inst, GXP_PRIMARY, rows) == 2);
    CHECK(!strcmp(rows[1].dst, "r4") && !strcmp(rows[1].src0, "i0"));

    /* VCOMP has paired eight-bit addresses and uses SMLSI dst and src1. */
    encode(bytes + 1, MAJOR(6) | F(2,44) | F(65,21) | F(68,7) | 1);
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(gxp_repeat_registers(&state, &inst, GXP_PRIMARY, rows) == 3);
    CHECK(!strcmp(rows[2].dst, "r134") && !strcmp(rows[2].src1, "r140"));
    state.control = (0xfa1ULL << 52) | 0xfe000300;
    CHECK(gxp_repeat_registers(&state, &inst, GXP_PRIMARY, rows) == 3);
    CHECK(!strcmp(rows[2].dst, "r122") && !strcmp(rows[2].src1, "r148"));

    /* Canonical EMIT control word published by open-shacccg. */
    encode(bytes + 1, UINT64_C(0xfb275000a0200000));
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(inst.status == GXP_USSE_DECODED && !strcmp(inst.mnemonic, "EMIT"));
    CHECK(inst.operations[0].details.emit.free_partition && inst.operations[0].details.emit.target == 1);
    bytes[1] ^= 1;
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(inst.status == GXP_USSE_DECODED && strstr(inst.operands, "#1"));
    bytes[6] |= 2; /* Reserved EMIT bit 41. */
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(inst.status == GXP_USSE_PARTIAL);
    encode(bytes + 1, UINT64_MAX);
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(inst.status == GXP_USSE_UNKNOWN && inst.word == UINT64_MAX);
    CHECK(!gxp_update_repeats(&state, &inst) && !state.control);
    return 0;
}
