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
    GXP_OUT_OF_RANGE,
    GXP_INVALID_BINDINGS,
    GXP_INSUFFICIENT_STORAGE,
    GXP_OVERLAPPING_SECTIONS,
    GXP_UNSUPPORTED_SOURCE,
    GXP_INSUFFICIENT_MEMORY
} GxpResult;

typedef enum { GXP_STAGE_VERTEX, GXP_STAGE_FRAGMENT } GxpStage;

/* Compile the embedded Cg subset described in docs/COMPILER.md. No allocation.
 * Large fragment shaders use about 112 KiB of stack. Reserve at least 128 KiB.
 * Source is length-delimited and borrowed only during this call. Use distinct
 * source and output storage. On success or insufficient storage, *size receives
 * the required padded byte count. Pass NULL and zero to query capacity.
 * Optional error_offset receives a byte position for unsupported source. */
GxpResult gxp_compile_cg(GxpStage stage, const char *source, size_t length,
                         void *output, size_t capacity, size_t *size, size_t *error_offset);
/* As gxp_compile_cg, with GXP 1.5 SDK 3.5 -O3 header metadata.
 * source_name is the exact nonempty, NUL-terminated input argument,
 * borrowed for this call. No path lookup or normalization is performed.
 * Use the original source bytes, including line endings. */
GxpResult gxp_compile_cg_named(GxpStage stage, const char *source, size_t length,
                               const char *source_name, void *output, size_t capacity,
                               size_t *size, size_t *error_offset);
/* General Cg sources with the instruction selection, schedule and header of
 * SDK 3.5 -O3. Sources, names and output follow gxp_compile_cg_named.
 * All intermediate data lies in memory, which needs no initialization and
 * may be reused after the call. Small shaders take below 1 MiB, larger ones
 * several. GXP_INSUFFICIENT_MEMORY asks for more. Optional message receives a
 * static text that explains GXP_UNSUPPORTED_SOURCE, or NULL, and error_offset
 * SIZE_MAX when no single place in the source is to blame. */
GxpResult gxp_compile_cg_sdk(GxpStage stage, const char *source, size_t length,
                             const char *source_name, void *memory, size_t memory_size,
                             void *output, size_t capacity, size_t *size,
                             size_t *error_offset, const char **message);
/* GLSL 450 subset described in docs/COMPILER.md, with the same buffer contract as gxp_compile_cg. */
GxpResult gxp_compile_glsl(GxpStage stage, const char *source, size_t length,
                           void *output, size_t capacity, size_t *size, size_t *error_offset);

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
    const char *name; /* Borrowed, NUL-terminated. Empty for the records of uniform buffers. */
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

typedef enum {
    GXP_OP_UNKNOWN, GXP_OP_VMAD2, GXP_OP_VMUL, GXP_OP_VADD, GXP_OP_VFRC,
    GXP_OP_VDSX, GXP_OP_VDSY, GXP_OP_VMIN, GXP_OP_VMAX, GXP_OP_VDP,
    GXP_OP_VMAD3, GXP_OP_VMAD4, GXP_OP_VDP3, GXP_OP_VDP4, GXP_OP_VMAD,
    GXP_OP_VSSQ, GXP_OP_VMOV, GXP_OP_FRSQ, GXP_OP_FRCP, GXP_OP_FMAD,
    GXP_OP_FADD, GXP_OP_FMUL, GXP_OP_FSUBFLR, GXP_OP_FEXP, GXP_OP_FLOG,
    GXP_OP_VRCP, GXP_OP_VRSQ, GXP_OP_VLOG, GXP_OP_VEXP, GXP_OP_VMOVC,
    GXP_OP_VMOVCU8, GXP_OP_VPCK, GXP_OP_VTST, GXP_OP_VTSTMSK, GXP_OP_AND,
    GXP_OP_OR, GXP_OP_XOR, GXP_OP_SHL, GXP_OP_ROL, GXP_OP_SHR,
    GXP_OP_ASR, GXP_OP_RLP, GXP_OP_SOP2, GXP_OP_SOP3, GXP_OP_SOP2M,
    GXP_OP_I8MAD, GXP_OP_I16MAD, GXP_OP_I32MAD, GXP_OP_I8MAD2, GXP_OP_I32MAD2,
    GXP_OP_SMP, GXP_OP_LDA, GXP_OP_LDL, GXP_OP_LDT, GXP_OP_LD,
    GXP_OP_STA, GXP_OP_STL, GXP_OP_STT, GXP_OP_ST, GXP_OP_PHAS,
    GXP_OP_EMIT, GXP_OP_LIMM, GXP_OP_SMLSI, GXP_OP_SMBO, GXP_OP_KILL,
    GXP_OP_DEPTHF, GXP_OP_PCOEFF, GXP_OP_PTOFF, GXP_OP_NOP, GXP_OP_RET,
    GXP_OP_BR, GXP_OP_BA, GXP_OP_SMP_SPEC, GXP_OP_WDF
} GxpOpcode;

typedef enum {
    GXP_BANK_NONE, GXP_BANK_TEMP, GXP_BANK_OUTPUT, GXP_BANK_PRIMARY, GXP_BANK_SECONDARY,
    GXP_BANK_INDEXED1, GXP_BANK_INDEXED2, GXP_BANK_INDEX, GXP_BANK_INTERNAL,
    GXP_BANK_CONSTANT, GXP_BANK_GLOBAL, GXP_BANK_IMMEDIATE, GXP_BANK_PREDICATE
} GxpBank;

typedef enum {
    GXP_BIND_PARAMETER, GXP_BIND_INPUT, GXP_BIND_OUTPUT,
    GXP_BIND_TEXTURE_QUERY, GXP_BIND_SAMPLER_WORD, GXP_BIND_LITERAL
} GxpBindingKind;

typedef enum {
    GXP_VARYING_UNKNOWN, GXP_VARYING_POSITION, GXP_VARYING_COLOR, GXP_VARYING_FOG,
    GXP_VARYING_TEXCOORD, GXP_VARYING_POINT_SIZE, GXP_VARYING_POINT_COORD, GXP_VARYING_CLIP
} GxpVarying;

typedef struct {
    GxpBindingKind kind;
    GxpParameter parameter; /* Only for GXP_BIND_PARAMETER. Name borrows program bytes. */
    GxpBank bank; /* NONE when no register address is known. */
    uint32_t first, words; /* Register base and mapped 32-bit words. */
    GxpVarying varying;
    uint16_t varying_index;
    uint32_t resource; /* Parameter index in its resource space, or texture unit. */
    uint8_t layout_word, cube, components;
    uint8_t access; /* Buffer flags or texture unit flags, zero when unavailable. */
    uint8_t type; /* GXM storage type, 0 for float, 1 for half, 255 if unknown. */
    uint32_t literal_bits; /* Raw binary32 payload for GXP_BIND_LITERAL. */
} GxpBinding;

/* Enumerate named parameters, sampler words and stage interfaces in a parsed
 * program. Each record is valid only during the callback. Copy it to retain it. */
typedef void (*GxpBindingVisitor)(const GxpBinding *binding, void *context);
GxpResult gxp_visit_bindings(const GxpProgram *program, GxpBindingVisitor visit, void *context);

typedef enum {
    GXP_FMT_NONE, GXP_FMT_F32, GXP_FMT_F16, GXP_FMT_C10, GXP_FMT_U8, GXP_FMT_S8,
    GXP_FMT_O8, GXP_FMT_U16, GXP_FMT_S16, GXP_FMT_U32, GXP_FMT_S32
} GxpFormat;

typedef enum {
    GXP_VALUE_INPUT, GXP_VALUE_CONSTANT, GXP_VALUE_NEGATE, GXP_VALUE_ABS,
    GXP_VALUE_OPERATION, GXP_VALUE_OUTPUT, GXP_VALUE_GAP
} GxpValueKind;

/* Scalar expression graph in definition order. IDs are one-based array
 * positions. ID zero denotes an unresolved value. Binding indices use
 * gxp_visit_bindings order. Instruction indices are local to stream. */
typedef struct {
    GxpValueKind kind;
    GxpFormat format;
    GxpOpcode opcode;
    GxpStream stream;
    uint32_t instruction, binding, element;
    uint8_t component, argument_count;
    uint32_t arguments[8]; /* Dot products store the two vectors consecutively. */
    float constant;
} GxpValue;

/* Pass NULL and capacity zero to query the required number of records.
 * Supply a parsed program and separate output storage. No borrowed pointers
 * are retained in the graph. Vertex color outputs omit unwritten trailing
 * lanes after a proven contiguous prefix. Bindings retain physical widths.
 * Check for gaps and zero IDs before lowering. */
GxpResult gxp_reconstruct(const GxpProgram *program, GxpValue *values, size_t capacity,
                         size_t *count);

/* Simplify a reconstructed graph in place for symbolic display. Supply one
 * disjoint scratch word per record. On success *count is the compacted size
 * and IDs refer to the new order. Output and gap records are preserved. */
GxpResult gxp_simplify_values(GxpValue *values, size_t *count, uint32_t *scratch,
                             size_t capacity);

typedef enum {
    GXP_PRED_ALWAYS, GXP_PRED_P0, GXP_PRED_P1, GXP_PRED_P2, GXP_PRED_P3,
    GXP_PRED_NOT_P0, GXP_PRED_NOT_P1, GXP_PRED_PN, GXP_PRED_NOT_P2
} GxpPredicate;

typedef struct {
    GxpBank bank;
    uint32_t value; /* Register number or immediate bits. */
    GxpFormat format;
    char swizzle[5]; /* xyzw, 0, 1, 2, h (half), ? (unknown), empty if absent. */
    uint8_t negate, absolute, invert, rotate;
} GxpOperand;

/* Read one component of a hardware constant (bank CONSTANT) or raw literal
 * bits (bank IMMEDIATE) in the operand's F32 or F16 format, ignoring swizzle
 * and modifiers. Returns zero for unlisted slots and leaves *value unchanged. */
int gxp_constant(const GxpOperand *operand, unsigned component, float *value);

typedef enum {
    GXP_COMPARE_NONE, GXP_COMPARE_EQ, GXP_COMPARE_NE, GXP_COMPARE_LT, GXP_COMPARE_LE
} GxpComparison;

/* Opcode-specific fields. Select the member using GxpOperation.opcode.
 * Selector values use their original encoding. */
typedef union {
    struct { uint8_t group, alu, channel, mask_type, sign, zero, combine_and, write_back; } test;
    struct { uint8_t dimension, mode, lod, mask, drc, minpack; } sample;
    struct { uint8_t save_link, any, all, monitor, exception, pwait; } branch;
    struct { uint8_t swizzled[4], value[4]; } smlsi; /* dst, src0, src1, src2 */
    struct { uint16_t base[4]; } smbo;
    struct { uint8_t clip_enabled, clip_plane; } dot;
    struct { uint8_t mode, moe, range, decrement, drc; } memory;
    struct { uint8_t immediate, temps, wait, mode, rate, no_schedule; } phase;
    struct { uint16_t sideband; uint8_t target, task, increment, free_partition, no_schedule; } emit;
    struct { uint8_t color_select, alpha_select, color_complement, alpha_complement; } mad8;
    struct { uint8_t feedback, two_sided; } depth;
} GxpOperationDetails;

typedef struct {
    GxpOpcode opcode;
    GxpOperationDetails details;
    GxpComparison comparison; /* Conditional moves compare source zero against zero. */
    GxpOperand predicate_destination;
    GxpOperand destination, sources[3]; /* In assembly order. */
    uint8_t source_count, write_mask; /* Bit zero selects x. Zero if absent or disabled. */
    uint8_t repeat_count, repeat_mode; /* Additional iterations and vector mode. */
    uint8_t saturate, scale, end;
    uint8_t transfer_count, transfer_bits; /* LD/ST element count and width. */
    int32_t branch_target; /* Signed relative BR offset or absolute BA address. */
} GxpOperation;

typedef struct {
    uint64_t word;
    GxpDecodeStatus status;
    const char *predicate; /* Static string, empty for unconditional instructions. */
    const char *mnemonic;
    /* "slot=register" items. A register is a bank prefix and number, for example pa4.
     * idx1: and idx2: add the first or second index register to the number, index is
     * the index register itself, p a predicate, # an immediate and i an internal register. */
    char operands[192];
    GxpPredicate condition;
    uint8_t operation_count; /* Zero for unknown or unresolved dual layouts. */
    GxpOperation operations[2]; /* VDUAL reads both operations before writing. */
} GxpInstruction;

/* Decode one little-endian word by instruction index, retaining unknown words.
 * The result does not borrow storage from the input. */
GxpResult gxp_disasm(GxpBytes code, GxpStream stream, size_t index, GxpInstruction *out);

/* As gxp_disasm, with the operands text left empty. This is several times
 * faster and suits analyses that only read the typed fields. */
GxpResult gxp_decode(GxpBytes code, GxpStream stream, size_t index, GxpInstruction *out);

typedef enum {
    GXP_FLOW_NEXT, GXP_FLOW_BRANCH, GXP_FLOW_CALL, GXP_FLOW_RETURN,
    GXP_FLOW_KILL, GXP_FLOW_END, GXP_FLOW_UNKNOWN
} GxpFlowExit;

typedef struct {
    uint32_t first, last; /* Inclusive instruction indices within this stream. */
    uint32_t target; /* Branch/call block index, UINT32_MAX if absent or invalid. */
    uint32_t parent; /* Depth-first traversal parent, UINT32_MAX if none. */
    GxpFlowExit exit_kind;
    uint8_t fallthrough; /* Also models a possible return from a call. */
    uint8_t reachable, incomplete, loop_header;
    uint8_t leaves; /* The untaken path of a branch in the last word leaves the stream. */
} GxpBasicBlock;

/* Indices refer to the original CFG. UINT32_MAX means absent, including
 * roots and the virtual common exit. can_exit distinguishes infinite regions.
 * loop is the innermost natural header (itself for a header). loop_parent,
 * loop_size, latch_count and loop_exit describe headers only. */
typedef struct {
    uint32_t idom, ipdom, merge, loop, loop_parent, loop_size, latch_count, loop_exit;
    uint8_t can_exit, multiple_exits, conditional, has_else, irreducible;
} GxpRegion;

typedef struct {
    uint32_t incoming, link, mark, stack;
} GxpRegionScratch;

/* Pass unmodified gxp_control_flow blocks and two disjoint arrays of count
 * entries. An unreachable block has no dominance or loop information. */
GxpResult gxp_regions(const GxpBasicBlock *blocks, size_t count,
                      GxpRegion *regions, GxpRegionScratch *scratch, size_t capacity);

/* Provide one block slot per eight-byte instruction, disjoint from code.
 * Only the first *count blocks are results, in program order. Empty streams
 * accept NULL storage. A fallthrough goes to the next block in this array.
 * Reachability and loop headers describe the static graph from block zero. */
GxpResult gxp_control_flow(GxpBytes code, GxpStream stream, GxpBasicBlock *blocks,
                           size_t capacity, size_t *count);

typedef struct {
    uint32_t writer, reader; /* Instruction indices, relative to this stream. */
    uint32_t writer_block, reader_block;
    GxpBank bank;
    uint32_t number;
    uint8_t operation, source; /* Reader slots. UINT8_MAX for the execution predicate. */
    uint8_t lanes; /* Source components supplied by this writer, x=1 through w=8. */
    uint8_t writer_iteration, reader_iteration; /* Zero-based repeat indices. */
} GxpDependency;

typedef void (*GxpDependencyVisitor)(const GxpDependency *edge, void *context);

/* Opaque working storage. Provide one entry per instruction, disjoint from
 * code and blocks. No initialization required. */
typedef struct {
    uint32_t incoming, link, pending, visited;
    uint16_t writes[16];
    uint8_t masks[16], write_count, repeated;
    uint8_t conditional, barrier, changes_control, seen_lanes, pending_lanes;
    uint32_t control, last_control;
} GxpDependencyScratch;

/* Pass the unmodified gxp_control_flow results for the same stream. Visits
 * possible explicit register dependencies in reader order, reachable blocks
 * only. The edge pointer is valid only during the callback. */
GxpResult gxp_dependencies(GxpBytes code, GxpStream stream,
                           const GxpBasicBlock *blocks, size_t count,
                           GxpDependencyScratch *scratch, size_t capacity,
                           GxpDependencyVisitor visit, void *context);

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

/* Expand a supported repeated instruction decoded by gxp_disasm. Unknown
 * register selections have bank NONE. Returns zero for unsupported requests. */
int gxp_repeat_operation(const GxpRepeatState *state, const GxpInstruction *instruction,
                         unsigned iteration, GxpOperation *out);

/* Native register IR. Operations within a packet read the same snapshot.
 * An opaque packet retains the wire word and opcode but has no inferred effects.
 * Check kind before consuming operands. A zero reduction_width means lane-wise.
 * Destinations use logical xyzw masks, including unpacked half pairs. */
typedef enum {
    GXP_IR_OPAQUE, GXP_IR_MOVE, GXP_IR_CONVERT, GXP_IR_ADD, GXP_IR_MUL,
    GXP_IR_MAD, GXP_IR_DOT, GXP_IR_MIN, GXP_IR_MAX, GXP_IR_FRACT,
    GXP_IR_RCP, GXP_IR_RSQ, GXP_IR_LOG, GXP_IR_EXP, GXP_IR_SELECT,
    GXP_IR_AND, GXP_IR_OR, GXP_IR_XOR, GXP_IR_SHL, GXP_IR_SHR, GXP_IR_ASR,
    GXP_IR_ROL, GXP_IR_DDX, GXP_IR_DDY, GXP_IR_BRANCH, GXP_IR_CALL, GXP_IR_RETURN, GXP_IR_KILL,
    GXP_IR_PHASE, GXP_IR_EMIT, GXP_IR_REPEAT_CONTROL, GXP_IR_NOP,
    GXP_IR_TEST, GXP_IR_TEST_MASK, GXP_IR_SAMPLE, GXP_IR_LOAD, GXP_IR_STORE, GXP_IR_SAMPLE_SPEC
} GxpIrKind;

typedef struct {
    GxpIrKind kind;
    GxpOpcode opcode; /* Original opcode for diagnostics and packing rules. */
    GxpOperand predicate_destination, destination, sources[3];
    uint8_t source_count, write_mask, reduction_width, scale, saturate;
    uint8_t transfer_count, transfer_bits;
    GxpComparison comparison;
    GxpOperationDetails details;
    int32_t branch_target;
} GxpIrOperation;

typedef struct {
    uint64_t word;
    GxpDecodeStatus status; /* Decoder status, independent of IR support. */
    GxpPredicate condition;
    uint8_t iteration, operation_count, end;
    GxpIrOperation operations[2];
} GxpIrPacket;

/* Lift one iteration of a decoded instruction using its incoming repeat state.
 * Return GXP_OUT_OF_RANGE for an invalid iteration. Opaque operations are
 * successful lifts and must be treated as barriers by consumers. */
GxpResult gxp_lift(const GxpInstruction *instruction, const GxpRepeatState *state,
                   unsigned iteration, GxpIrPacket *out);

/* Visit packets in stream order, including unreachable blocks. Supply the
 * unmodified CFG for the same code and one scratch entry per instruction.
 * The packet is valid only during the callback. Register bindings are those
 * returned by gxp_visit_bindings for the owning program. */
typedef void (*GxpIrVisitor)(uint32_t block, uint32_t pc, const GxpIrPacket *packet, void *context);
GxpResult gxp_visit_ir(GxpBytes code, GxpStream stream, const GxpBasicBlock *blocks, size_t count,
                       GxpDependencyScratch *scratch, size_t capacity, GxpIrVisitor visit, void *context);

/* Sparse register SSA. IDs are one-based node indices. Zero means absent.
 * Each node owns edges[first..first+count). A phi edge names the predecessor
 * block (UINT32_MAX for stream entry). A select reads guard, new, old in
 * that order. For operations, slot and lane identify register reads after
 * swizzling. Constants and modifiers stay in the original instruction.
 * A forwarded phi has alias != 0 and all uses have been redirected. */
typedef enum {
    GXP_SSA_INPUT, GXP_SSA_PHI, GXP_SSA_DEF, GXP_SSA_SELECT,
    GXP_SSA_EFFECT, GXP_SSA_UNKNOWN
} GxpSsaKind;

typedef struct {
    GxpSsaKind kind;
    GxpBank bank;
    GxpFormat format;
    GxpIrKind operation;
    GxpPredicate condition;
    uint32_t block, pc, number, first, count, alias;
    /* Physical component: internal 0..3, whole word 0, halves 1..2, bytes 3..6.
     * lane is the logical destination lane, slot the packet operation. */
    uint8_t component, lane, iteration, slot;
    /* After optimization, emit only live nodes and substitute known constants.
     * IDs stay stable. Forwarded nodes point at the replacement via alias. */
    uint8_t live, known;
    float constant;
    uint8_t copy, fold, literal[2]; /* Private scalar operand metadata. */
    uint32_t previous; /* Private construction link. */
} GxpSsaNode;

typedef struct {
    uint32_t value, predecessor;
    uint8_t slot, lane;
} GxpSsaEdge;

typedef struct {
    GxpSsaNode *nodes;
    GxpSsaEdge *edges;
    size_t node_capacity, edge_capacity, node_count, edge_count;
} GxpSsaGraph;

/* Request the outgoing SSA value of a physical register at a block boundary.
 * For example, F16 lane 3 of pa0 is the upper half of pa1. */
typedef struct {
    uint32_t block;
    GxpOperand reg;
    uint8_t lane;
    uint32_t value;
} GxpSsaRead;

/* Same storage requirements as gxp_ssa. Reads must name reachable blocks.
 * Values are valid on success only, and resolve trivial phi aliases. */
GxpResult gxp_ssa_reads(GxpBytes code, GxpStream stream, const GxpBasicBlock *blocks, size_t count,
                        GxpDependencyScratch *scratch, size_t capacity, GxpSsaGraph *graph,
                        GxpSsaRead *reads, size_t read_count);

/* Optimize an unmodified graph built by gxp_ssa_reads and its read list.
 * Callers may set known and constant for resolved finite F32 literal inputs.
 * Redirects edges and read IDs in place. Effects are always live. The graph
 * and the reads must be disjoint. No extra storage is required. */
GxpResult gxp_optimize_ssa(GxpSsaGraph *graph, GxpSsaRead *reads, size_t read_count);

/* Use the same blocks and scratch requirements as gxp_visit_ir. Provide
 * disjoint caller-owned arrays. On insufficient storage grow both and retry.
 * No references to the input buffers survive. Only reachable blocks contribute. */
GxpResult gxp_ssa(GxpBytes code, GxpStream stream, const GxpBasicBlock *blocks, size_t count,
                  GxpDependencyScratch *scratch, size_t capacity, GxpSsaGraph *graph);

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
