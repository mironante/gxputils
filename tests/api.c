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

int main(void) {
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
    CHECK(gxp_parse(&p, bytes, 194) == GXP_SUCCESS);
    CHECK(p.bytes.data == bytes && p.primary.data == bytes + 0xa0);
    CHECK(p.parameter_count == 1 && p.secondary.size == 0);
    CHECK(gxp_get_parameter(NULL, 0, &param) == GXP_INVALID_ARGUMENT);
    CHECK(gxp_get_parameter(&p, 0, NULL) == GXP_INVALID_ARGUMENT);
    CHECK(gxp_get_parameter(&p, 0, &param) == GXP_SUCCESS);
    CHECK(param.category == GXP_CATEGORY_UNIFORM && param.components == 4);
    CHECK(strcmp(param.name, "u") == 0);
    CHECK(gxp_get_parameter(&p, 1, &param) == GXP_OUT_OF_RANGE && !param.name);
    CHECK(gxp_parse(&p, bytes, 193) == GXP_INVALID_SIZE);
    CHECK(!p.bytes.data && !p.parameter_count);
    return 0;
}
