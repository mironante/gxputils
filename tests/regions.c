#include <gxp.h>
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"%d: %s\n",__LINE__,#x); return 1; } } while (0)
#define BA (UINT64_C(31) << 59)
#define P0 (UINT64_C(1) << 56)
#define END (BA | (UINT64_C(5) << 38) | (UINT64_C(1) << 50))
#define NONE UINT32_MAX

static GxpBasicBlock blocks[12];
static GxpRegion r[12];
static GxpRegionScratch scratch[12];
static size_t count;

static int analyze(const uint64_t *words, unsigned n) {
    uint8_t bytes[96];
    for (unsigned i = 0; i < n; ++i)
        for (unsigned j = 0; j < 8; ++j) bytes[8*i+j] = (uint8_t)(words[i] >> (8*j));
    GxpBytes code = {bytes, 8*n};
    CHECK(gxp_control_flow(code,GXP_PRIMARY,blocks,12,&count) == GXP_SUCCESS);
    CHECK(gxp_regions(blocks,count,r,scratch,12) == GXP_SUCCESS);
    return 0;
}

/* Independent oracle for small graphs. Removing a dominator disconnects
 * the node from entry. Removing a post-dominator disconnects it from exits. */
static unsigned walk(unsigned removed, int reverse) {
    unsigned set = reverse ? 0 : 1;
    unsigned old;
    do {
        old = set;
        for (unsigned i = 0; i < count; ++i) {
            if (i == removed || !blocks[i].reachable) continue;
            unsigned targets = blocks[i].fallthrough ? 1u << (i+1) : 0;
            if (blocks[i].target != NONE) targets |= 1u << blocks[i].target;
            if (reverse) {
                if (!targets || (targets & set)) set |= 1u << i;
            } else if (set & (1u << i)) set |= targets;
        }
        set &= ~(1u << removed);
    } while (old != set);
    return set;
}

static int verify(int reverse) {
    unsigned reachable = walk(12,reverse);
    for (unsigned i = 0; i < count; ++i) {
        if (reverse) CHECK(r[i].can_exit == !!(reachable & (1u << i)));
        unsigned path = 0;
        if (reachable & (1u << i)) {
            for (unsigned j = i; j != NONE; j = reverse ? r[j].ipdom : r[j].idom) {
                CHECK(j < count && !(path & (1u << j)));
                path |= 1u << j;
            }
        }
        for (unsigned j = 0; j < count; ++j) {
            unsigned disconnected = reachable & ~walk(j,reverse);
            CHECK(!!(path & (1u << j)) == !!(disconnected & (1u << i)));
        }
    }
    return 0;
}

static unsigned targets(unsigned i) {
    unsigned set = blocks[i].fallthrough ? 1u << (i+1) : 0;
    return blocks[i].target != NONE ? set | 1u << blocks[i].target : set;
}

static int above(unsigned h, unsigned i) {
    while (i != h && r[i].idom != NONE) i = r[i].idom;
    return i == h;
}

/* A natural loop holds the header and all blocks that reach a latch without
 * passing it. The parent is the smallest other loop with this header. */
static int verify_loops(void) {
    unsigned member[12] = {0};
    for (unsigned h = 0; h < count; ++h) {
        unsigned latches = 0;
        for (unsigned i = 0; i < count; ++i)
            if (blocks[i].reachable && targets(i) >> h & 1 && above(h,i)) latches |= 1u << i;
        unsigned set = latches | 1u << h, old = 0;
        while (latches && old != set) {
            old = set;
            for (unsigned i = 0; i < count; ++i)
                if (blocks[i].reachable && targets(i) & set & ~(1u << h)) set |= 1u << i;
        }
        unsigned n = 0, k = 0;
        for (unsigned i = 0; i < count; ++i) { n += set >> i & 1; k += latches >> i & 1; }
        CHECK(r[h].latch_count == k && r[h].loop_size == (k ? n : 0));
        if (k) member[h] = set;
    }
    for (unsigned h = 0; h < count; ++h) {
        unsigned parent = NONE;
        for (unsigned g = 0; member[h] && g < count; ++g)
            if (g != h && member[g] >> h & 1 && (parent == NONE || r[g].loop_size < r[parent].loop_size)) parent = g;
        CHECK(r[h].loop_parent == parent);
    }
    return 0;
}

int main(void) {
    CHECK(gxp_regions(NULL,0,NULL,NULL,0) == GXP_SUCCESS);
    const uint64_t diamond[] = {P0|BA|2, BA|3, BA|3, END};
    CHECK(!analyze(diamond,4));
    CHECK(r[0].merge == 3 && r[0].has_else && r[3].idom == 0 && r[3].ipdom == NONE);
    CHECK(gxp_regions(blocks,count,r,scratch,3) == GXP_INSUFFICIENT_STORAGE);
    const uint64_t nested[] = {P0|BA|4, P0|BA|3, BA|1, BA, END};
    CHECK(!analyze(nested,5));
    CHECK(r[0].loop_size == 4 && r[0].loop_exit == 4 && r[0].loop_parent == NONE);
    CHECK(r[1].loop_size == 2 && r[1].loop_parent == 0 && r[1].loop_exit == 3);
    CHECK(r[2].loop == 1 && r[3].loop == 0 && r[4].loop == NONE);
    const uint64_t latches[] = {P0|BA|3, P0|BA, BA, END};
    CHECK(!analyze(latches,4));
    CHECK(r[0].latch_count == 2 && r[0].loop_size == 3 && r[0].loop_exit == 3);
    const uint64_t multiple[] = {P0|BA|3, P0|BA|4, BA, END, END};
    CHECK(!analyze(multiple,5));
    CHECK(r[0].multiple_exits && r[0].loop_exit == NONE && r[0].ipdom == NONE);
    const uint64_t cross[] = {P0|BA|2, BA|2, P0|BA|1, END};
    CHECK(!analyze(cross,4));
    CHECK(r[2].irreducible && !r[2].latch_count);
    /* The second loop starts at the exit of the first. They are not nested. */
    const uint64_t sequence[] = {P0|BA, P0|BA|1, END};
    CHECK(!analyze(sequence,3));
    CHECK(r[0].loop_parent == NONE && r[1].loop_parent == NONE && r[1].loop == 1 && r[1].idom == 0);
    const uint64_t infinite[] = {BA, END};
    CHECK(!analyze(infinite,2));
    CHECK(!r[0].can_exit && r[0].loop_size == 1 && !r[1].can_exit && r[1].idom == NONE);
    unsigned seed = 9;
    for (unsigned run = 0; run < 20000; ++run) {
        uint64_t words[12];
        for (unsigned i = 0; i < 12; ++i) {
            seed = 1664525u * seed + 1013904223u;
            words[i] = seed % 5 == 0 || i == 11 ? END :
                BA | ((seed >> 8) % 12) | (seed & 0x40000000u ? P0 : 0);
        }
        CHECK(!analyze(words,12));
        CHECK(!verify(0) && !verify(1) && !verify_loops());
    }
    return 0;
}
