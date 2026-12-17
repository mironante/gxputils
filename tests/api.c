#include <gxp.h>
#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%d: %s\n", __LINE__, #expr); return 1; } } while (0)

int main(void) {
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
