#include <gxp.h>
#include <string.h>

enum { HEADER_SIZE = 0x9c, PARAMETER_SIZE = 16 };

static uint32_t word(const uint8_t *p) {
    return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Each offset is relative to its own field. Bound arithmetic before adding
 * or multiplying so the same checks work on 32-bit ARM. */
static int section(GxpBytes bytes, size_t field, size_t stride, GxpBytes *out) {
    uint32_t count = word(bytes.data + field - 4);
    uint32_t delta = word(bytes.data + field);
    if (!count) return 1;
    if (delta > bytes.size - field) return 0;
    size_t start = field + delta;
    if (start < HEADER_SIZE || count > (bytes.size - start) / stride) return 0;
    out->data = bytes.data + start;
    out->size = count * stride;
    return 1;
}

GxpResult gxp_get_parameter(const GxpProgram *program, size_t index, GxpParameter *out) {
    if (!out) return GXP_INVALID_ARGUMENT;
    *out = (GxpParameter){0};
    if (!program) return GXP_INVALID_ARGUMENT;
    if (index >= program->parameter_count) return GXP_OUT_OF_RANGE;

    size_t offset = program->parameter_offset + index * PARAMETER_SIZE;
    const uint8_t *row = program->bytes.data + offset;
    size_t delta = word(row);
    size_t remaining = program->bytes.size - offset;
    if (delta < (program->parameter_count - index) * PARAMETER_SIZE || delta >= remaining)
        return GXP_INVALID_NAME;
    const char *name = (const char *)(row + delta);
    if (!*name || !memchr(name, 0, remaining - delta)) return GXP_INVALID_NAME;

    out->name = name;
    out->category = row[4] & 15;
    out->type = row[4] >> 4;
    out->components = row[5] & 15;
    out->container = row[5] >> 4;
    out->semantic = row[6];
    out->semantic_index = row[7];
    out->array_size = word(row + 8);
    out->resource_index = word(row + 12);
    return GXP_SUCCESS;
}

GxpResult gxp_parse(GxpProgram *out, const void *data, size_t size) {
    if (!out) return GXP_INVALID_ARGUMENT;
    *out = (GxpProgram){0};
    if (!data && size) return GXP_INVALID_ARGUMENT;
    if (size < HEADER_SIZE) return GXP_TRUNCATED_HEADER;
    const uint8_t *input = data;
    if (memcmp(input, "GXP\0", 4)) return GXP_INVALID_SIGNATURE;
    if (input[4] != 1 || input[5] != 5) return GXP_UNSUPPORTED_VERSION;

    GxpProgram next = {0};
    next.bytes.data = input;
    next.bytes.size = word(input + 8);
    if (next.bytes.size < HEADER_SIZE || next.bytes.size > size) return GXP_INVALID_SIZE;
    next.stage = input[0x14] & 1 ? GXP_STAGE_FRAGMENT : GXP_STAGE_VERTEX;
    GxpBytes table = {0};
    if (!section(next.bytes, 0x28, PARAMETER_SIZE, &table)) return GXP_INVALID_TABLE;
    next.parameter_count = (uint32_t)(table.size / PARAMETER_SIZE);
    if (next.parameter_count) next.parameter_offset = 0x28u + word(input + 0x28);
    if (!section(next.bytes, 0x40, 8, &next.primary) || !next.primary.size)
        return GXP_INVALID_PRIMARY;
    if (!section(next.bytes, 0x48, 8, &next.secondary)) return GXP_INVALID_SECONDARY;
    if (next.secondary.size &&
        0x4cULL + word(input + 0x4c) != 0x48ULL + word(input + 0x48) + next.secondary.size)
        return GXP_INVALID_SECONDARY_END;

    for (size_t i = 0; i < next.parameter_count; ++i) {
        GxpParameter param;
        GxpResult result = gxp_get_parameter(&next, i, &param);
        if (result != GXP_SUCCESS) return result;
    }
    *out = next;
    return GXP_SUCCESS;
}

const char *gxp_result_string(GxpResult result) {
    switch (result) {
    case GXP_SUCCESS: return "success";
    case GXP_INVALID_ARGUMENT: return "invalid argument";
    case GXP_TRUNCATED_HEADER: return "truncated GXP header";
    case GXP_INVALID_SIGNATURE: return "invalid GXP signature";
    case GXP_UNSUPPORTED_VERSION: return "unsupported GXP version (expected 1.5)";
    case GXP_INVALID_SIZE: return "invalid declared GXP size";
    case GXP_INVALID_TABLE: return "invalid parameter table";
    case GXP_INVALID_PRIMARY: return "invalid primary program";
    case GXP_INVALID_SECONDARY: return "invalid secondary program";
    case GXP_INVALID_SECONDARY_END: return "inconsistent secondary program end";
    case GXP_INVALID_NAME: return "invalid parameter name";
    case GXP_OUT_OF_RANGE: return "parameter index out of range";
    default: return "unknown GXP error";
    }
}
