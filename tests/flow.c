#include <gxp.h>
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)
#define BIT(i) (UINT64_C(1) << (i))
#define BA (UINT64_C(31) << 59)
#define BR (BA | BIT(38))
#define RET (BA | BIT(39))
#define NOP (BA | (UINT64_C(5) << 38))
#define P0 BIT(56)

static void put(uint8_t *data, unsigned pc, uint64_t word) {
    for (unsigned i = 0; i < 8; ++i) data[8 * pc + i] = (uint8_t)(word >> (8 * i));
}

typedef struct {
    GxpDependency edges[32];
    unsigned count;
} Log;

static void collect(const GxpDependency *edge, void *context) {
    Log *log = context;
    if (log->count < 32) log->edges[log->count] = *edge;
    ++log->count;
}

static int analyze(GxpBytes code, GxpStream stream, Log *log) {
    GxpBasicBlock blocks[8];
    GxpDependencyScratch scratch[8];
    size_t count;
    log->count = 0;
    CHECK(gxp_control_flow(code, stream, blocks, 8, &count) == GXP_SUCCESS);
    CHECK(gxp_dependencies(code, stream, blocks, count, scratch, 8, collect, log) == GXP_SUCCESS);
    return 0;
}

#define MOV(dst, src) ((UINT64_C(7) << 59) | BIT(24) | ((uint64_t)(dst) << 18) | ((uint64_t)(src) << 6))
#define VECTOR(dst, src, mask, swz) ((UINT64_C(7) << 59) | (UINT64_C(5) << 40) | \
    ((uint64_t)(swz) << 35) | ((uint64_t)(mask) << 24) | ((uint64_t)(dst) << 18) | ((uint64_t)(src) << 6))

static int components(void) {
    uint8_t bytes[64] = {0};
    GxpBytes code = {bytes, 24};
    Log log;
    /* r2.xy then r2.x. Identity needs both, yyyy only the earlier write. */
    put(bytes, 0, VECTOR(1, 6, 3, 4));
    put(bytes, 1, VECTOR(1, 7, 1, 4));
    put(bytes, 2, VECTOR(2, 1, 3, 4));
    CHECK(!analyze(code, GXP_PRIMARY, &log) && log.count == 2);
    CHECK(log.edges[0].writer == 1 && log.edges[0].lanes == 1);
    CHECK(log.edges[1].writer == 0 && log.edges[1].lanes == 2);
    put(bytes, 2, VECTOR(2, 1, 1, 1));
    CHECK(!analyze(code, GXP_PRIMARY, &log) && log.count == 1);
    CHECK(log.edges[0].writer == 0 && log.edges[0].lanes == 2);
    put(bytes, 2, VECTOR(2, 1, 1, 2));
    CHECK(!analyze(code, GXP_PRIMARY, &log) && !log.count);
    put(bytes, 2, VECTOR(2, 1, 0, 4));
    CHECK(!analyze(code, GXP_PRIMARY, &log) && !log.count);

    /* Opposite arms replace different lanes. Both lanes from the common
     * predecessor must survive even when visited along separate paths. */
    code.size = 48;
    put(bytes, 1, P0 | BA | 4);
    put(bytes, 2, VECTOR(1, 7, 1, 4));
    put(bytes, 3, BA | 5);
    put(bytes, 4, VECTOR(1, 8, 2, 4));
    put(bytes, 5, VECTOR(2, 1, 3, 4));
    CHECK(!analyze(code, GXP_PRIMARY, &log));
    unsigned found[6] = {0};
    for (unsigned j = 0; j < log.count; ++j) {
        GxpDependency e = log.edges[j];
        CHECK(e.writer < 5 && e.reader == 5 && !(found[e.writer] & e.lanes));
        found[e.writer] |= e.lanes;
    }
    CHECK(found[0] == 3 && found[2] == 1 && found[4] == 2);

    /* Each iteration reads the previous iteration's destination. */
    code.size = 16;
    put(bytes, 0, VECTOR(2, 1, 1, 4) | BIT(44));
    put(bytes, 1, VECTOR(5, 3, 1, 4));
    CHECK(!analyze(code, GXP_PRIMARY, &log) && log.count == 2);
    CHECK(log.edges[0].writer == 0 && log.edges[0].reader == 0 && log.edges[0].reader_iteration == 1);
    CHECK(log.edges[1].writer_iteration == 1 && log.edges[1].number == 6);

    /* SMLSI destination step +2 reaches a repeat through an absolute jump. */
    code.size = 32;
    put(bytes, 0, UINT64_C(0xfa10000002010101));
    put(bytes, 1, BA | 2);
    put(bytes, 2, VECTOR(1, 8, 1, 4) | BIT(44));
    put(bytes, 3, VECTOR(5, 3, 1, 4));
    CHECK(!analyze(code, GXP_SECONDARY, &log) && log.count == 1);
    CHECK(log.edges[0].writer_iteration == 1 && log.edges[0].bank == GXP_BANK_TEMP);
    put(bytes, 0, P0 | BA | 2);
    put(bytes, 1, UINT64_C(0xfa10000002010101));
    CHECK(!analyze(code, GXP_PRIMARY, &log) && !log.count);

    /* A repeated dot rotates the destination mask from x to y. */
    code.size = 16;
    put(bytes, 0, (UINT64_C(3) << 59) | BIT(44) | BIT(39) | BIT(22) | 8);
    put(bytes, 1, VECTOR(5, 1, 1, 1));
    CHECK(!analyze(code, GXP_PRIMARY, &log) && log.count == 1);
    CHECK(log.edges[0].lanes == 2 && log.edges[0].writer_iteration == 1);
    return 0;
}

static int dependencies(void) {
    uint8_t bytes[64] = {0};
    GxpBytes code = {bytes, 48};
    Log log;
    /* Two arms write r1. Only the two reaching definitions survive the join. */
    put(bytes, 0, MOV(1, 6));
    put(bytes, 1, P0 | BA | 4);
    put(bytes, 2, MOV(1, 7));
    put(bytes, 3, BA | 5);
    put(bytes, 4, MOV(1, 8));
    put(bytes, 5, MOV(2, 1));
    CHECK(!analyze(code, GXP_PRIMARY, &log) && log.count == 2);
    CHECK(log.edges[0].writer != log.edges[1].writer);
    for (unsigned i = 0; i < 2; ++i) {
        const GxpDependency *e = log.edges + i;
        CHECK(e->reader == 5 && e->reader_block == 3 && e->number == 1 && e->bank == GXP_BANK_TEMP);
        CHECK((e->writer == 2 && e->writer_block == 1) || (e->writer == 4 && e->writer_block == 2));
    }
    /* Reconverging paths must not duplicate a shared definition. */
    put(bytes, 2, NOP);
    put(bytes, 4, NOP);
    CHECK(!analyze(code, GXP_SECONDARY, &log) && log.count == 1);
    CHECK(log.edges[0].writer == 0 && log.edges[0].bank == GXP_BANK_TEMP);
    put(bytes, 4, P0 | MOV(1, 8));
    CHECK(!analyze(code, GXP_PRIMARY, &log) && log.count == 2);
    put(bytes, 1, BA | 5);
    CHECK(!analyze(code, GXP_PRIMARY, &log) && log.count == 1 && log.edges[0].writer == 0);

    /* The first iteration reads the preheader, later iterations read the latch. */
    put(bytes, 1, MOV(2, 1));
    put(bytes, 2, BA | 3);
    put(bytes, 3, MOV(1, 7));
    put(bytes, 4, P0 | BA | 1);
    put(bytes, 5, RET);
    CHECK(!analyze(code, GXP_PRIMARY, &log) && log.count == 2);
    CHECK(log.edges[0].reader == 1 && log.edges[1].reader == 1);
    CHECK(log.edges[0].writer + log.edges[1].writer == 3);
    put(bytes, 1, MOV(1, 1));
    put(bytes, 2, BA | 1);
    CHECK(!analyze(code, GXP_PRIMARY, &log) && log.count == 2);
    CHECK(log.edges[0].writer + log.edges[1].writer == 1);

    /* Unknown and partial words stop a search, as does a call continuation. */
    code.size = 24;
    put(bytes, 2, MOV(2, 1));
    put(bytes, 1, UINT64_MAX);
    CHECK(!analyze(code, GXP_PRIMARY, &log) && !log.count);
    put(bytes, 1, UINT64_C(14) << 59);
    CHECK(!analyze(code, GXP_PRIMARY, &log) && !log.count);
    code.size = 32;
    put(bytes, 1, BA | BIT(41) | 3);
    put(bytes, 3, RET);
    CHECK(!analyze(code, GXP_PRIMARY, &log) && !log.count);

    /* VTST writes p0, consumed by a predicated move after a jump. */
    put(bytes, 0, (UINT64_C(9) << 59) | BIT(15));
    put(bytes, 1, BA | 3);
    put(bytes, 3, P0 | MOV(1, 2));
    CHECK(!analyze(code, GXP_PRIMARY, &log) && log.count == 1);
    CHECK(log.edges[0].bank == GXP_BANK_PREDICATE && log.edges[0].source == UINT8_MAX);
    CHECK(log.edges[0].writer == 0 && log.edges[0].reader == 3);
    GxpDependencyScratch scratch[4];
    GxpBasicBlock blocks[4];
    size_t n;
    CHECK(gxp_control_flow(code, GXP_PRIMARY, blocks, 4, &n) == GXP_SUCCESS);
    CHECK(gxp_dependencies(code, GXP_PRIMARY, blocks, n, scratch, 3, collect, &log) == GXP_INSUFFICIENT_STORAGE);
    blocks[0].target = 42;
    CHECK(gxp_dependencies(code, GXP_PRIMARY, blocks, n, scratch, 4, collect, &log) == GXP_INVALID_ARGUMENT);
    CHECK(gxp_dependencies((GxpBytes){NULL,0}, GXP_PRIMARY, NULL, 0, NULL, 0, collect, &log) == GXP_SUCCESS);
    return 0;
}

typedef struct {
    unsigned count;
    GxpIrPacket packets[8];
    uint32_t blocks[8], pcs[8];
} IrLog;

static void collect_ir(uint32_t block, uint32_t pc, const GxpIrPacket *packet, void *context) {
    IrLog *log = context;
    unsigned i = log->count++;
    if (i >= 8) return;
    log->packets[i] = *packet;
    log->blocks[i] = block;
    log->pcs[i] = pc;
}

static int check_ir(void) {
    uint8_t bytes[40] = {0};
    GxpBytes code = {bytes, sizeof bytes};
    GxpBasicBlock blocks[5];
    GxpDependencyScratch scratch[5];
    size_t count;
    IrLog log = {0};
    put(bytes, 0, UINT64_C(0xfa10000002010101));
    put(bytes, 1, BA | 2);
    put(bytes, 2, VECTOR(1, 8, 1, 4) | BIT(44));
    put(bytes, 3, (UINT64_C(4) << 59) | (UINT64_C(5) << 44) | BIT(50) |
                  BIT(40) | BIT(19) | (7u << 7) | 3);
    put(bytes, 4, UINT64_C(14) << 59);
    CHECK(gxp_control_flow(code, GXP_PRIMARY, blocks, 5, &count) == GXP_SUCCESS);
    CHECK(gxp_visit_ir(code, GXP_PRIMARY, blocks, count, scratch, 4, collect_ir, &log) == GXP_INSUFFICIENT_STORAGE);
    CHECK(gxp_visit_ir(code, GXP_PRIMARY, blocks, count, scratch, 5, collect_ir, &log) == GXP_SUCCESS);
    CHECK(log.count == 6 && log.blocks[3] == 1 && log.pcs[3] == 2);
    CHECK(log.packets[1].operations[0].kind == GXP_IR_BRANCH && blocks[0].target == 1);
    const GxpIrOperation *move = log.packets[3].operations;
    CHECK(move->kind == GXP_IR_MOVE && move->destination.value == 6 && move->sources[0].value == 18);
    CHECK(move->destination.format == GXP_FMT_F32 && move->write_mask == 1 && log.packets[3].iteration == 1);
    const GxpIrOperation *dual = log.packets[4].operations;
    CHECK(log.packets[4].operation_count == 2 && dual[0].kind == GXP_IR_MOVE);
    CHECK(dual[1].kind == GXP_IR_DOT && dual[1].reduction_width == 3 && dual[1].source_count == 2);
    CHECK(dual[1].sources[0].bank == GXP_BANK_INTERNAL && dual[1].sources[1].bank == GXP_BANK_INTERNAL);
    CHECK(log.packets[5].operations[0].kind == GXP_IR_OPAQUE && log.packets[5].status == GXP_USSE_PARTIAL);
    CHECK(log.packets[5].operations[0].opcode == GXP_OP_RLP);

    /* Merging different SMLSI states must not resolve a repeated register. */
    put(bytes, 0, P0 | BA | 2);
    put(bytes, 1, UINT64_C(0xfa10000002010101));
    log.count = 0;
    CHECK(gxp_control_flow(code, GXP_PRIMARY, blocks, 5, &count) == GXP_SUCCESS);
    CHECK(gxp_visit_ir(code, GXP_PRIMARY, blocks, count, scratch, 5, collect_ir, &log) == GXP_SUCCESS);
    CHECK(log.packets[0].condition == GXP_PRED_P0 && log.packets[3].operations[0].kind == GXP_IR_OPAQUE);

    GxpRepeatState state = {0};
    GxpInstruction inst;
    GxpIrPacket packet;
    /* VMAD2.F16 writes half pairs. V16NMAD with the same mask writes x and z. */
    put(bytes, 0, BIT(58) | BIT(39) | BIT(41));
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(gxp_lift(&inst, &state, 0, &packet) == GXP_SUCCESS);
    CHECK(packet.operations[0].write_mask == 15 && packet.operations[0].destination.format == GXP_FMT_F16);
    put(bytes, 0, (UINT64_C(2) << 59) | BIT(39) | BIT(41));
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &inst) == GXP_SUCCESS);
    CHECK(gxp_lift(&inst, &state, 0, &packet) == GXP_SUCCESS);
    CHECK(packet.operations[0].write_mask == 5 && packet.operations[0].destination.format == GXP_FMT_F16);
    CHECK(gxp_lift(&inst, &state, 1, &packet) == GXP_OUT_OF_RANGE && !packet.operation_count);
    CHECK(gxp_lift(NULL, &state, 0, &packet) == GXP_INVALID_ARGUMENT);
    return 0;
}

int main(void) {
    {
        uint8_t stream[24];
        GxpBasicBlock blocks[3];
        size_t n;
        put(stream,0,UINT64_C(0x40810d7e2019bc00));
        put(stream,1,BR | 2);
        put(stream,2,UINT64_C(0x40800d7e00198002));
        CHECK(gxp_control_flow((GxpBytes){stream,24},GXP_PRIMARY,blocks,3,&n) == GXP_SUCCESS);
        CHECK(n == 2 && blocks[0].exit_kind == GXP_FLOW_END && !blocks[0].incomplete);
        put(stream,0,NOP);
        CHECK(gxp_control_flow((GxpBytes){stream,24},GXP_PRIMARY,blocks,3,&n) == GXP_SUCCESS);
        CHECK(n == 2 && blocks[0].exit_kind == GXP_FLOW_END && !blocks[0].incomplete && !blocks[0].fallthrough);
        /* A predicated exit also continues. Only primary code can leave this way. */
        put(stream,1,BR | P0 | 2);
        CHECK(gxp_control_flow((GxpBytes){stream,24},GXP_PRIMARY,blocks,3,&n) == GXP_SUCCESS);
        CHECK(n == 2 && blocks[0].exit_kind == GXP_FLOW_END && !blocks[0].incomplete && blocks[0].fallthrough);
        CHECK(gxp_control_flow((GxpBytes){stream,24},GXP_SECONDARY,blocks,3,&n) == GXP_SUCCESS);
        CHECK(blocks[0].incomplete);
        /* Past the end by more than one word. */
        put(stream,1,BR | 3);
        CHECK(gxp_control_flow((GxpBytes){stream,24},GXP_PRIMARY,blocks,3,&n) == GXP_SUCCESS);
        CHECK(blocks[0].incomplete);
        /* A loop whose predicated branch is the last word leaves when it is not taken. */
        put(stream,1,NOP);
        put(stream,2,BR | P0 | 0xfffff);
        CHECK(gxp_control_flow((GxpBytes){stream,24},GXP_PRIMARY,blocks,3,&n) == GXP_SUCCESS);
        CHECK(n == 2 && blocks[1].leaves && blocks[1].target == 1 && !blocks[0].leaves);
    }
    CHECK(check_ir() == 0);
    CHECK(!components());
    CHECK(!dependencies());
    uint8_t data[64] = {0};
    GxpBytes code = {data, sizeof data};
    GxpBasicBlock b[8];
    size_t n = 99;
    CHECK(gxp_control_flow((GxpBytes){NULL,0}, GXP_PRIMARY, NULL, 0, &n) == GXP_SUCCESS && !n);
    CHECK(gxp_control_flow(code, GXP_PRIMARY, b, 7, &n) == GXP_INSUFFICIENT_STORAGE && !n);
    CHECK(gxp_control_flow(code, GXP_PRIMARY, NULL, 8, &n) == GXP_INVALID_ARGUMENT);
    CHECK(gxp_control_flow(code, GXP_PRIMARY, b, 8, NULL) == GXP_INVALID_ARGUMENT);
    CHECK(gxp_control_flow((GxpBytes){data,7}, GXP_PRIMARY, b, 8, &n) == GXP_INVALID_SIZE);
    CHECK(gxp_control_flow((GxpBytes){NULL,8}, GXP_PRIMARY, b, 8, &n) == GXP_INVALID_ARGUMENT);
    CHECK(gxp_control_flow(code, (GxpStream)2, b, 8, &n) == GXP_INVALID_ARGUMENT);

    /* PHAS with phase-end, conditional forward target, dead word and a loop
     * whose header splits a previously scanned straight-line region. */
    put(data, 0, BA | BIT(57) | BIT(54) | BIT(50));
    put(data, 2, BR | P0 | 3);
    put(data, 3, BA | 7);
    put(data, 5, BR | P0 | 0xffffc);
    put(data, 6, RET);
    put(data, 7, NOP | BIT(50));
    CHECK(gxp_control_flow(code, GXP_PRIMARY, b, 8, &n) == GXP_SUCCESS && n == 7);
    CHECK(b[0].first == 0 && b[0].last == 0 && b[0].fallthrough && b[0].exit_kind == GXP_FLOW_NEXT);
    CHECK(b[1].first == 1 && b[1].last == 2 && b[1].target == 4 && b[1].fallthrough);
    CHECK(b[1].loop_header && b[1].reachable);
    CHECK(b[2].target == 6 && !b[2].fallthrough);
    CHECK(!b[3].reachable && b[3].first == 4);
    CHECK(b[4].target == 1 && b[4].fallthrough && b[4].parent == 1);
    CHECK(b[5].exit_kind == GXP_FLOW_RETURN && !b[5].fallthrough);
    CHECK(b[6].exit_kind == GXP_FLOW_END && b[6].reachable);

    /* An unconditional call has a continuation. The RET target is dynamic. */
    code.size = 32;
    put(data, 0, BA | BIT(41) | 2);
    put(data, 1, RET);
    put(data, 2, RET | P0);
    put(data, 3, BR);
    CHECK(gxp_control_flow(code, GXP_SECONDARY, b, 8, &n) == GXP_SUCCESS && n == 4);
    CHECK(b[0].exit_kind == GXP_FLOW_CALL && b[0].target == 2 && b[0].fallthrough);
    CHECK(b[1].reachable && b[2].reachable && b[2].fallthrough);
    CHECK(b[3].loop_header && b[3].target == 3 && !b[3].fallthrough);

    put(data, 0, BR | P0 | 0xfffff);
    put(data, 1, BA | P0 | 4);
    put(data, 2, UINT64_MAX);
    put(data, 3, UINT64_C(0xf9300406f0000408));
    CHECK(gxp_control_flow(code, GXP_PRIMARY, b, 8, &n) == GXP_SUCCESS && n == 4);
    CHECK(b[0].incomplete && b[0].target == UINT32_MAX && b[0].fallthrough);
    CHECK(b[1].incomplete && b[1].target == UINT32_MAX && b[1].fallthrough);
    CHECK(b[2].exit_kind == GXP_FLOW_UNKNOWN && b[2].incomplete && b[2].fallthrough);
    CHECK(b[3].exit_kind == GXP_FLOW_KILL && b[3].reachable);

    /* An end marker continues when PHAS announced another phase. */
    code.size = 24;
    put(data, 0, BA | BIT(57) | BIT(54) | BIT(50) | (UINT64_C(1) << 40));
    put(data, 1, NOP | BIT(50));
    put(data, 2, BA | BIT(57) | BIT(54) | BIT(50) | (UINT64_C(7) << 40));
    GxpInstruction phase;
    CHECK(gxp_disasm(code, GXP_PRIMARY, 0, &phase) == GXP_SUCCESS);
    CHECK(phase.operations[0].opcode == GXP_OP_PHAS && phase.operations[0].details.phase.wait == 1);
    CHECK(gxp_control_flow(code, GXP_PRIMARY, b, 8, &n) == GXP_SUCCESS);
    CHECK(b[0].exit_kind == GXP_FLOW_NEXT && b[n-1].reachable);
    put(data, 0, BA | BIT(57) | BIT(54) | BIT(50) | (UINT64_C(7) << 40));
    CHECK(gxp_control_flow(code, GXP_PRIMARY, b, 8, &n) == GXP_SUCCESS);
    CHECK(b[0].exit_kind == GXP_FLOW_END && !b[n-1].reachable);

    /* A branch past the last word leaves the stream. */
    code.size = 32;
    put(data, 0, BR | P0 | 3);
    put(data, 1, UINT64_C(0x40810d7e2019bc00));
    put(data, 2, BR | 2);
    put(data, 3, NOP | BIT(50));
    CHECK(gxp_control_flow(code, GXP_PRIMARY, b, 8, &n) == GXP_SUCCESS && n == 3);
    CHECK(b[1].exit_kind == GXP_FLOW_END && !b[1].incomplete);
    put(data, 1, UINT64_C(0x40810d7e2019bc00) & ~BIT(37)); /* Without W */
    CHECK(gxp_control_flow(code, GXP_PRIMARY, b, 8, &n) == GXP_SUCCESS && n == 3);
    CHECK(b[1].exit_kind == GXP_FLOW_END && !b[1].incomplete);
    code.size = 32;

    /* A backward address alone does not prove a cycle. */
    put(data, 0, BA | 3);
    put(data, 1, RET);
    put(data, 2, RET);
    put(data, 3, BA | 1);
    CHECK(gxp_control_flow(code, GXP_PRIMARY, b, 8, &n) == GXP_SUCCESS && n == 4);
    CHECK(b[1].reachable && !b[1].loop_header && !b[2].reachable);
    return 0;
}
