#include <gxp.h>
#include <string.h>

enum { COMMON_HEADER_SIZE = 0x98, PARAMETER_SIZE = 16 };

/* The interface may immediately follow the common tables in GXP 1.4.
 * Version 1.5 reserves another word at offset 0x98. */
static size_t header_size(const uint8_t *data) {
    return data[5] == 4 ? COMMON_HEADER_SIZE : COMMON_HEADER_SIZE + 4;
}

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
    if (start < header_size(bytes.data) || count > (bytes.size - start) / stride) return 0;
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
    const char *name = "";
    if (delta || (row[4] & 15) != GXP_CATEGORY_UNIFORM_BUFFER) {
        if (delta < (program->parameter_count - index) * PARAMETER_SIZE || delta >= remaining)
            return GXP_INVALID_NAME;
        name = (const char *)(row + delta);
        if (!*name) return GXP_INVALID_NAME;
    }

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

static uint16_t halfword(const uint8_t *p) {
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

typedef struct {
    GxpBytes containers, samplers, literals, buffers, texture_samplers, queries;
    const uint8_t *varyings, *descriptors;
    uint16_t count;
} BindingTables;

static int binding_tables(const GxpProgram *program, BindingTables *tables) {
    GxpBytes bytes = program->bytes;
    if (!section(bytes, 0x74, 8, &tables->literals) ||
        !section(bytes, 0x7c, 8, &tables->buffers) ||
        !section(bytes, 0x8c, 4, &tables->texture_samplers) ||
        !section(bytes, 0x94, 8, &tables->containers) ||
        !section(bytes, 0x84, 4, &tables->samplers)) return 0;
    if (bytes.data[5] == 5) {
        uint32_t offset = word(bytes.data + 0x98);
        if (offset) {
            if (offset < 4 || offset > bytes.size - 0x98 || bytes.size - 0x98 - offset < 32)
                return 0;
            tables->queries = (GxpBytes){bytes.data + 0x98 + offset, 32};
        }
    }
    uint32_t delta = word(bytes.data + 0x2c);
    if (!delta) return 1;
    if (delta > bytes.size - 0x2c) return 0;
    size_t start = 0x2c + (size_t)delta;
    int fragment = program->stage == GXP_STAGE_FRAGMENT;
    if (start < header_size(bytes.data) || bytes.size - start < (fragment ? 20u : 28u)) return 0;
    tables->varyings = bytes.data + start;
    if (!fragment) return 1;
    tables->count = halfword(tables->varyings + 12);
    if (!tables->count) return 1;
    size_t field = start + 16;
    delta = word(bytes.data + field);
    if (delta < 4 || delta > bytes.size - field) return 0;
    if (tables->count > (bytes.size - field - delta) / 16) return 0;
    tables->descriptors = bytes.data + field + delta;
    return 1;
}

/* All nonempty views are bounded slices of the same program. */
static int overlaps(GxpBytes a, GxpBytes b) {
    return a.size && b.size && a.data < b.data + b.size && b.data < a.data + a.size;
}

GxpResult gxp_parse(GxpProgram *out, const void *data, size_t size) {
    if (!out) return GXP_INVALID_ARGUMENT;
    *out = (GxpProgram){0};
    if (!data && size) return GXP_INVALID_ARGUMENT;
    if (size < COMMON_HEADER_SIZE) return GXP_TRUNCATED_HEADER;
    const uint8_t *input = data;
    if (memcmp(input, "GXP\0", 4)) return GXP_INVALID_SIGNATURE;
    if (input[4] != 1 || (input[5] != 4 && input[5] != 5)) return GXP_UNSUPPORTED_VERSION;
    if (size < header_size(input)) return GXP_TRUNCATED_HEADER;

    GxpProgram next = {0};
    next.bytes.data = input;
    next.bytes.size = word(input + 8);
    if (next.bytes.size < header_size(input) || next.bytes.size > size) return GXP_INVALID_SIZE;
    next.stage = input[0x14] & 1 ? GXP_STAGE_FRAGMENT : GXP_STAGE_VERTEX;
    BindingTables tables = {0};
    if (!binding_tables(&next, &tables)) return GXP_INVALID_BINDINGS;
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

    const GxpBytes ranges[] = {
        table, next.primary, next.secondary, tables.literals, tables.buffers,
        tables.samplers, tables.texture_samplers, tables.containers, tables.queries,
        {tables.varyings, !tables.varyings ? 0u : next.stage == GXP_STAGE_FRAGMENT ? 20u : 28u},
        {tables.descriptors, (size_t)tables.count * 16}
    };
    const size_t n = sizeof ranges / sizeof ranges[0];
    for (size_t i = 0; i < n; ++i)
        for (size_t j = 0; j < i; ++j)
            if (overlaps(ranges[i], ranges[j])) return GXP_OVERLAPPING_SECTIONS;

    /* Position after the last NUL that precedes each range, and precedes the end of the file. */
    size_t after[sizeof ranges / sizeof ranges[0]], end = next.bytes.size;
    while (end && input[end - 1]) --end;
    for (size_t j = 0; j < n; ++j) {
        after[j] = ranges[j].size ? (size_t)(ranges[j].data - input) : 0;
        while (after[j] && input[after[j] - 1]) --after[j];
    }
    for (size_t i = 0; i < next.parameter_count; ++i) {
        GxpParameter param;
        GxpResult result = gxp_get_parameter(&next, i, &param);
        if (result != GXP_SUCCESS) return result;
        /* Names may share strings, but must not point into code or tables. */
        if (!*param.name) continue;
        size_t at = (size_t)((const uint8_t *)param.name - input);
        if (at >= end) return GXP_INVALID_NAME;
        for (size_t j = 0; j < n; ++j)
            if (ranges[j].size && at >= after[j] && param.name < (const char *)ranges[j].data + ranges[j].size)
                return GXP_OVERLAPPING_SECTIONS;
    }
    *out = next;
    return GXP_SUCCESS;
}

/* Array elements use at least one word, with floating vectors aligned to
 * pairs of words. Leave packed C10 and aggregate lengths unresolved. */
static uint32_t parameter_words(const GxpParameter *p) {
    static const uint8_t sizes[] = {4, 2, 0, 4, 4, 2, 2, 1, 1};
    if (p->type >= sizeof sizes || !p->components || p->components > 4) return 0;
    uint32_t stride = (sizes[p->type] * p->components + 3u) / 4;
    if (p->array_size > 1 && p->type <= 1 && p->components > 1)
        stride = (stride + 1u) & ~1u;
    if (!stride || p->array_size > UINT32_MAX / stride) return 0;
    return stride * p->array_size;
}

static void map_container(GxpBinding *b, const uint8_t *row, uint32_t offset, uint32_t words) {
    if (!row) return;
    uint32_t size = halfword(row + 6);
    if (offset >= size || !words) return;
    b->bank = GXP_BANK_SECONDARY;
    b->first = halfword(row + 4) + offset;
    b->words = words < size - offset ? words : size - offset;
}

static void vertex_outputs(const uint8_t *v, GxpBindingVisitor visit, void *ctx) {
    uint32_t flags = word(v + 16), coords = word(v + 20), packed = word(v + 24);
    uint32_t base = 0;
    int known = 1;
    /* Position, two colors, fog, ten texture coordinates, point size, clip planes. */
    for (unsigned i = 0; i < 23; ++i) {
        GxpBinding b = {0};
        b.kind = GXP_BIND_OUTPUT;
        if (!i) {
            b.varying = GXP_VARYING_POSITION;
            b.components = 4;
        } else if (i <= 2) {
            if (!(flags & (i == 1 ? 0x800 : 0x400))) continue;
            b.varying = GXP_VARYING_COLOR;
            b.varying_index = (uint16_t)(i - 1);
            b.components = 4;
        } else if (i == 3) {
            if (!(flags & 0x200)) continue;
            b.varying = GXP_VARYING_FOG;
            b.components = 2;
        } else if (i < 14) {
            unsigned index = i - 4, mask = (coords >> (3 * index)) & 7;
            if (!mask) continue;
            b.varying = GXP_VARYING_TEXCOORD;
            b.varying_index = (uint16_t)index;
            b.components = (uint8_t)(2 * (mask & 1) + ((mask >> 1) & 1) + (mask >> 2));
            if (packed & (1u << index)) known = 0;
        } else if (i == 14) {
            if (!(flags & 0x100)) continue;
            b.varying = GXP_VARYING_POINT_SIZE;
            b.components = 1;
        } else {
            if (!(flags & (1u << (i - 15)))) continue;
            b.varying = GXP_VARYING_CLIP;
            b.varying_index = (uint16_t)(i - 15);
            b.components = 1;
            known = 0;
        }
        if (known) {
            b.bank = GXP_BANK_OUTPUT;
            b.first = base;
            b.words = b.components;
            base += b.words;
        }
        visit(&b, ctx);
    }
}

static void fragment_interface(const BindingTables *t, int native, GxpBindingVisitor visit, void *ctx) {
    uint32_t pa = 0;
    for (unsigned i = 0; i < t->count; ++i) {
        const uint8_t *row = t->descriptors + 16u * i;
        uint32_t info = word(row), size = word(row + 8);
        unsigned id = (info >> 12) & 15;
        if (id != 15 || (info & 0x40000000)) {
            GxpBinding b = {0};
            b.kind = GXP_BIND_INPUT;
            b.bank = GXP_BANK_PRIMARY;
            b.first = pa;
            b.words = ((size >> 4) & 3) + 1;
            b.components = (uint8_t)(((info >> 22) & 3) + 1);
            uint32_t fmt = info & 0x30100000u;
            int color = id == 10 || id == 11;
            b.type = fmt == 0x20000000 ? 1 : fmt == 0x10000000 ? 2 :
                ((fmt == 0x100000 && color) || (!fmt && !color)) ? 0 : UINT8_MAX;
            if (info & 0x40000000) b.varying = GXP_VARYING_POINT_COORD;
            else if (id < 10) {
                b.varying = GXP_VARYING_TEXCOORD;
                b.varying_index = (uint16_t)id;
            } else if (id < 12) {
                b.varying = GXP_VARYING_COLOR;
                b.varying_index = (uint16_t)(id - 10);
            } else if (id == 12) b.varying = GXP_VARYING_FOG;
            else if (id == 13) b.varying = GXP_VARYING_POSITION;
            pa += b.words;
            visit(&b, ctx);
        }
        unsigned coord = info & 0x40f;
        if (coord != 15) {
            GxpBinding b = {0};
            b.kind = GXP_BIND_TEXTURE_QUERY;
            b.resource = word(row + 4);
            b.bank = GXP_BANK_PRIMARY;
            b.first = pa;
            b.words = ((size >> 6) & 3) + 1;
            unsigned fmt = (word(row + 12) >> 4) & 3;
            b.type = fmt == 3 ? 0 : fmt == 2 ? 1 : UINT8_MAX;
            b.components = 4;
            if (coord == 0x400) b.varying = GXP_VARYING_POINT_COORD;
            else if (coord < 10) {
                b.varying = GXP_VARYING_TEXCOORD;
                b.varying_index = (uint16_t)coord;
            }
            pa += b.words;
            visit(&b, ctx);
        }
    }
    GxpBinding color = {0};
    color.kind = GXP_BIND_OUTPUT;
    color.varying = GXP_VARYING_COLOR;
    color.components = t->varyings[11];
    color.type = t->varyings[10];
    color.bank = native ? GXP_BANK_OUTPUT : GXP_BANK_PRIMARY;
    if (!native && t->varyings[10] == 1) color.first = t->varyings[8];
    GxpParameter shape = {0};
    shape.type = t->varyings[10];
    shape.components = color.components;
    shape.array_size = 1;
    color.words = parameter_words(&shape);
    if (color.components) visit(&color, ctx);
}

GxpResult gxp_visit_bindings(const GxpProgram *program, GxpBindingVisitor visit, void *context) {
    if (!program || !visit || !program->bytes.data || program->bytes.size < COMMON_HEADER_SIZE ||
        program->bytes.size < header_size(program->bytes.data))
        return GXP_INVALID_ARGUMENT;
    BindingTables t = {0};
    if (!binding_tables(program, &t)) return GXP_INVALID_BINDINGS;
    const uint8_t *containers[20] = {0};
    for (size_t i = 0; i < t.containers.size; i += 8) {
        const uint8_t *row = t.containers.data + i;
        unsigned id = halfword(row);
        if (id < 20) containers[id] = row;
    }
    const uint8_t *header = program->bytes.data;
    for (uint32_t i = 0; i < program->parameter_count; ++i) {
        GxpBinding b = {0};
        b.kind = GXP_BIND_PARAMETER;
        GxpParameter *p = &b.parameter;
        GxpResult result = gxp_get_parameter(program, i, p);
        if (result != GXP_SUCCESS) return result;
        b.resource = p->resource_index;
        b.type = p->type;
        b.components = p->components;
        if (p->category == GXP_CATEGORY_ATTRIBUTE) {
            b.bank = GXP_BANK_PRIMARY;
            b.first = b.resource;
            b.words = parameter_words(p);
        } else if (p->category == GXP_CATEGORY_UNIFORM || p->category == GXP_CATEGORY_UNIFORM_BUFFER) {
            int buffer = p->category == GXP_CATEGORY_UNIFORM_BUFFER;
            uint32_t id = buffer ? b.resource : p->container;
            if (id < 16) b.access = (uint8_t)((word(header + 0x18) >> (2 * id)) & 3);
            if (id < 20) map_container(&b, containers[id], buffer ? 0 : b.resource,
                                        buffer ? UINT32_MAX : parameter_words(p));
        } else if (p->category == GXP_CATEGORY_SAMPLER) {
            b.cube = (p->semantic_index >> 4) & 1;
            if (b.resource < 16)
                b.access = (header[0x1c + b.resource / 2] >> (4 * (b.resource % 2))) & 15;
        }
        visit(&b, context);
    }
    for (size_t i = 0; i < t.samplers.size; i += 4) {
        const uint8_t *row = t.samplers.data + i;
        GxpBinding b = {0};
        b.kind = GXP_BIND_SAMPLER_WORD;
        b.type = UINT8_MAX;
        b.resource = halfword(row) / 4;
        b.layout_word = halfword(row) % 4;
        map_container(&b, containers[19], halfword(row + 2), 1);
        visit(&b, context);
    }
    for (size_t i = 0; i < t.literals.size; i += 8) {
        const uint8_t *row = t.literals.data + i;
        GxpBinding b = {0};
        b.kind = GXP_BIND_LITERAL;
        b.components = 1;
        b.resource = word(row);
        b.literal_bits = word(row + 4);
        map_container(&b, containers[16] ? containers[16] : containers[19], b.resource, 1);
        visit(&b, context);
    }
    if (t.varyings) {
        if (program->stage == GXP_STAGE_VERTEX) vertex_outputs(t.varyings, visit, context);
        else fragment_interface(&t, header[0x14] & 0x40, visit, context);
    }
    return GXP_SUCCESS;
}

const char *gxp_result_string(GxpResult result) {
    switch (result) {
    case GXP_SUCCESS: return "success";
    case GXP_INVALID_ARGUMENT: return "invalid argument";
    case GXP_TRUNCATED_HEADER: return "truncated GXP header";
    case GXP_INVALID_SIGNATURE: return "invalid GXP signature";
    case GXP_UNSUPPORTED_VERSION: return "unsupported GXP version (expected 1.4 or 1.5)";
    case GXP_INVALID_SIZE: return "invalid size";
    case GXP_INVALID_TABLE: return "invalid parameter table";
    case GXP_INVALID_PRIMARY: return "invalid primary program";
    case GXP_INVALID_SECONDARY: return "invalid secondary program";
    case GXP_INVALID_SECONDARY_END: return "inconsistent secondary program end";
    case GXP_INVALID_NAME: return "invalid parameter name";
    case GXP_OUT_OF_RANGE: return "index out of range";
    case GXP_INVALID_BINDINGS: return "invalid binding table or varying range";
    case GXP_UNSUPPORTED_SOURCE: return "invalid or unsupported embedded Cg source";
    case GXP_OVERLAPPING_SECTIONS: return "overlapping GXP sections";
    case GXP_INSUFFICIENT_STORAGE: return "output or scratch storage is too small";
    case GXP_INSUFFICIENT_MEMORY: return "compiler workspace is too small";
    default: return "unknown GXP error";
    }
}
