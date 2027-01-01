#include <gxp.h>
#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%d: %s\n", __LINE__, #expr); return 1; } } while (0)

typedef struct {
    unsigned count;
    GxpBinding rows[16];
} Bindings;

static void collect(const GxpBinding *row, void *context) {
    Bindings *bindings = context;
    if (bindings->count < 16) bindings->rows[bindings->count] = *row;
    ++bindings->count;
}

static void put_instruction(uint8_t *p, uint64_t word) {
    for (unsigned i = 0; i < 8; ++i) p[i] = (uint8_t)(word >> (8 * i));
}

static int check_values(void) {
    uint8_t b[248] = {0};
    memcpy(b, "GXP", 3);
    b[4] = 1;
    b[5] = 5;
    b[8] = sizeof b;
    b[0x2c] = 0xb0 - 0x2c;
    b[0x3c] = 2;
    b[0x40] = 0xa0 - 0x40;
    b[0x70] = 2;
    b[0x74] = 0xd0 - 0x74;
    b[0x90] = 1;
    b[0x94] = 0xe0 - 0x94;
    b[0xe0] = 16;
    b[0xe6] = 2;
    b[0xd6] = 0x80;
    b[0xd7] = 0x3f;
    b[0xd8] = 1;
    b[0xdf] = 0x40;
    /* Copy sa0.xy into o0.xy, then overwrite only x with the original y. */
    uint64_t mov = (UINT64_C(7) << 59) | (UINT64_C(5) << 40) | (UINT64_C(1) << 32);
    put_instruction(b + 0xa0, mov | (UINT64_C(3) << 30) | (UINT64_C(4) << 35) | (3u << 24));
    put_instruction(b + 0xa8, mov | (UINT64_C(1) << 30) | (UINT64_C(1) << 35) | (1u << 24));
    GxpProgram p;
    GxpValue v[16];
    size_t count;
    CHECK(gxp_parse(&p, b, sizeof b) == GXP_SUCCESS);
    CHECK(gxp_reconstruct(NULL, v, 16, &count) == GXP_INVALID_ARGUMENT);
    CHECK(gxp_reconstruct(&p, NULL, 1, &count) == GXP_INVALID_ARGUMENT);
    CHECK(gxp_reconstruct(&p, v, 16, NULL) == GXP_INVALID_ARGUMENT);
    CHECK(gxp_reconstruct(&p, NULL, 0, &count) == GXP_SUCCESS && count == 6);
    CHECK(gxp_reconstruct(&p, v, 5, &count) == GXP_INSUFFICIENT_STORAGE && count == 6);
    CHECK(gxp_reconstruct(&p, v, 16, &count) == GXP_SUCCESS && count == 6);
    CHECK(v[0].constant == 1 && v[1].constant == 2);
    CHECK(v[2].kind == GXP_VALUE_OUTPUT && v[2].arguments[0] == 2 && v[3].arguments[0] == 2);
    CHECK(!v[4].arguments[0] && !v[5].arguments[0]);
    put_instruction(b + 0xa8, UINT64_C(31) << 59);
    CHECK(gxp_parse(&p, b, sizeof b) == GXP_SUCCESS);
    CHECK(gxp_reconstruct(&p, v, 16, &count) == GXP_SUCCESS && count == 7);
    CHECK(v[2].kind == GXP_VALUE_GAP && v[2].instruction == 1 && v[2].opcode == GXP_OP_BA);
    CHECK(!v[3].arguments[0] && !v[4].arguments[0]);

    /* A pair copy whose second register holds nothing leaves that lane unwritten. */
    put_instruction(b + 0xa8, mov | (UINT64_C(3) << 30) | (UINT64_C(5) << 35) | (3u << 24)); /* sa0.yz */
    CHECK(gxp_parse(&p, b, sizeof b) == GXP_SUCCESS);
    CHECK(gxp_reconstruct(&p, v, 16, &count) == GXP_SUCCESS && count == 6);
    CHECK(v[2].kind == GXP_VALUE_OUTPUT && v[2].arguments[0] == 2 && !v[3].arguments[0]);
    /* A copy that has no value at all stays a gap. */
    put_instruction(b + 0xa8, mov | (UINT64_C(3) << 30) | (UINT64_C(4) << 35) | (3u << 24) | (1u << 6)); /* sa2.xy */
    CHECK(gxp_parse(&p, b, sizeof b) == GXP_SUCCESS);
    CHECK(gxp_reconstruct(&p, v, 16, &count) == GXP_SUCCESS && count == 7);
    CHECK(v[2].kind == GXP_VALUE_GAP && v[2].instruction == 1);

    /* One side of a dual instruction copies sa0.xyz to i0, where sa2 holds nothing. The next one copies i0.xy to o0.xy. */
    put_instruction(b + 0xa0, UINT64_C(0x20842300ef950480));
    put_instruction(b + 0xa8, UINT64_C(0x3800052103000f00));
    CHECK(gxp_parse(&p, b, sizeof b) == GXP_SUCCESS);
    CHECK(gxp_reconstruct(&p, v, 16, &count) == GXP_SUCCESS && count <= 16);
    for (size_t i = 0; i < count; ++i) CHECK(v[i].kind != GXP_VALUE_GAP);
    CHECK(v[count - 4].arguments[0] == 1 && v[count - 3].arguments[0] == 2);
    put_instruction(b + 0xa0, mov | (UINT64_C(3) << 30) | (UINT64_C(4) << 35) | (3u << 24));

    /* COLOR0 reserves o4..o7. A shorter write must not shrink POSITION. */
    b[0xc1] = 8;
    uint64_t color = mov | (UINT64_C(3) << 30) | (2u << 18); /* sa0.xxxx */
    for (unsigned mask = 0; mask < 16; ++mask) {
        put_instruction(b + 0xa8, color | (mask << 24));
        CHECK(gxp_parse(&p, b, sizeof b) == GXP_SUCCESS);
        size_t expected = 6 + (mask == 1 ? 1 : mask == 3 ? 2 : mask == 7 ? 3 : 4);
        CHECK(gxp_reconstruct(&p, NULL, 0, &count) == GXP_SUCCESS && count == expected);
        CHECK(gxp_reconstruct(&p, v, 16, &count) == GXP_SUCCESS && count == expected);
        for (unsigned lane = 0; lane < count - 6; ++lane) {
            CHECK(v[6 + lane].kind == GXP_VALUE_OUTPUT && v[6 + lane].component == lane);
            CHECK(v[6 + lane].arguments[0] == ((mask >> lane) & 1));
        }
    }
    /* An unresolved w write cannot be mistaken for unused storage. */
    put_instruction(b + 0xa0, color | (7u << 24));
    put_instruction(b + 0xa8, mov | (2u << 18) | (8u << 24));
    CHECK(gxp_parse(&p, b, sizeof b) == GXP_SUCCESS);
    CHECK(gxp_reconstruct(&p, v, 16, &count) == GXP_SUCCESS && count == 11);
    CHECK(v[2].kind == GXP_VALUE_GAP && v[9].arguments[0] && !v[10].arguments[0]);
    b[0x77] = 255;
    CHECK(gxp_parse(&p, b, sizeof b) == GXP_INVALID_BINDINGS);
    return 0;
}

static int check_bindings(void) {
    uint8_t storage[321] = {0};
    uint8_t *b = storage + 1;
    memcpy(b, "GXP", 3);
    b[4] = 1;
    b[5] = 5;
    b[8] = 64;
    b[9] = 1;
    b[0x24] = 1;
    b[0x28] = 0xb0 - 0x28;
    b[0x3c] = 1;
    b[0x40] = 0xa0 - 0x40;
    b[0xb0] = 16;
    b[0xb4] = GXP_CATEGORY_UNIFORM;
    b[0xb5] = 0x23;
    b[0xb8] = 2;
    b[0xbc] = 3;
    b[0xc0] = 'u';
    b[0x90] = 2;
    b[0x94] = 0xd0 - 0x94;
    b[0xd0] = 2;
    b[0xd4] = 8;
    b[0xd6] = 12;
    b[0xd8] = 19;
    b[0xdc] = 42;
    b[0xde] = 4;
    b[0x2c] = 0xe0 - 0x2c;
    b[0xf1] = 8; /* COLOR0 */
    b[0xf4] = 3; /* TEXCOORD0.xyz */
    GxpProgram p;
    Bindings result = {0};
    GxpBinding *rows = result.rows;
    CHECK(gxp_parse(&p, b, 320) == GXP_SUCCESS);
    CHECK(gxp_visit_bindings(NULL, collect, &result) == GXP_INVALID_ARGUMENT);
    CHECK(gxp_visit_bindings(&p, NULL, NULL) == GXP_INVALID_ARGUMENT);
    CHECK(gxp_visit_bindings(&p, collect, &result) == GXP_SUCCESS && result.count == 4);
    CHECK(rows[0].bank == GXP_BANK_SECONDARY && rows[0].first == 11 && rows[0].words == 8);
    CHECK(rows[1].varying == GXP_VARYING_POSITION && rows[1].first == 0);
    CHECK(rows[2].varying == GXP_VARYING_COLOR && rows[2].first == 4);
    CHECK(rows[3].varying == GXP_VARYING_TEXCOORD && rows[3].first == 8 && rows[3].words == 3);

    /* Sixteen 16-bit query records end exactly at the declared boundary. */
    b[0x98] = 0x120 - 0x98;
    CHECK(gxp_parse(&p, b, 320) == GXP_SUCCESS);
    ++b[0x98];
    CHECK(gxp_parse(&p, b, 320) == GXP_INVALID_BINDINGS);
    b[0x98] = 0xa0 - 0x98;
    CHECK(gxp_parse(&p, b, 320) == GXP_OVERLAPPING_SECTIONS);
    b[0x98] = 0;

    b[0xd6] = 5;
    result.count = 0;
    CHECK(gxp_parse(&p, b, 320) == GXP_SUCCESS);
    CHECK(gxp_visit_bindings(&p, collect, &result) == GXP_SUCCESS && rows[0].words == 2);
    memset(b + 0xbc, 255, 4);
    result.count = 0;
    CHECK(gxp_parse(&p, b, 320) == GXP_SUCCESS);
    CHECK(gxp_visit_bindings(&p, collect, &result) == GXP_SUCCESS && rows[0].bank == GXP_BANK_NONE);

    b[0x14] = 1;
    b[0x1d] = 0x30;
    b[0xb4] = GXP_CATEGORY_SAMPLER;
    b[0xb7] = 0x10;
    memset(b + 0xbc, 0, 4);
    b[0xbc] = 3;
    b[0x80] = 1;
    b[0x84] = 0xc8 - 0x84;
    b[0xc8] = 14;
    b[0xca] = 2;
    b[0xe8] = 6;
    b[0xea] = 1;
    b[0xeb] = 4;
    b[0xec] = 1;
    b[0xf0] = 16;
    b[0xf1] = 0;
    b[0x100] = 2;
    b[0x101] = 0xa0;
    b[0x104] = 3;
    b[0x108] = 0xd0;
    result.count = 0;
    CHECK(gxp_parse(&p, b, 320) == GXP_SUCCESS);
    CHECK(gxp_visit_bindings(&p, collect, &result) == GXP_SUCCESS && result.count == 5);
    CHECK(rows[0].resource == 3 && rows[0].access == 3 && rows[0].cube);
    CHECK(rows[1].kind == GXP_BIND_SAMPLER_WORD && rows[1].layout_word == 2 && rows[1].first == 44);
    CHECK(rows[2].kind == GXP_BIND_INPUT && rows[2].varying == GXP_VARYING_COLOR && rows[2].words == 2);
    CHECK(rows[3].kind == GXP_BIND_TEXTURE_QUERY && rows[3].resource == 3 && rows[3].varying_index == 2);
    CHECK(rows[3].first == 2 && rows[3].words == 4);
    CHECK(rows[4].bank == GXP_BANK_PRIMARY && rows[4].first == 6 && rows[4].words == 2);
    const unsigned corrupt[] = {0x2f, 0x83, 0x87, 0x93, 0x97, 0xed, 0xf3};
    for (unsigned i = 0; i < sizeof corrupt / sizeof corrupt[0]; ++i) {
        b[corrupt[i]] = 255;
        CHECK(gxp_parse(&p, b, 320) == GXP_INVALID_BINDINGS && !p.bytes.data);
        b[corrupt[i]] = 0;
    }
    return 0;
}

static int test_mad(void) {
    GxpValue original[5] = {0};
    for (unsigned i = 0; i < 5; ++i) original[i].format = GXP_FMT_F32;
    original[0].kind = GXP_VALUE_INPUT;
    original[1].kind = GXP_VALUE_INPUT;
    original[2].kind = GXP_VALUE_CONSTANT;
    original[3].kind = GXP_VALUE_OPERATION;
    original[3].opcode = GXP_OP_VMAD3;
    original[3].argument_count = 3;
    original[3].arguments[0] = 1;
    original[3].arguments[1] = 2;
    original[3].arguments[2] = 3;
    original[4].kind = GXP_VALUE_OUTPUT;
    original[4].argument_count = 1;
    original[4].arguments[0] = 4;
    for (unsigned mode = 0; mode < 7; ++mode) {
        GxpValue v[5];
        memcpy(v, original, sizeof v);
        size_t count = 5;
        uint32_t scratch[5];
        if (mode == 1 || mode == 2) {
            v[2].constant = 1;
            v[3].opcode = GXP_OP_FMAD;
            v[3].arguments[mode - 1] = 3;
            v[3].arguments[2] = mode;
        }
        if (mode == 3) v[2].constant = 2;
        if (mode == 4) v[0].format = GXP_FMT_F16;
        if (mode == 5) for (unsigned j = 0; j < 5; ++j) v[j].format = GXP_FMT_F16;
        if (mode == 6) v[3].arguments[1] = 0;
        CHECK(gxp_simplify_values(v, &count, scratch, 5) == GXP_SUCCESS);
        const GxpValue *op = &v[count - 2];
        CHECK(op->opcode == (mode == 0 ? GXP_OP_VMUL : mode <= 2 ? GXP_OP_FADD : GXP_OP_VMAD3));
        CHECK(op->argument_count == (mode <= 2 ? 2 : 3));
        if (mode <= 2) CHECK(count == 4 && op->arguments[0] + op->arguments[1] == 3);
    }
    return 0;
}

static int test_common_values(void) {
    GxpValue v[12] = {0};
    uint32_t scratch[12];
    size_t n = 12;
    for (unsigned i = 0; i < n; ++i) v[i].format = GXP_FMT_F32;
    v[0].kind = GXP_VALUE_INPUT;
    v[1].kind = GXP_VALUE_CONSTANT;
    v[1].constant = 2;
    v[2] = v[1];
    for (unsigned i = 3; i <= 6; ++i) {
        v[i].kind = GXP_VALUE_OPERATION;
        v[i].opcode = GXP_OP_VMUL;
        v[i].argument_count = 2;
        v[i].arguments[0] = 1;
        v[i].arguments[1] = i == 3 ? 2 : 3;
        v[i].instruction = i;
    }
    v[5].format = GXP_FMT_F16;
    v[6].arguments[0] = 3;
    v[6].arguments[1] = 1;
    for (unsigned i = 7; i <= 10; ++i) {
        v[i].kind = GXP_VALUE_OUTPUT;
        v[i].argument_count = 1;
        v[i].arguments[0] = i - 3;
    }
    v[11].kind = GXP_VALUE_GAP;
    CHECK(gxp_simplify_values(v, &n, scratch, 12) == GXP_SUCCESS && n == 10);
    CHECK(v[2].instruction == 3 && v[3].format == GXP_FMT_F16);
    CHECK(v[5].arguments[0] == 3 && v[6].arguments[0] == 3);
    CHECK(v[7].arguments[0] == 4 && v[8].arguments[0] == 5 && v[9].kind == GXP_VALUE_GAP);
    return 0;
}

static int test_simplify(void) {
    GxpValue v[13] = {0};
    uint32_t scratch[13];
    size_t count = 13;
    for (unsigned i = 0; i < count; ++i) v[i].format = GXP_FMT_F32;
    v[0].kind = GXP_VALUE_INPUT;
    v[1].kind = GXP_VALUE_CONSTANT;
    v[1].constant = 1;
    v[2].kind = GXP_VALUE_OPERATION;
    v[2].opcode = GXP_OP_VMUL;
    v[2].argument_count = 2;
    v[2].arguments[0] = 2;
    v[2].arguments[1] = 1;
    v[3].kind = GXP_VALUE_CONSTANT;
    v[4] = v[2];
    v[4].opcode = GXP_OP_FADD;
    v[4].arguments[0] = 3;
    v[4].arguments[1] = 4;
    for (unsigned i = 5; i <= 6; ++i) {
        v[i].kind = GXP_VALUE_NEGATE;
        v[i].argument_count = 1;
        v[i].arguments[0] = i;
    }
    v[7].kind = GXP_VALUE_OUTPUT;
    v[7].argument_count = 1;
    v[7].arguments[0] = 7;
    v[8].kind = GXP_VALUE_GAP;
    v[9] = v[7];
    v[9].arguments[0] = 0;
    v[10] = v[2]; /* Dead expression. */
    v[11] = v[2];
    v[11].arguments[0] = 4; /* Keep x * 0. */
    v[12] = v[7];
    v[12].arguments[0] = 13;
    CHECK(gxp_simplify_values(v, &count, scratch, 12) == GXP_INSUFFICIENT_STORAGE);
    CHECK(gxp_simplify_values(v, &count, scratch, 13) == GXP_INVALID_ARGUMENT);
    CHECK(count == 13 && v[4].arguments[0] == 3);
    v[12].arguments[0] = 12;
    CHECK(gxp_simplify_values(v, &count, scratch, 13) == GXP_SUCCESS);
    CHECK(count == 7 && v[2].kind == GXP_VALUE_OUTPUT && v[2].arguments[0] == 1);
    CHECK(v[3].kind == GXP_VALUE_GAP && v[4].arguments[0] == 0);
    CHECK(v[5].opcode == GXP_OP_VMUL && v[5].arguments[0] == 2 && v[6].arguments[0] == 6);
    CHECK(gxp_simplify_values(v, &count, scratch, 13) == GXP_SUCCESS && count == 7);
    v[1].constant = 1;
    v[5].format = GXP_FMT_F16;
    CHECK(gxp_simplify_values(v, &count, scratch, 13) == GXP_SUCCESS && count == 7);
    v[5].kind = GXP_VALUE_ABS;
    v[5].argument_count = 1;
    v[5].format = GXP_FMT_F32;
    v[1].constant = -2;
    CHECK(gxp_simplify_values(v, &count, scratch, 13) == GXP_SUCCESS && count == 6);
    CHECK(v[4].kind == GXP_VALUE_CONSTANT && v[4].constant == 2 && v[5].arguments[0] == 5);
    count = 0;
    CHECK(gxp_simplify_values(NULL, &count, NULL, 0) == GXP_SUCCESS);
    return 0;
}

int main(void) {
    CHECK(test_mad() == 0);
    CHECK(test_common_values() == 0);
    CHECK(test_simplify() == 0);
    CHECK(!check_values());
    CHECK(!check_bindings());
    /* Deliberately unaligned input. */
    uint8_t storage[195] = {0};
    uint8_t *bytes = storage + 1;
    memcpy(bytes, "GXP", 3);
    bytes[4] = 1;
    bytes[5] = 5;
    bytes[8] = 194;
    bytes[0x24] = 1;
    bytes[0x28] = 0xb0 - 0x28;
    bytes[0x3c] = 1;
    bytes[0x40] = 0xa0 - 0x40;
    bytes[0xb0] = 16;
    bytes[0xb4] = 1;
    bytes[0xb5] = 4;
    bytes[0xb8] = 1;
    bytes[0xc0] = 'u';

    GxpProgram p;
    GxpParameter param;
    CHECK(gxp_parse(NULL, bytes, 194) == GXP_INVALID_ARGUMENT);
    CHECK(gxp_parse(&p, NULL, 194) == GXP_INVALID_ARGUMENT);
    CHECK(gxp_parse(&p, NULL, 0) == GXP_TRUNCATED_HEADER);
    bytes[5] = 4;
    bytes[0x40] = 0x98 - 0x40;
    CHECK(gxp_parse(&p, bytes, 0x97) == GXP_TRUNCATED_HEADER);
    CHECK(gxp_parse(&p, bytes, sizeof storage - 1) == GXP_SUCCESS && p.primary.data == bytes + 0x98);
    bytes[0x40]--;
    CHECK(gxp_parse(&p, bytes, sizeof storage - 1) == GXP_INVALID_PRIMARY);
    bytes[0x40]++;
    bytes[5] = 3;
    CHECK(gxp_parse(&p, bytes, sizeof storage - 1) == GXP_UNSUPPORTED_VERSION);
    bytes[5] = 5;
    CHECK(gxp_parse(&p, bytes, 0x98) == GXP_TRUNCATED_HEADER);
    CHECK(gxp_parse(&p, bytes, sizeof storage - 1) == GXP_INVALID_PRIMARY);
    bytes[0x40] = 0xa0 - 0x40;
    CHECK(gxp_parse(&p, bytes, 194) == GXP_SUCCESS);
    CHECK(p.bytes.data == bytes && p.primary.data == bytes + 0xa0);
    CHECK(p.parameter_count == 1 && p.secondary.size == 0);
    CHECK(gxp_get_parameter(NULL, 0, &param) == GXP_INVALID_ARGUMENT);
    CHECK(gxp_get_parameter(&p, 0, NULL) == GXP_INVALID_ARGUMENT);
    CHECK(gxp_get_parameter(&p, 0, &param) == GXP_SUCCESS);
    CHECK(param.category == GXP_CATEGORY_UNIFORM && param.components == 4);
    CHECK(strcmp(param.name, "u") == 0);
    CHECK(gxp_get_parameter(&p, 1, &param) == GXP_OUT_OF_RANGE && !param.name);
    for (unsigned field = 0x7c; field <= 0x8c; field += 16) {
        bytes[field - 4] = 1;
        bytes[field] = 0xa8 - field;
        CHECK(gxp_parse(&p, bytes, 194) == GXP_SUCCESS);
        bytes[field] = 0xa7 - field;
        CHECK(gxp_parse(&p, bytes, 194) == GXP_OVERLAPPING_SECTIONS && !p.bytes.data);
        bytes[field] = 0xbf - field;
        CHECK(gxp_parse(&p, bytes, 194) == GXP_INVALID_BINDINGS);
        bytes[field - 4] = 0;
    }
    bytes[0x40] = 0xb0 - 0x40;
    CHECK(gxp_parse(&p, bytes, 194) == GXP_OVERLAPPING_SECTIONS);
    bytes[0x40] = 0xa0 - 0x40;
    bytes[0x80] = 1;
    bytes[0x84] = 0xc0 - 0x84;
    bytes[8] = 196;
    uint8_t alias[196] = {0};
    memcpy(alias, bytes, 194);
    CHECK(gxp_parse(&p, alias, sizeof alias) == GXP_OVERLAPPING_SECTIONS);
    bytes[8] = 194;
    bytes[0x80] = 0;
    CHECK(gxp_parse(&p, bytes, 193) == GXP_INVALID_SIZE);
    CHECK(!p.bytes.data && !p.parameter_count);
    return 0;
}
