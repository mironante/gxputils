/* Private post-pass for the scalar F32 fragment instructions emitted in
 * compile.c. Keep the original stream if it contains another instruction
 * family, a back edge, or a layout we cannot compact. */
typedef struct {
    Reg a, b, addend;
    unsigned dst, width, target;
    char kind;
} ScalarOp;

typedef struct { uint32_t bits[4]; } TempSet;

static int live_word(TempSet s, unsigned n) {
    return (s.bits[n/32] >> (n%32)) & 1;
}

static void mark_word(TempSet *s, unsigned n) {
    s->bits[n/32] |= 1u << (n%32);
}

static void merge_words(TempSet *s, TempSet t) {
    for (unsigned i = 0; i < 4; ++i) s->bits[i] |= t.bits[i];
}

static int scalar_op(ScalarOp *op, uint64_t w, unsigned pc, unsigned count) {
    unsigned tag = (unsigned)(w >> 56);
    op->a.bank = op->b.bank = op->addend.bank = SA; /* no temporary reads by default */
    if (tag == 0x38) {
        op->kind = 'm';
        op->dst = ((w >> 18)&63)*2 + ((w >> 25)&1);
        op->width = 1;
        op->a = (Reg){(w >> 30)&3, ((w >> 6)&63)*2 + ((w >> 35)&1)};
    } else if (tag == 0x08) {
        /* Absolute value and fractional-part operations used in integer
         * conversion have different modifiers. Keep those streams intact. */
        if ((w & (UINT64_C(1)<<38)) || (w & 0x2000)) return 0;
        op->dst = ((w >> 22)&63)*2 + ((w >> 40)&1);
        op->width = 1;
        if ((w >> 48)&3) op->kind = 'c'; /* literal zero or one */
        else {
            op->kind = (w >> 37)&1 ? '-' : (w&4096) ? '+' : '*';
            op->a = (Reg){(w >> 30)&3, ((w >> 6)&63)*2 + ((w >> 15)&1)};
            op->b = (Reg){(w >> 28)&3, (w&63)*2 + ((w >> 44)&1)};
        }
    } else if (tag == 0x30) {
        op->kind = 'r';
        op->dst = 4;
        op->width = 1;
        op->a = (Reg){(w >> 30)&3, ((w >> 7)&63)*2 + ((w >> 35)&1)};
    } else if (tag == 0xe0) {
        op->kind = 's';
        op->dst = (w >> 21)&127;
        if (op->dst < 8 || (op->dst & 3)) return 0;
        op->width = 4;
        op->a = (Reg){TEMP,4};
        op->b = (Reg){TEMP,5};
    } else if (w == UINT64_C(0x48088a8100038103) || w == UINT64_C(0x4808868100038103)) {
        op->a = (Reg){TEMP,4};
        op->b = (Reg){TEMP,6};
    } else if (tag == 0xfd || tag == 0xf8) {
        op->kind = tag == 0xfd ? '?' : 'j';
        op->target = pc + (w & 0xfffffu);
        if (op->target <= pc || op->target >= count) return 0;
    } else if (w != UINT64_C(0xfa44070000000000) && w != UINT64_C(0xf920080000000000) &&
               w != UINT64_C(0x40c40d7e00198002)) return 0;
    return op->dst + op->width <= 120 && op->a.word < 120 && op->b.word < 120;
}

/* Number values across scalar moves before trying a specialized schedule. */
typedef struct {
    const Image *image;
    const ScalarOp *ops;
    unsigned pc, value[120], failed;
} ScalarTrace;

enum { TRACE_PA = 128, TRACE_VALUE = 256 };

static unsigned trace_input(const ScalarTrace *t, Reg r) {
    if (r.bank == TEMP) return t->value[r.word];
    if (r.bank == SA) return r.word;
    return r.bank == PA ? TRACE_PA+r.word : ~0u;
}

static void trace_moves(ScalarTrace *t) {
    while (t->pc < t->image->count && t->ops[t->pc].kind == 'm') {
        const ScalarOp *q = t->ops+t->pc++;
        t->value[q->dst] = trace_input(t,q->a);
    }
}

static unsigned trace_op(ScalarTrace *t, char kind, unsigned a, unsigned b, unsigned add) {
    trace_moves(t);
    if (t->failed || t->pc >= t->image->count) {
        t->failed = 1;
        return 0;
    }
    unsigned i = t->pc++;
    const ScalarOp *q = t->ops+i;
    uint64_t word = t->image->code[i];
    if (kind == '0' || kind == '1') {
        if (q->kind != 'c' || (word & ~(UINT64_C(0x1800fc00000))) !=
            (kind == '0' ? UINT64_C(0x0883100090120001) : UINT64_C(0x0883100090168001)))
            t->failed = 1;
    } else if (kind == 'r' || kind == 's') {
        if (q->kind != 'r' || trace_input(t,q->a) != a || ((word>>41)&1) != (unsigned)(kind=='s'))
            t->failed = 1;
    } else if (q->kind != kind || trace_input(t,q->a) != a || trace_input(t,q->b) != b ||
               ((kind == 'F' || kind == 'N') && trace_input(t,q->addend) != add)) {
        t->failed = 1;
    }
    return t->value[q->dst] = TRACE_VALUE+i;
}

#include "vector.h"
#include "refraction.h"

/* Plan aligned literal pairs before encoding any scalar sources. Keep
 * the initial table if the indirect buffer leaves insufficient space. */
static void arrange_literals(Image *im, ScalarOp *ops) {
    unsigned limit = im->uniform_base;
    if (!im->literal_one || limit < 16 || limit > 120) return;
    unsigned bias = 0, scale = 0, offsets[2], n = 0;
    unsigned char compare[120] = {0}, arithmetic[120] = {0};
    for (unsigned i = 0; i < im->count; ++i) {
        const ScalarOp *q = ops+i;
        if (q->kind == 'm' && q->dst == 6 && pool_word(im,q->a)) compare[q->a.word] = 1;
        if (q->kind == 'F' || q->kind == 'N' || q->kind == 'D' || q->kind == '*' ||
            q->kind == '+' || q->kind == '-') {
            if (pool_word(im,q->a)) arithmetic[q->a.word] = 1;
            if (pool_word(im,q->b)) arithmetic[q->b.word] = 1;
            if (pool_word(im,q->addend)) arithmetic[q->addend.word] = 1;
        }
        if (q->kind == '+' && q->a.bank == PA && q->a.word == 1 &&
            pool_word(im,q->b) && n < 2) offsets[n++] = q->b.word;
        if (i+3 <= im->count && q->kind == '+' && q[1].kind == '+' && q[2].kind == '+' &&
            pool_word(im,q->b) && splat_b(q)) bias = q->b.word;
        if (i+6 <= im->count && q->kind == '*' && q[1].kind == 'F' &&
            same_source(q->b,q[1].b) && pool_word(im,q->b) && pool_word(im,q[1].addend) &&
            q[2].kind == '+' && pool_word(im,q[2].b) && q[5].kind == 's') scale = q->b.word;
    }
    if (!bias || !n || !scale || scale == bias) return;
    /* Reserve the low pairs for the shifted and unshifted projection,
     * followed by interpolator offsets. Keep the unit literal at the
     * top of the range and move the common RGB bias into SA1. */
    unsigned begin = 10+2*n;
    if (begin+im->literal_count > limit) return;
    uint32_t table[120] = {0};
    unsigned char map[120] = {0}, taken[120] = {0};
    map[bias] = 1;
    map[1] = limit-1;
    table[limit-1] = im->head_literal;
    taken[limit-1] = 1;
    for (unsigned j = 0; j < n; ++j) {
        unsigned id = offsets[j], pos = 11+2*j;
        table[pos] = im->literals[id-6];
        if (!map[id] && !compare[id]) map[id] = pos;
    }
    /* Half can be compared via c12. Reserve its even arithmetic
     * lane separately from the comparison-only thresholds. */
    if (limit >= begin+6) {
        for (unsigned j = 6; j < im->literal_count+6; ++j)
            if (!map[j] && compare[j] && arithmetic[j] && im->literals[j-6] == 0x3f000000u) {
                map[j] = limit-6;
                taken[limit-6] = 1;
                break;
            }
    }
    unsigned even = begin;
    /* Test-only thresholds precede shared constants. VTSTMSK can
     * consume the even lane directly, without an internal broadcast. */
    for (unsigned shared = 0; shared < 2; ++shared) {
        for (unsigned j = im->literal_count+6; j-- > 6 && even+1 < limit;) {
            if (!map[j] && compare[j] && arithmetic[j] == shared) {
                while (even+1 < limit && taken[even]) even += 2;
                if (even+1 >= limit) break;
                map[j] = even;
                taken[even] = 1;
                even += 2;
            }
        }
    }
    if (!map[scale] && limit >= begin+4 && !taken[limit-4]) {
        map[scale] = limit-4;
        taken[limit-4] = 1;
    }
    /* A squared sum and an independent scaled product can issue
     * together. Keep their factors in odd lanes near the UV scale. */
    for (unsigned i = 2; i+7 < im->count && limit >= begin+8; ++i) {
        const ScalarOp *q = ops+i;
        if (q[-2].kind != '+' || q[-1].kind != '*' || q->kind != '*' ||
            !same_source(q[-1].a,q[-1].b) || !input_from(q-2,1,q[-1].a,0) ||
            !input_from(q-2,2,q->a,1) || !pool_word(im,q->b) ||
            q[7].kind != '*' || !pool_word(im,q[7].b)) continue;
        unsigned a = q->b.word, b = q[7].b.word;
        if (a == b || map[a] || map[b] || taken[limit-3] || taken[limit-7]) continue;
        map[a] = limit-3;
        map[b] = limit-7;
        taken[limit-3] = taken[limit-7] = 1;
    }
    for (unsigned i = 1; i < im->count && !taken[limit-2]; ++i) {
        const ScalarOp *q = ops+i;
        if (q->kind == 'r' && q[-1].kind == 'F' && input_from(q-1,1,q->a,0) &&
            pool_word(im,q[-1].addend) && !map[q[-1].addend.word]) {
            map[q[-1].addend.word] = limit-2;
            taken[limit-2] = 1;
        }
    }
    /* A scalar factor shared by three interpolation MADs can occupy
     * adjacent odd/even lanes for the two ports of the fused subtract. */
    if (limit >= begin+10 && !taken[limit-9] && !taken[limit-8]) {
        int available = 0;
        for (unsigned j = begin; j < limit; ++j) available += !taken[j];
        for (unsigned j = 6; j < im->literal_count+6; ++j) available -= !map[j];
        for (unsigned i = 4; available > 0 && i+3 <= im->count; ++i) {
            const ScalarOp *q = ops+i;
            if (q[-4].kind != '-' || q[-4].b.bank != SA || q[-4].b.word != 1 ||
                q->kind != 'F' || q[1].kind != 'F' || q[2].kind != 'F' ||
                !input_from(q-4,4,q->a,0) || !input_from(q-4,5,q[1].a,0) ||
                !input_from(q-4,6,q[2].a,0) || !splat_b(q) || !pool_word(im,q->b) ||
                map[q->b.word]) continue;
            map[q->b.word] = limit-9;
            taken[limit-9] = taken[limit-8] = 1;
            table[limit-8] = im->literals[q->b.word-6];
            break;
        }
    }
    /* Fill odd lanes beside test thresholds with the bias of a
     * weighted RGB sum and its subsequent scalar multipliers. */
    unsigned slot = 0;
    for (unsigned i = 0; limit >= begin+6 && i+3 <= im->count; ++i) {
        const ScalarOp *q = ops+i;
        if (!triplet(q,0,'F',-1,-1)) continue;
        if (!slot && pool_word(im,q->addend) && same_source(q->addend,q[1].addend) &&
            same_source(q->addend,q[2].addend) && !map[q->addend.word] && !taken[begin+5]) {
            map[q->addend.word] = begin+5;
            taken[begin+5] = 1;
            slot = begin+1;
        } else if (slot && splat_b(q) && pool_word(im,q->b) && !map[q->b.word] && !taken[slot]) {
            map[q->b.word] = slot;
            taken[slot] = 1;
            if (slot == begin+3) break;
            slot += 2;
        }
    }
    unsigned free_slot = begin;
    for (unsigned j = 6; j < im->literal_count+6; ++j) {
        if (!map[j]) {
            while (free_slot < limit && taken[free_slot]) ++free_slot;
            if (free_slot == limit) return;
            map[j] = free_slot++;
        }
        table[map[j]] = im->literals[j-6];
    }
    for (unsigned i = 0; i < im->count; ++i) {
        ScalarOp *q = ops+i;
        Reg *sources[] = {&q->a,&q->b,&q->addend};
        for (unsigned k = 0; k < 3; ++k) {
            Reg *r = sources[k];
            if (r->bank == SA && r->word < limit && map[r->word]) r->word = map[r->word];
        }
    }
    im->project_slots = 1;
    im->one_word = map[1];
    im->head_literal = table[1];
    im->literal_count = limit-6;
    memcpy(im->literals,table+6,im->literal_count*sizeof *table);
}

/* Cluster a projected lighting pass by use. A three-word coefficient
 * supplies two early scalars and a later selector. Loading Z separately
 * keeps the projection rows and the initial RGB sum aligned without
 * aliasing any asynchronous load destinations. Return the direction
 * row to move for short returns, or zero for the ordinary layout. */
static unsigned lighting_order(const ScalarOp *ops, unsigned count, const unsigned *widths,
                          const unsigned *mad, const unsigned *order, unsigned n,
                          unsigned early, unsigned *sequence) {
    if (n < 14 || n >= 30 || early >= 30 || widths[early] != 3 ||
        widths[order[0]] != 4 || !mad[early]) return 0;
    unsigned ambient = 30, main_light = 30, half = 30, view = 30;
    unsigned rest[30], nr = 0, glossy[30], ng = 0;
    unsigned char product[30] = {0};
    for (unsigned i = 0; i < count; ++i) {
        const ScalarOp *s = ops+i;
        if (s->kind == '*' && s->b.bank == SA && s->b.word < 120 && !(s->b.word&3))
            product[s->b.word/4] = 1;
    }
    for (unsigned k = 1; k < n; ++k) {
        unsigned id = order[k];
        if (id == early) continue;
        if (widths[id] == 4 && mad[id]) {
            unsigned *v = product[id] ? &main_light : &half;
            if (*v != 30) return 0;
            *v = id;
        } else if (widths[id] != 3) return 0;
        else if (!mad[id]) {
            if (ambient != 30) return 0;
            ambient = id;
        } else if (view == 30) view = id;
        else {
            if (product[id]) glossy[ng++] = nr;
            rest[nr++] = id;
        }
    }
    if (ambient == 30 || main_light == 30 || half == 30 || view == 30 ||
        nr < 7 || !ng || glossy[0] < 3 || glossy[ng-1]+3 >= nr) return 0;
    /* Require two consecutive projection dots followed by a sample.
     * Other large uniform blocks retain the ordinary width ordering. */
    unsigned projection = mad[rest[nr-2]], second = mad[rest[nr-1]];
    if (second != projection+6 || second >= count) return 0;
    unsigned sample = second;
    while (sample < count && sample-second < 24 && ops[sample].kind != 's') ++sample;
    if (sample == count || ops[sample].kind != 's') return 0;
    /* A glossy light uses a direction, an RGB weight and a half vector.
     * Keep directions together, followed by weights and half vectors. */
    for (unsigned j = 1; j < ng; ++j)
        if (glossy[j] < glossy[j-1]+3) return 0;
    unsigned next[30], size = 0;
    next[size++] = order[0];
    next[size++] = early;
    next[size++] = rest[nr-2];
    next[size++] = view;
    next[size++] = rest[nr-1];
    next[size++] = half;
    /* When the loads fit in the shorter schedule, keep all glossy
     * directions together before the key color and direction. */
    unsigned front = ng == 2 && (n == 17 || n == 19) ? 2 : 1;
    for (unsigned j = 0; j < front; ++j) next[size++] = rest[glossy[j]-1];
    next[size++] = rest[0];
    unsigned direction = size;
    next[size++] = rest[1];
    for (unsigned j = front; j < ng; ++j) next[size++] = rest[glossy[j]-1];
    for (unsigned k = 0; k < 2; ++k)
        for (unsigned j = 0; j < ng; ++j) next[size++] = rest[glossy[j]+k];
    unsigned char assigned[30] = {0};
    for (unsigned j = 0; j < size; ++j) assigned[next[j]] = 1;
    for (unsigned j = nr; j-- > 0;)
        if (!assigned[rest[j]]) next[size++] = rest[j];
    next[size++] = main_light;
    next[size++] = ambient;
    if (size != n) return 0;
    memcpy(sequence,next,size*sizeof *next);
    return direction;
}

static void compact_fragment(Image *im) {
    ScalarOp ops[MAX_CODE] = {0};
    unsigned char label[MAX_CODE] = {0}, group[120] = {0};
    for (unsigned i = 0; i < im->count; ++i) {
        ScalarOp *op = &ops[i];
        if (!scalar_op(op,im->code[i],i,im->count)) return;
        if (op->dst + op->width > im->temps ||
            (op->a.bank == TEMP && op->a.word >= im->temps) ||
            (op->b.bank == TEMP && op->b.word >= im->temps)) return;
        if (op->kind == 's') group[op->dst] = 1;
    }
    /* Nested GLSL result assignments can branch to another unconditional
     * jump. Resolve these chains before computing labels and liveness.
     * scalar_op has already checked that all targets are forward. */
    for (unsigned i = im->count; i-- > 0;) {
        ScalarOp *op = &ops[i];
        if (!op->target) continue;
        if (ops[op->target].kind == 'j') op->target = ops[op->target].target;
        label[op->target] = 1;
    }

    /* Lower if (x < 0) x = 0 to a clamp. Match the scalar emitter's
     * complete comparison and assignment, never cross a branch entry. */
    for (unsigned i = 0; i+7 < im->count; ++i) {
        ScalarOp *q = ops+i;
        if (q[0].kind != 'c' || ((im->code[i] >> 15)&7) != 4 ||
            q[1].kind != 'm' || q[1].dst != 4 || q[1].a.bank != TEMP ||
            q[2].kind != 'm' || q[2].dst != 6 || q[2].a.bank != TEMP ||
            q[2].a.word != q[0].dst || im->code[i+3] != UINT64_C(0x4808868100038103) ||
            q[4].kind != '?' || q[4].target != i+7 || q[5].kind != 'c' ||
            im->code[i+5] != im->code[i] || q[6].kind != 'm' || q[6].a.bank != TEMP ||
            q[6].a.word != q[0].dst || q[6].dst != q[1].a.word) continue;
        unsigned j = 1;
        while (j < 7 && !label[i+j]) ++j;
        if (j != 7) continue;
        q[6].kind = 'M';
        q[6].a = q[1].a;
        for (j = 1; j <= 5; ++j) {
            q[j] = (ScalarOp){0};
            q[j].kind = 'x';
            q[j].a.bank = q[j].b.bank = q[j].addend.bank = SA;
        }
    }

    /* In the indirect layout SA1 is free between the default buffer
     * address and the sampler. Pool repeated F32 one constants there.
     * Use the last descriptor slot as a marker until SA remapping. */
    unsigned base = (6+im->literal_count+3u)&~3u;
    int indirect = im->uniforms >= 64 && !(im->uniforms%4) && im->uniforms+base <= 120;
    unsigned ones = 0;
    if (indirect) {
        for (unsigned i = 0; i < im->count; ++i)
            if (ops[i].kind == 'c' && ((im->code[i]>>15)&7) == 5) ++ones;
        if (ones >= 2) for (unsigned i = 0; i < im->count; ++i) {
            if (ops[i].kind != 'c' || ((im->code[i]>>15)&7) != 5) continue;
            ops[i].kind = 'm';
            ops[i].a = (Reg){SA,im->uniforms+3};
        }
    }

    /* Forward copies only inside a basic block. A write invalidates all
     * aliases of that word, including staged swizzled assignments. */
    Reg copy[120];
    for (unsigned i = 0; i < im->count; ++i) {
        ScalarOp *op = &ops[i];
        if (!i || label[i] || ops[i-1].target)
            for (unsigned j = 0; j < 120; ++j) copy[j] = (Reg){TEMP,j};
        if (op->kind != 's' && op->kind != 0) {
            if (op->a.bank == TEMP) op->a = copy[op->a.word];
            if (op->b.bank == TEMP) op->b = copy[op->b.word];
        }
        for (unsigned j = op->dst; j < op->dst+op->width; ++j) {
            for (unsigned k = 0; k < 120; ++k)
                if (copy[k].bank == TEMP && copy[k].word == j) copy[k] = (Reg){TEMP,k};
            copy[j] = (Reg){TEMP,j};
        }
        if (op->kind == 'm') copy[op->dst] = op->a;
    }

    /* VMAD2 takes a temporary or PA as source zero. Only contract
     * products whose operands are still available at the add. */
    for (unsigned i = 0; i < im->count; ++i) {
        ScalarOp *sum = &ops[i];
        if (sum->kind != '+' && sum->kind != '-') continue;
        for (unsigned side = 0; side < 2; ++side) {
            Reg product = side ? sum->b : sum->a, add = side ? sum->a : sum->b;
            if (product.bank != TEMP || product.word < 8) continue;
            unsigned j = i;
            TempSet changed = {0};
            while (j && !label[j] && !ops[j-1].target) {
                ScalarOp *prev = &ops[--j];
                if (prev->dst <= product.word && product.word < prev->dst+prev->width) {
                    if (prev->kind != '*') break;
                    Reg a = prev->a, b = prev->b;
                    if (a.bank == SA) { Reg t = a; a = b; b = t; }
                    if ((a.bank != TEMP && a.bank != PA) ||
                        (a.bank == TEMP && live_word(changed,a.word)) ||
                        (b.bank == TEMP && live_word(changed,b.word))) break;
                    /* If the sum is not the only use, DCE keeps the product.
                     * Do not contract across a read of that same word. */
                    if ((add.bank == TEMP && add.word == product.word) ||
                        (a.bank == TEMP && a.word == product.word) ||
                        (b.bank == TEMP && b.word == product.word)) break;
                    sum->kind = sum->kind == '+' ? 'F' : side ? 'D' : 'N';
                    sum->a = a;
                    sum->b = b;
                    sum->addend = add;
                    break;
                }
                if ((prev->a.bank == TEMP && prev->a.word == product.word) ||
                    (prev->b.bank == TEMP && prev->b.word == product.word) ||
                    (prev->addend.bank == TEMP && prev->addend.word == product.word)) break;
                for (unsigned k = 0; k < prev->width; ++k) mark_word(&changed,prev->dst+k);
            }
            if (sum->kind != '+' && sum->kind != '-') break;
        }
    }

    /* Forward branches form a DAG. Compute exact live-in sets in one
     * reverse traversal, preserving the final pack's four sources. */
    TempSet live[MAX_CODE+1] = {0}, conflicts[120] = {0};
    live[im->count].bits[0] = 15;
    for (unsigned i = im->count; i-- > 0;) {
        ScalarOp *op = &ops[i];
        TempSet out = live[i+1];
        if (op->kind == 'j') out = live[op->target];
        if (op->kind == '?') merge_words(&out,live[op->target]);
        if (op->width == 1 && !live_word(out,op->dst)) {
            op->kind = 'x';
            live[i] = out;
            continue;
        }
        live[i] = out;
        for (unsigned j = op->dst; j < op->dst+op->width; ++j) {
            merge_words(&conflicts[j],out);
            live[i].bits[j/32] &= ~(1u << (j%32));
        }
        if (op->a.bank == TEMP) mark_word(&live[i],op->a.word);
        if (op->b.bank == TEMP) mark_word(&live[i],op->b.word);
        if (op->addend.bank == TEMP) mark_word(&live[i],op->addend.word);
    }

    /* Reserve the ABI scratch words. Allocate four aligned adjacent words
     * per SMP before placing ordinary scalars into the gaps. */
    unsigned reg[120], high = 8;
    for (unsigned i = 0; i < 120; ++i) reg[i] = i < 8 ? i : 120;
    /* Prefer aligned RGB assignments at control-flow joins. These names
     * remain fixed across blocks, so individual lane coloring loses pairs. */
    unsigned char rgb[120] = {0};
    for (unsigned i = 0; i+2 < im->count; ++i) {
        ScalarOp *q = ops+i;
        if (q[0].kind == 'm' && q[1].kind == 'm' && q[2].kind == 'm' &&
            q[0].dst >= 8 && q[1].dst == q[0].dst+1 && q[2].dst == q[0].dst+2 &&
            !label[i+1] && !label[i+2]) rgb[q[0].dst] = 1;
    }
    for (unsigned pass = 0; pass < 3; ++pass) {
        for (unsigned i = 8; i < im->temps; ++i) {
            if (reg[i] != 120 || (!pass && !group[i])) continue;
            if (pass == 1 && (!rgb[i] || reg[i+1] != 120 || reg[i+2] != 120)) continue;
            unsigned width = pass == 0 ? 4 : pass == 1 ? 3 : 1;
            for (unsigned base = 8; base+width <= im->temps; base += pass == 1 ? 2 : width) {
                int free_range = 1;
                for (unsigned j = 8; j < im->temps; ++j) {
                    if (reg[j] < base || reg[j] >= base+width) continue;
                    unsigned other = i + reg[j]-base;
                    if (live_word(conflicts[j],other) || live_word(conflicts[other],j)) {
                        free_range = 0;
                        break;
                    }
                }
                if (!free_range) continue;
                for (unsigned j = 0; j < width; ++j) reg[i+j] = base+j;
                if (high < base+width) high = base+width;
                break;
            }
            if (pass != 1 && (reg[i] == 120 || high > im->temps)) return;
        }
    }

    /* Within each straight-line block, give a new definition a fresh
     * location. A move can alias its source until either value changes.
     * Pin the last definition of each live-out value to the graph coloring
     * so all incoming edges agree, even across nested conditionals. */
    unsigned dst[MAX_CODE], current[120], peak = 8;
    unsigned limit = im->temps;
    unsigned char reused[MAX_CODE] = {0};
    /* Physical words that still hold a previously evaluated expression
     * can be shared by local definitions. Never elide pinned writes. */
    typedef struct { unsigned a,b,c; char kind; } Expression;
    Expression expr[120];
    for (unsigned start = 0; start < im->count;) {
        unsigned value[120];
        memset(expr,0,sizeof expr);
        for (unsigned j = 0; j < 120; ++j) value[j] = j;
        unsigned end = start+1;
        while (end < im->count && !label[end] && !ops[end-1].target) ++end;
        TempSet reserved = {{255,0,0,0}};
        unsigned last[120] = {0}, keep[120] = {0};
        for (unsigned i = start; i < end; ++i) {
            if (ops[i].kind == 'x') continue;
            for (unsigned j = 0; j < ops[i].width; ++j) last[ops[i].dst+j] = i;
        }
        TempSet out = end == im->count ? live[end] :
            ops[end-1].target ? live[end-1] : live[end];
        for (unsigned j = 0; j < im->temps; ++j) {
            current[j] = reg[j];
            if (live_word(out,j)) {
                unsigned def = last[j];
                if (ops[def].width == 4) {
                    for (unsigned k = 0; k < 4; ++k) mark_word(&reserved,reg[ops[def].dst]+k);
                } else mark_word(&reserved,reg[j]);
            }
        }
        for (unsigned i = start; i < end; ++i) {
            ScalarOp *op = &ops[i];
            unsigned n = op->dst, w = op->width;
            if (!w || op->kind == 'x') continue;
            int pinned = n < 8;
            for (unsigned j = n; j < n+w; ++j)
                if (live_word(out,j) && last[j] == i) pinned = 1;
            unsigned base = reg[n];
            Reg inputs[] = {op->a,op->b,op->addend};
            unsigned ids[3];
            for (unsigned k = 0; k < 3; ++k) {
                Reg r = inputs[k];
                ids[k] = r.bank == TEMP ? value[current[r.word]] : r.bank*128+r.word;
            }
            int pure = op->kind == '+' || op->kind == '-' || op->kind == '*' ||
                       op->kind == 'F' || op->kind == 'D' || op->kind == 'N';
            Expression key = {ids[0],ids[1],ids[2],pure ? op->kind : 0};
            if (!pinned && pure) {
                for (unsigned j = 8; j < peak; ++j) {
                    if (expr[j].kind == key.kind && expr[j].a == key.a &&
                        expr[j].b == key.b && expr[j].c == key.c && !live_word(reserved,j)) {
                        base = j;
                        reused[i] = 1;
                        break;
                    }
                }
            }
            if (!pinned && !reused[i]) {
                TempSet taken = reserved;
                for (unsigned j = 8; j < peak; ++j)
                    if (keep[j] > i) mark_word(&taken,j);
                for (unsigned j = 8; j < im->temps; ++j)
                    if ((j < n || j >= n+w) && live_word(live[i+1],j))
                        mark_word(&taken,current[j]);
                if (op->kind == 'm' && op->a.bank == TEMP &&
                    !live_word(reserved,current[op->a.word])) base = current[op->a.word];
                else if (pure && i > start && op->kind == ops[i-1].kind &&
                         op->dst == ops[i-1].dst+1 && !(dst[i-1]&1) &&
                         dst[i-1]+1 < limit && !live_word(taken,dst[i-1]+1)) {
                    base = dst[i-1]+1;
                } else if (pure && i+1 < end && op->kind == ops[i+1].kind &&
                           op->dst+1 == ops[i+1].dst) {
                    for (base = 8; base+1 < limit; base += 2)
                        if (!live_word(taken,base) && !live_word(taken,base+1)) break;
                    if (base+1 >= limit)
                        for (base = 8; base < limit && live_word(taken,base); ++base) {}
                } else for (base = 8; base+w <= limit; base += w) {
                    unsigned j = 0;
                    while (j < w && !live_word(taken,base+j)) ++j;
                    if (j == w) break;
                }
            }
            if (base+w > limit) { peak = 121; break; }
            if (!reused[i]) {
                for (unsigned j = 0; j < w; ++j) {
                    value[base+j] = op->kind == 'm' ? ids[0] : 512+4*i+j;
                    expr[base+j] = key;
                }
            }
            /* Keep a repeated binary result available until its last
             * identical use in this block. Stop at any input rewrite. */
            if (!pinned && (op->kind == '-' || op->kind == '*' || op->kind == '+')) {
                for (unsigned j = i+1; j < end; ++j) {
                    ScalarOp *s = ops+j;
                    if (s->kind == 'x') continue;
                    if (s->kind == op->kind && s->a.bank == op->a.bank && s->b.bank == op->b.bank &&
                        s->a.word == op->a.word && s->b.word == op->b.word) keep[base] = j;
                    if ((op->a.bank == TEMP && op->a.word >= s->dst && op->a.word < s->dst+s->width) ||
                        (op->b.bank == TEMP && op->b.word >= s->dst && op->b.word < s->dst+s->width)) break;
                }
            }
            dst[i] = base;
            for (unsigned j = 0; j < w; ++j) current[n+j] = base+j;
            if (base+w > peak) peak = base+w;
        }
        if (peak > limit) break;
        start = end;
    }

    if (indirect) {
        /* Gather live lanes in first-use order, then place full vectors
         * before short vectors so XY pairs stay aligned where possible. */
        unsigned widths[30] = {0}, order[30], slots[30] = {0}, used = 0;
        unsigned first_mad[30] = {0};
        for (unsigned i = 0; i < im->count; ++i) {
            const ScalarOp *op = ops+i;
            if (op->kind == 'x') continue;
            Reg src[] = {op->a,op->b,op->addend};
            unsigned inputs = op->kind == 'F' || op->kind == 'N' || op->kind == 'D' ? 3 :
                op->kind == '+' || op->kind == '-' || op->kind == '*' ? 2 :
                op->kind == 'm' || op->kind == 'r' || op->kind == 'M' ? 1 : 0;
            for (unsigned j = 0; j < inputs; ++j) {
                if (src[j].bank != SA || src[j].word >= im->uniforms) continue;
                unsigned id = src[j].word/4, width = src[j].word%4+1;
                if (!widths[id]) order[used++] = id;
                if (op->kind == 'F' && j == 1 && !first_mad[id]) first_mad[id] = i+1;
                if (widths[id] < width) widths[id] = width;
            }
        }
        if (!used) return;
        im->literal_one = ones >= 2;
        im->one_word = 1;
        im->head_literal = 0x3f800000u;
        /* Reserve up to two aligned XY offset literals for dependent
         * samples. Leave room for the largest secondary mask chain. */
        unsigned words = 0, offsets = 0;
        for (unsigned j = 0; j < used; ++j) words += widths[order[j]];
        for (unsigned i = 0; i < im->count && offsets < 2; ++i)
            if (ops[i].kind == '+' && ops[i].a.bank == PA && ops[i].a.word == 1 &&
                ops[i].b.bank == SA && ops[i].b.word >= im->uniforms+4) ++offsets;
        unsigned expanded = (6+im->literal_count+1u)&~1u;
        expanded = (expanded+2*offsets+3u)&~3u;
        if (expanded+words+12 <= 120) base = expanded;
        /* Keep the first full input at an eight-word boundary when
         * possible. Place the first vector MAD coefficient immediately
         * after it, ahead of inputs used only by shorter paths. */
        unsigned aligned = (base+7u)&~7u;
        if (aligned+words+12 <= 120) base = aligned;
        unsigned early = 30;
        if (widths[order[0]] == 4) {
            for (unsigned k = 1; k < used; ++k) {
                unsigned id = order[k];
                if (widths[id] >= 3 && first_mad[id] &&
                    (early == 30 || first_mad[id] < first_mad[early])) early = id;
            }
        }
        /* Pair an odd-width coefficient with another short record so
         * later four-word inputs still support aligned XY operations. */
        unsigned mate = 30;
        if (early < 30 && (widths[early]&1)) {
            for (unsigned k = 1; k < used; ++k) {
                unsigned id = order[k];
                if (id != early && (widths[id]&1)) { mate = id; break; }
            }
            if (mate == 30) early = 30;
        }
        im->uniform_base = base;
        unsigned sequence[30], n = 0;
        if (early < 30) {
            sequence[n++] = order[0];
            sequence[n++] = early;
            if (mate < 30) sequence[n++] = mate;
        }
        for (unsigned width = 4; width; --width) {
            for (unsigned k = early < 30; k < used; ++k) {
                unsigned id = order[k];
                if (widths[id] == width && id != early && id != mate) sequence[n++] = id;
            }
        }
        unsigned direction = lighting_order(ops,im->count,widths,first_mad,order,n,early,sequence);
        if (direction) widths[early] = 2;
        for (unsigned k = 0; k < n; ++k) {
            unsigned id = sequence[k];
            slots[id] = base+im->loaded_words;
            im->loads[k].offset = id*4;
            im->loads[k].width = widths[id];
            im->loads[k].dst = slots[id];
            im->loaded_words += widths[id];
        }
        unsigned selector = base+im->loaded_words;
        if (direction) {
            /* Move the selector into the first full batch so its
             * counter has drained before the mask calculations. */
            unsigned slot = 2+LOAD_BATCH-1;
            im->direction_row = direction == slot ? n : direction;
            im->loads[n++] = im->loads[slot];
            im->loads[slot].offset = early*4+2;
            im->loads[slot].width = 1;
            im->loads[slot].dst = selector;
            ++im->loaded_words;
            im->load_prefix = 2;
        }
        im->load_count = n;
        im->loaded_words = (im->loaded_words+1u)&~1u;
        for (unsigned i = 0; i < im->count; ++i) {
            ScalarOp *op = ops+i;
            Reg *src[] = {&op->a,&op->b,&op->addend};
            for (unsigned j = 0; j < 3; ++j) {
                Reg *r = src[j];
                if (direction && r->bank == SA && r->word == early*4+2)
                    r->word = selector;
                else if (r->bank == SA)
                    r->word = r->word < im->uniforms ? slots[r->word/4]+r->word%4 :
                              r->word == im->uniforms+3 ? 1 : 2+r->word-im->uniforms;
            }
            if (op->kind == 's')
                im->code[i] = (im->code[i] & ~(UINT64_C(63)<<7)) | (1u<<7);
        }
    }
    Compiler c = {0};
    c.image = im;
    ScalarOp issued[MAX_CODE];
    unsigned count = im->count, pc[MAX_CODE+1];
    im->count = 0;
    im->temps = peak > limit ? high : peak;
    for (unsigned i = 0; i < count; ++i) {
        ScalarOp op = ops[i];
        uint64_t w = im->code[i];
        pc[i] = im->count;
        if (!i || label[i] || ops[i-1].target) memcpy(current,reg,sizeof reg);
        if (op.kind == 'x') continue;
        if (op.a.bank == TEMP) op.a.word = current[op.a.word];
        if (op.b.bank == TEMP) op.b.word = current[op.b.word];
        if (op.addend.bank == TEMP) op.addend.word = current[op.addend.word];
        Reg d = {TEMP,peak <= limit && op.width ? dst[i] : reg[op.dst]};
        for (unsigned j = 0; j < op.width; ++j) current[op.dst+j] = d.word+j;
        if (peak <= limit && reused[i]) continue;
        if (op.kind == 'm' && op.a.bank == TEMP && op.a.word == d.word) continue;
        issued[im->count] = op;
        issued[im->count].dst = d.word;
        im->code[im->count++] = w;
    }
    if (indirect) arrange_literals(im,issued);
    unsigned remaining = im->count;
    im->count = 0;
    for (unsigned i = 0; i < remaining; ++i) {
        ScalarOp op = issued[i];
        Reg d = {TEMP,op.dst};
        uint64_t w = im->code[i];
        switch (op.kind) {
        case 'm':
            move(&c,d,op.a);
            break;
        case '+': case '-': case '*': alu(&c,d,op.kind,op.a,op.b); break;
        case 'M':
            instruction(&c,UINT64_C(0x0880000000126000) |
                        (UINT64_C(1)<<(39+(d.word&1))) | (d.word/2<<22) |
                        ((uint64_t)(op.a.word&1)<<44) | ((uint64_t)op.a.bank<<28) | op.a.word/2);
            break;
        case 'F': case 'N': case 'D':
            instruction(&c,UINT64_C(0x0080000000000000) |
                        (UINT64_C(1)<<(39+(d.word&1))) | (d.word/2<<22) |
                        ((uint64_t)(op.a.bank==PA)<<34) | ((uint64_t)op.b.bank<<30) |
                        ((uint64_t)op.addend.bank<<28) | ((uint64_t)(op.kind=='N')<<37) |
                        ((uint64_t)(op.kind=='D')<<35) | ((uint64_t)(op.addend.word&1)<<45) |
                        ((op.a.word&1)<<18) | ((op.b.word&1)<<20) |
                        (op.a.word/2<<12) | (op.b.word/2<<6) | op.addend.word/2);
            break;
        case 'r':
            instruction(&c,(w & (UINT64_C(1)<<41)) | UINT64_C(0x3080000000400001) | ((uint64_t)(op.a.word&1)<<35) |
                        ((uint64_t)op.a.bank<<30) | (op.a.word/2<<7));
            break;
        case 'c':
            instruction(&c,(w & ~((UINT64_C(3)<<39) | (UINT64_C(63)<<22))) |
                        (UINT64_C(1)<<(39+(d.word&1))) | (d.word/2<<22));
            break;
        case 's': instruction(&c,(w & ~(UINT64_C(127)<<21)) | (d.word<<21)); break;
        default: instruction(&c,w); break;
        }
    }
    for (unsigned i = 0; i < count; ++i) if (ops[i].target) {
        im->code[pc[i]] &= ~UINT64_C(0xfffff);
        issued[pc[i]].target = pc[ops[i].target];
    }
    if (!schedule_refraction(im,issued)) schedule_vectors(im,issued,pc,label,live);
}
