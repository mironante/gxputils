#include <gxp.h>
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)
#define F(n,b) ((uint64_t)(n) << (b))
#define BA F(31,59)
#define P0 F(1,56)
#define MOV(d,s,m) (F(7,59) | F(5,40) | F(4,35) | F(m,24) | F(d,18) | F(s,6))

static GxpSsaNode nodes[128];
static GxpSsaEdge edges[256];
static GxpSsaGraph g = {nodes, edges, 128, 256, 0, 0};

static GxpResult build(const uint64_t *words, size_t n) {
    uint8_t bytes[64];
    GxpBasicBlock blocks[8];
    GxpDependencyScratch scratch[8];
    size_t count;
    for (size_t i = 0; i < n; ++i)
        for (unsigned j = 0; j < 8; ++j) bytes[8*i+j] = (uint8_t)(words[i] >> (8*j));
    GxpBytes code = {bytes, 8*n};
    GxpResult r = gxp_control_flow(code, GXP_PRIMARY, blocks, 8, &count);
    if (r) return r;
    return gxp_ssa(code, GXP_PRIMARY, blocks, count, scratch, 8, &g);
}

static uint32_t find(GxpSsaKind kind, uint32_t pc, unsigned reg) {
    for (size_t i = 0; i < g.node_count; ++i)
        if (!nodes[i].alias && nodes[i].kind == kind && nodes[i].pc == pc && nodes[i].number == reg)
            return (uint32_t)i + 1;
    return 0;
}

static uint32_t arg(uint32_t id, unsigned i) {
    return id && i < nodes[id-1].count ? edges[nodes[id-1].first+i].value : 0;
}

static int optimization(void) {
    /* r2.w = 1, r4.x = r2.w + r2.w, r6.x = r4.x * r4.x. */
    const uint64_t one = F(7,59) | F(5,40) | F(15,35) | F(8,24) | F(1,18);
    const uint64_t add = F(1,59) | F(3,44) | F(1,39) | F(2,22) | F(3,15) | F(1,12) | F(1,6) | 1;
    const uint64_t mul = F(1,59) | F(1,39) | F(3,22) | F(2,6) | 2;
    const uint64_t math[] = {one,add,mul,MOV(4,3,1),MOV(5,7,1)};
    CHECK(build(math,5) == GXP_SUCCESS);
    GxpSsaRead read = {0};
    read.value = find(GXP_SSA_DEF,3,8);
    CHECK(read.value && gxp_optimize_ssa(&g,&read,1) == GXP_SUCCESS);
    CHECK(nodes[read.value-1].live && nodes[read.value-1].known && nodes[read.value-1].constant == 4);
    for (size_t i = 0; i < g.node_count; ++i) CHECK(nodes[i].live == (i+1 == read.value));

    /* Forwarding the copies must collapse this join, while retaining branches. */
    const uint64_t join[] = {P0|BA|3,MOV(1,2,1),BA|4,MOV(1,2,1),MOV(3,1,1)};
    CHECK(build(join,5) == GXP_SUCCESS);
    read.value = find(GXP_SSA_DEF,4,6);
    CHECK(read.value && gxp_optimize_ssa(&g,&read,1) == GXP_SUCCESS);
    CHECK(nodes[read.value-1].kind == GXP_SSA_INPUT && nodes[read.value-1].number == 4);
    for (size_t i = 0; i < g.node_count; ++i) {
        if (nodes[i].kind == GXP_SSA_PHI) CHECK(!nodes[i].live);
        if (nodes[i].kind == GXP_SSA_EFFECT) CHECK(nodes[i].live);
    }
    const uint64_t equal_constants[] = {P0|BA|3,one,BA|4,one,MOV(3,1,8)};
    CHECK(build(equal_constants,5) == GXP_SUCCESS);
    read.value = find(GXP_SSA_DEF,4,9);
    CHECK(read.value && gxp_optimize_ssa(&g,&read,1) == GXP_SUCCESS);
    CHECK(nodes[read.value-1].known && nodes[read.value-1].constant == 1);
    read.value = 0;
    CHECK(gxp_optimize_ssa(&g,&read,1) == GXP_INVALID_ARGUMENT);
    return 0;
}

int main(void) {
    CHECK(!optimization());
    /* Explicit exit reads create phis even without an instruction use. */
    uint64_t words[] = {P0 | BA | 3, MOV(1,3,1), BA | 4, MOV(1,4,1)};
    uint8_t program[40] = {0};
    for (unsigned i = 0; i < 4; ++i)
        for (unsigned j = 0; j < 8; ++j) program[8*i+j] = (uint8_t)(words[i] >> (8*j));
    GxpBytes code = {program,sizeof program};
    GxpBasicBlock blocks[5];
    GxpDependencyScratch work[5];
    size_t count;
    CHECK(gxp_control_flow(code,GXP_PRIMARY,blocks,5,&count) == GXP_SUCCESS && count == 4);
    GxpSsaRead read = {0};
    read.block = 3;
    read.reg.bank = GXP_BANK_TEMP;
    read.reg.format = GXP_FMT_F32;
    read.reg.value = 2;
    CHECK(gxp_ssa_reads(code,GXP_PRIMARY,blocks,count,work,5,&g,&read,1) == GXP_SUCCESS);
    CHECK(read.value && nodes[read.value-1].kind == GXP_SSA_PHI && nodes[read.value-1].count == 2);
    read.lane = 4;
    CHECK(gxp_ssa_reads(code,GXP_PRIMARY,blocks,count,work,5,&g,&read,1) == GXP_INVALID_ARGUMENT);
    CHECK(!g.node_count && !g.edge_count);
    const uint64_t diamond[] = {MOV(1,6,3), P0 | BA | 4, MOV(1,7,1), BA | 5,
                                MOV(1,8,2), MOV(2,1,3)};
    CHECK(build(diamond, 6) == GXP_SUCCESS);
    uint32_t x = find(GXP_SSA_PHI, UINT32_MAX, 2), y = find(GXP_SSA_PHI, UINT32_MAX, 3);
    CHECK(x && y && nodes[x-1].block == 3 && nodes[x-1].count == 2);
    CHECK(arg(find(GXP_SSA_DEF,5,4),0) == x && arg(find(GXP_SSA_DEF,5,5),0) == y);
    CHECK(arg(x,0) == find(GXP_SSA_DEF,0,2) && arg(x,1) == find(GXP_SSA_DEF,2,2));
    CHECK(arg(y,0) == find(GXP_SSA_DEF,4,3) && arg(y,1) == find(GXP_SSA_DEF,0,3));
    CHECK(edges[nodes[x-1].first].predecessor == 2 && edges[nodes[x-1].first+1].predecessor == 1);

    const uint64_t loop[] = {MOV(1,1,1), P0 | BA};
    CHECK(build(loop, 2) == GXP_SUCCESS);
    x = find(GXP_SSA_PHI, UINT32_MAX, 2);
    CHECK(x && arg(x,0) == find(GXP_SSA_INPUT,UINT32_MAX,2));
    CHECK(arg(x,1) == find(GXP_SSA_DEF,0,2) && arg(arg(x,1),0) == x);
    CHECK(!find(GXP_SSA_PHI,UINT32_MAX,0));

    const uint64_t conditional[] = {F(9,59) | F(1,15), MOV(1,6,1),
                                    F(5,56) | MOV(1,7,1), MOV(2,1,1)};
    CHECK(build(conditional, 4) == GXP_SUCCESS);
    x = find(GXP_SSA_SELECT,2,2);
    CHECK(x && nodes[x-1].condition == GXP_PRED_NOT_P0);
    CHECK(arg(x,0) && arg(x,0) == find(GXP_SSA_DEF,0,0) && nodes[arg(x,0)-1].bank == GXP_BANK_PREDICATE);
    CHECK(arg(x,1) == find(GXP_SSA_DEF,2,2) && arg(x,2) == find(GXP_SSA_DEF,1,2));
    CHECK(arg(find(GXP_SSA_DEF,3,4),0) == x);

    const uint64_t gap[] = {MOV(1,2,1), BA | 3, MOV(1,3,1), F(14,59), MOV(2,1,1)};
    CHECK(build(gap, 5) == GXP_SUCCESS && !find(GXP_SSA_DEF,2,2));
    x = arg(find(GXP_SSA_DEF,4,4),0);
    CHECK(x && nodes[x-1].kind == GXP_SSA_UNKNOWN);
    /* A comparison of floats reads pa0..pa3. The selection behind it reads halves of the same words,
     * which still hold their values on entry. */
    const uint64_t packed[] = {UINT64_C(0x78808aa0bf938000), UINT64_C(0x40810d7e20003c00), UINT64_C(0x388044a6a5000042)};
    CHECK(build(packed,3) == GXP_SUCCESS);
    x = arg(find(GXP_SSA_DEF,2,0),1);
    CHECK(x && nodes[x-1].kind == GXP_SSA_INPUT && nodes[x-1].bank == GXP_BANK_PRIMARY &&
          nodes[x-1].number == 2 && nodes[x-1].format == GXP_FMT_F16 && nodes[x-1].component == 1);
    /* A comparison of halves writes one mask for each half. */
    const uint64_t masks[] = {UINT64_C(0x78804aa20013be7d)};
    CHECK(build(masks,1) == GXP_SUCCESS);
    for (unsigned lane = 0; lane < 4; ++lane) {
        unsigned seen = 0;
        for (size_t i = 0; i < g.node_count; ++i)
            seen += nodes[i].kind == GXP_SSA_DEF && nodes[i].operation == GXP_IR_TEST_MASK && nodes[i].format == GXP_FMT_F16 &&
                    nodes[i].number == lane/2 && nodes[i].component == 1+lane%2;
        CHECK(seen == 1);
    }
    /* A predicate definition on one path joins the incoming predicate. */
    const uint64_t pred_join[] = {P0 | BA | 2, F(9,59) | F(1,15), P0 | MOV(3,4,1)};
    CHECK(build(pred_join,3) == GXP_SUCCESS);
    x = find(GXP_SSA_PHI,UINT32_MAX,0);
    CHECK(x && nodes[x-1].bank == GXP_BANK_PREDICATE && nodes[x-1].count == 2);
    CHECK(arg(find(GXP_SSA_SELECT,2,6),0) == x);
    const uint64_t repeat[] = {MOV(2,1,1) | F(1,44), MOV(5,3,1)};
    CHECK(build(repeat,2) == GXP_SUCCESS);
    x = find(GXP_SSA_DEF,0,6);
    CHECK(x && nodes[x-1].iteration == 1 && arg(x,0) == find(GXP_SSA_DEF,0,4));
    CHECK(arg(find(GXP_SSA_DEF,1,10),0) == x);
    g.node_capacity = 1;
    CHECK(build(diamond,6) == GXP_INSUFFICIENT_STORAGE && !g.node_count && !g.edge_count);
    g.node_capacity = 128;
    g.edge_capacity = 1;
    CHECK(build(diamond,6) == GXP_INSUFFICIENT_STORAGE && !g.node_count && !g.edge_count);
    CHECK(build(NULL,0) == GXP_SUCCESS && !g.node_count);
    return 0;
}
