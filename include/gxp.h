#ifndef GXPUTILS_GXP_H
#define GXPUTILS_GXP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    GXP_SUCCESS = 0,
    GXP_INVALID_ARGUMENT,
    GXP_TRUNCATED_HEADER,
    GXP_INVALID_SIGNATURE,
    GXP_UNSUPPORTED_VERSION,
    GXP_INVALID_SIZE,
    GXP_INVALID_TABLE,
    GXP_INVALID_PRIMARY,
    GXP_INVALID_SECONDARY,
    GXP_INVALID_SECONDARY_END,
    GXP_INVALID_NAME,
    GXP_OUT_OF_RANGE
} GxpResult;

typedef enum { GXP_STAGE_VERTEX, GXP_STAGE_FRAGMENT } GxpStage;
typedef enum {
    GXP_CATEGORY_ATTRIBUTE = 0,
    GXP_CATEGORY_UNIFORM = 1,
    GXP_CATEGORY_SAMPLER = 2,
    GXP_CATEGORY_UNIFORM_BUFFER = 4
} GxpCategory;

typedef struct {
    const uint8_t *data;
    size_t size;
} GxpBytes;

/* Read-only views. Keep the original input alive and unchanged during use.
 * Instruction streams use byte lengths and may be unaligned. */
typedef struct {
    GxpBytes bytes;
    GxpBytes primary;
    GxpBytes secondary;
    GxpStage stage;
    uint32_t parameter_count;
    size_t parameter_offset;
} GxpProgram;

typedef struct {
    const char *name; /* Borrowed, NUL-terminated. */
    uint8_t category; /* GxpCategory or an unrecognized raw value. */
    uint8_t type, components, container, semantic, semantic_index;
    uint32_t array_size, resource_index;
} GxpParameter;

/* Output objects are cleared on failure. No allocation or cleanup is needed. */
GxpResult gxp_parse(GxpProgram *out, const void *data, size_t size);
/* Pass a program returned by a successful gxp_parse call. */
GxpResult gxp_get_parameter(const GxpProgram *program, size_t index, GxpParameter *out);
const char *gxp_result_string(GxpResult result);

typedef enum { GXP_USSE_UNKNOWN, GXP_USSE_PARTIAL, GXP_USSE_DECODED } GxpDecodeStatus;
typedef enum { GXP_PRIMARY, GXP_SECONDARY } GxpStream;

typedef struct {
    uint64_t word;
    GxpDecodeStatus status;
    const char *predicate; /* Static string, empty for unconditional instructions. */
    const char *mnemonic;
    char operands[192];
} GxpInstruction;

/* Decode one little-endian word by instruction index, retaining unknown words.
 * The result does not borrow storage from the input. */
GxpResult gxp_disasm(GxpBytes code, GxpStream stream, size_t index, GxpInstruction *out);

/* VDUAL source slots are distinct from the internal register numbers they
 * select. Read both operations' sources before applying either write. */
typedef enum {
    GXP_DUAL_GPI0, GXP_DUAL_GPI1, GXP_DUAL_GPI2, GXP_DUAL_UNIFIED
} GxpDualSlot;

typedef struct {
    GxpDualSlot slot;
    char reg[16], swizzle[5];
    uint8_t negate, absolute;
} GxpDualSource;

typedef struct {
    const char *mnemonic; /* Static string. */
    char dst[16];
    uint8_t write_mask, source_count;
    GxpDualSource sources[3];
} GxpDualOperation;

typedef struct {
    uint8_t half_precision, vector_width;
    GxpDualOperation operations[2]; /* Primary, secondary. */
} GxpDual;

/* Decode the raw word from GxpInstruction. Returns zero and clears out for
 * non-dual, reserved or unresolved encodings and invalid arguments. */
int gxp_decode_dual(uint64_t word, GxpStream stream, GxpDual *out);

/* Zero-initialize once per stream and feed instructions in linear order.
 * Returns the number of valid iteration rows (zero for non-repeating words).
 * Columns are raw slot offsets for dst, src0, src1 and src2 before bank scaling. */
typedef struct {
    uint64_t control;
    int16_t offsets[16][4];
    uint8_t invalidated;
} GxpRepeatState;
unsigned gxp_update_repeats(GxpRepeatState *state, const GxpInstruction *instruction);

/* Register annotations for a repeated instruction after gxp_update_repeats.
 * Empty slots are unused or immediate. '?' means unresolved. Returns the
 * iteration count, or zero for unsupported or non-repeating instructions. */
typedef struct {
    char dst[16], src0[16], src1[16], src2[16];
    const char *mask; /* Static destination mask, empty for scalar operations. */
} GxpRepeatRow;
unsigned gxp_repeat_registers(const GxpRepeatState *state, const GxpInstruction *instruction,
                              GxpStream stream, GxpRepeatRow rows[16]);

#ifdef __cplusplus
}
#endif
#endif
