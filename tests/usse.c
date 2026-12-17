#include <gxp.h>
#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%d: %s\n", __LINE__, #expr); return 1; } } while (0)

static void encode(uint8_t *p, uint64_t word) {
    for (unsigned i = 0; i < 8; ++i) p[i] = (uint8_t)(word >> (i * 8));
}

int main(void) {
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
    CHECK(inst.status == GXP_USSE_PARTIAL && !strcmp(inst.mnemonic, "SMP"));
    encode(bytes + 1, UINT64_MAX);
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(inst.status == GXP_USSE_UNKNOWN && inst.word == UINT64_MAX);
    return 0;
}
