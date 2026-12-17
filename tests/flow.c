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

int main(void) {
    uint8_t data[64] = {0};
    GxpBytes code = {data, sizeof data};
    GxpBasicBlock b[8];
    size_t n = 99;
    CHECK(gxp_control_flow((GxpBytes){NULL,0}, GXP_PRIMARY, NULL, 0, &n) == GXP_SUCCESS && !n);
    CHECK(gxp_control_flow(code, GXP_PRIMARY, b, 7, &n) == GXP_INVALID_SIZE && !n);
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

    /* A backward address alone does not prove a cycle. */
    put(data, 0, BA | 3);
    put(data, 1, RET);
    put(data, 2, RET);
    put(data, 3, BA | 1);
    CHECK(gxp_control_flow(code, GXP_PRIMARY, b, 8, &n) == GXP_SUCCESS && n == 4);
    CHECK(b[1].reachable && !b[1].loop_header && !b[2].reachable);
    return 0;
}
