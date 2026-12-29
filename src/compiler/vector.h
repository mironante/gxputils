/* F32 scalar forms shared by color, refraction and lighting. Operands
 * use physical word addresses. Internal i0..i2 alias pairs 60..62. */
static uint64_t f32_dst(unsigned word) {
    return (word/2<<22) | (UINT64_C(1)<<(39+(word&1)));
}

static uint64_t f32_mul(unsigned dst, unsigned a, unsigned b) {
    return UINT64_C(0x0880080000000000) | f32_dst(dst) | (a/2<<6) | b/2 |
           ((a&1) ? UINT64_C(0x0004000000248000) : 0) | ((uint64_t)(b&1)<<44);
}

/* MAD with two register inputs and a register or SA addend. */
static uint64_t f32_mad(unsigned dst, unsigned a, unsigned b, Reg c) {
    return UINT64_C(0x0080080000000000) | f32_dst(dst) | (a/2<<12) | ((a&1)<<18) |
           (b/2<<6) | ((b&1)<<20) | c.word/2 | ((uint64_t)(c.word&1)<<45) |
           ((uint64_t)c.bank<<28);
}

static uint64_t f32_scale(unsigned dst, unsigned internal, unsigned factor) {
    return UINT64_C(0x18e1880000018000) | f32_dst(dst) | (internal<<28) |
           ((factor&1)<<6) | factor/2;
}

/* Final scheduling uses physical word numbers. Do not pair across branch
 * targets or when a second lane needs the result of the first lane. */
static int adjacent(Reg x, Reg y) {
    return x.bank == y.bank && y.word == x.word+1;
}

static int paired_input(Reg x, Reg y, unsigned dst, unsigned bit, uint64_t *word) {
    if (x.bank != y.bank || (y.bank == TEMP && y.word == dst)) return 0;
    if (x.word == y.word) return 1;
    if ((x.word&1) || !adjacent(x,y)) return 0;
    *word |= UINT64_C(1)<<bit;
    return 1;
}

static int pack_xy(const ScalarOp *x, uint64_t *word) {
    const ScalarOp *y = x+1;
    if (x->kind != y->kind || (x->dst&1) || y->dst != x->dst+1) return 0;
    uint64_t w = *word;
    switch (x->kind) {
    case 'm':
        if (!paired_input(x->a,y->a,x->dst,37,&w)) return 0;
        w |= 1u<<25;
        break;
    case '*': case '+': case '-':
        if (!paired_input(x->a,y->a,x->dst,18,&w) ||
            !paired_input(x->b,y->b,x->dst,46,&w)) return 0;
        if (x->a.word != y->a.word) w |= UINT64_C(0x0024000400000000);
        w |= UINT64_C(1)<<40;
        break;
    case 'F': case 'N': case 'D':
        if (!paired_input(x->a,y->a,x->dst,53,&w) ||
            !paired_input(x->b,y->b,x->dst,44,&w) ||
            !paired_input(x->addend,y->addend,x->dst,47,&w)) return 0;
        w |= UINT64_C(1)<<40;
        break;
    default: return 0;
    }
    *word = w;
    return 1;
}

/* The scalar reduction is y*Y, x*X+acc, z*Z+acc. All partial results
 * must die in the accumulator. Neither input may alias that word. */
static int dot_chain(const ScalarOp *q) {
    if (q[0].kind != '*' || q[1].kind != 'F' || q[2].kind != 'F' ||
        q[0].dst != q[1].dst || q[0].dst != q[2].dst ||
        q[1].a.bank != TEMP || q[1].b.bank != SA ||
        !adjacent(q[1].a,q[0].a) || !adjacent(q[0].a,q[2].a) ||
        !adjacent(q[1].b,q[0].b) || !adjacent(q[0].b,q[2].b)) return 0;
    for (unsigned j = 1; j < 3; ++j)
        if (q[j].addend.bank != TEMP || q[j].addend.word != q[0].dst) return 0;
    return q[0].dst < q[1].a.word || q[0].dst > q[2].a.word;
}

static uint64_t pack_xyz(Reg a, unsigned internal) {
    unsigned even = a.word & ~1u;
    return (a.word&1 ? UINT64_C(0x40c00d9c0f82c001) : UINT64_C(0x40c00d9c0f818000)) |
           ((uint64_t)a.bank<<30) | ((uint64_t)a.bank<<28) |
           (internal<<21) | (even<<7) | (even+2);
}

static uint64_t dot_xyz(unsigned dst, Reg a, unsigned internal) {
    return (a.word&1 ? UINT64_C(0x1881880000123440) : UINT64_C(0x188188000011a200)) |
           ((uint64_t)a.bank<<30) | (internal<<28) | (dst/2<<22) |
           (UINT64_C(1)<<(39+(dst&1))) | a.word/2;
}

/* The instruction preceding an internal-register producer protects the
 * producer/consumer boundary. Do not change the opcode bits of other forms. */
static int protect_internal(uint64_t *w) {
    switch (*w >> 59) {
    case 0: case 1: case 3: case 6: case 7:
        *w |= UINT64_C(1)<<43;
        return 1;
    case 8:
        *w |= UINT64_C(1)<<54;
        return 1;
    default: return 0;
    }
}

/* A terminal chain of uniform-controlled RGB replacements can keep the
 * result in i0. i1 holds a replicated mask and i2 the candidate color.
 * Preserve the original code if any other edge enters the chain. */
static unsigned select_chain(const Image *im, const ScalarOp *ops, unsigned i) {
    unsigned left = im->count-i;
    if (!im->uniform_base || left < 22 || (left-8)%7) return 0;
    unsigned n = (left-8)/7, base = im->uniform_base+im->loaded_words;
    if (n > 6 || base+n > 120) return 0;
    const ScalarOp *q = ops+i, *ret = q+3+7*n;
    if (ret[3].kind != 'm' || ret[3].dst != 3 || ret[3].a.bank != SA ||
        im->code[im->count-1] != PACK_RESULT) return 0;
    for (unsigned j = 0; j < i; ++j)
        if (ops[j].target >= i && ops[j].target < im->count-1) return 0;
    for (unsigned j = 0; j < 3; ++j) {
        if (q[j].dst < 8 || ret[j].kind != 'm' || ret[j].dst != j ||
            ret[j].a.bank != TEMP || ret[j].a.word != q[j].dst) return 0;
        for (unsigned k = 0; k < j; ++k) if (q[k].dst == q[j].dst) return 0;
    }
    for (unsigned k = 0; k <= n; ++k) {
        const ScalarOp *m = q+7*k;
        if (k && (m[-4].kind != 'm' || m[-4].dst != 4 || m[-4].a.bank != SA ||
                  m[-4].a.word != q[3].a.word || m[-3].kind != 'm' ||
                  m[-3].dst != 6 || m[-3].a.bank != SA ||
                  im->code[i+7*k-2] != UINT64_C(0x48088a8100038103) ||
                  m[-1].kind != '?' || m[-1].target != i+7*k+3)) return 0;
        for (unsigned j = 0; j < 3; ++j) {
            if (m[j].kind != 'm' || m[j].dst != q[j].dst || m[j].a.bank != TEMP ||
                m[j].a.word < 8) return 0;
            for (unsigned t = 0; t < 3; ++t) if (m[j].a.word == q[t].dst) return 0;
        }
    }
    return n;
}

static uint64_t broadcast(unsigned dst, unsigned bank, unsigned word, unsigned mask) {
    return UINT64_C(0x38800d0000000000) | ((uint64_t)bank<<30) |
           ((uint64_t)(word&1)<<35) | (mask<<24) | ((60+dst)<<18) | (word/2<<6);
}

static unsigned load_rgb(uint64_t *code, const ScalarOp *m, unsigned dst) {
    unsigned x = m[0].a.word;
    if (x == m[1].a.word && x == m[2].a.word) {
        code[0] = broadcast(dst,TEMP,x,7);
        return 1;
    }
    /* VPCK can read two disjoint register pairs for RGB. */
    if (!(x&1) && m[1].a.word == x+1 && !(m[2].a.word&1)) {
        code[0] = UINT64_C(0x40c00d9c0f818000) | (dst<<21) | (x<<7) | m[2].a.word;
        return 1;
    }
    if (adjacent(m[0].a,m[1].a) && adjacent(m[1].a,m[2].a)) {
        code[0] = pack_xyz(m[0].a,dst);
        return 1;
    }
    for (unsigned j = 0; j < 3; ++j)
        code[j] = broadcast(dst,TEMP,m[j].a.word,1u<<j);
    return 3;
}

static uint64_t *store_mask(uint64_t *sec, uint64_t test, unsigned mask, unsigned last) {
    *sec++ = last ? test & ~(UINT64_C(1)<<21) : test;
    uint64_t src = last ? UINT64_C(0x3880050200000f00) : UINT64_C(0x38800d0200000f40);
    *sec++ = src | (UINT64_C(4)<<35) | (3u<<24) | (mask/2<<18);
    *sec++ = src | (UINT64_C(2)<<35) | (1u<<24) | ((mask/2+1)<<18);
    return sec;
}

static unsigned emit_selects(Image *im, unsigned out, const ScalarOp *q, unsigned n, int mask_ready) {
    unsigned base = im->uniform_base+im->loaded_words;
    uint64_t *sec = im->predicates;
    /* Secondary PA reads address the loaded SA block. Reuse the same
     * left operand and issue comparisons in source order after WDF. */
    if (!im->projection_pack) *sec++ = NOP_NOSCHED;
    *sec++ = broadcast(0,PA,q[3].a.word,7);
    if (mask_ready != 2) out += load_rgb(im->code+out,q,0);
    for (unsigned k = 0; k < n; ++k) {
        unsigned rhs = q[4+7*k].a.word;
        unsigned mask = im->mask_offset ? base+4*(n-1-k) : base+k;
        unsigned last = k+1 == n;
        uint64_t test;
        if (rhs >= 6 && rhs-6 < im->literal_count && im->literals[rhs-6] == 0x3f000000u) {
            test = UINT64_C(0x78c1caa01fb3be0c); /* F32 half in c12 */
        } else if (rhs&1) {
            *sec++ = broadcast(2,PA,rhs,7);
            test = UINT64_C(0x78c0caa00fb3be7e);
        } else test = UINT64_C(0x78c0caa02fb3be00) | rhs/2;
        const ScalarOp *m = q+7*(k+1);
        int swap = im->mask_offset && k && !last &&
                   m->a.word == m[1].a.word && m->a.word == m[2].a.word;
        if (im->mask_offset) {
            /* Reuse i0 after the last comparison. Store XY and Z in
             * reverse order so the first predicate can issue with FRCP. */
            sec = store_mask(sec,test,mask,last);
            if (swap) out += load_rgb(im->code+out,m,1);
            if (k || !mask_ready) im->code[out++] = pack_xyz((Reg){SA,mask},swap ? 2 : 1);
        } else {
            *sec++ = test;
            *sec++ = UINT64_C(0x38800d0200000f40) | (1u<<(24+(mask&1))) | (mask/2<<18);
            if (k || !mask_ready) im->code[out++] = broadcast(1,SA,mask,7);
        }
        if (!swap) out += load_rgb(im->code+out,m,2);
        im->code[out++] = swap ? UINT64_C(0x38804da007f3ef7c) : UINT64_C(0x38804da007f3dfbc);
    }
    if (im->projection_pack) *sec++ = im->projection_pack;
    im->predicate_count = (unsigned)(sec-im->predicates);
    unsigned slot = im->load_prefix+LOAD_BATCH-1;
    if (im->load_prefix && im->load_count > im->load_prefix+2*LOAD_BATCH &&
        im->loads[slot].dst == q[3].a.word && im->predicate_count <= 23) {
        im->overlap_masks = 1;
        for (unsigned k = 0; k < n; ++k)
            if (q[4+7*k].a.word >= im->uniform_base) im->overlap_masks = 0;
    }
    im->mask_words = im->mask_offset ? 4*n+2*(im->projection_pack != 0) : (n+1u)&~1u;
    im->code[out++] = UINT64_C(0x38800d2003000f00); /* r0.xy = i0.xy */
    im->code[out++] = UINT64_C(0x3880051001040f00); /* r2.x = i0.z */
    return out;
}

static int reads_temp(const ScalarOp *op, unsigned r) {
    return (op->a.bank == TEMP && op->a.word == r) ||
           (op->b.bank == TEMP && op->b.word == r) ||
           (op->addend.bank == TEMP && op->addend.word == r);
}

static void physical_liveness(const Image *im, const ScalarOp *ops, TempSet *live,
                              unsigned deferred, const TempSet *weights) {
    live[im->count] = (TempSet){{15,0,0,0}};
    for (unsigned i = im->count; i-- > 0;) {
        const ScalarOp *op = ops+i;
        TempSet set = live[i+1];
        if (op->kind == 'x') { live[i] = set; continue; }
        if (op->kind == 'j') set = live[op->target];
        if (op->kind == '?') merge_words(&set,live[op->target]);
        for (unsigned r = op->dst; r < op->dst+op->width; ++r)
            set.bits[r/32] &= ~(1u << (r%32));
        if (weights && i >= deferred && i < deferred+3) {
            if (i == deferred) merge_words(&set,*weights);
            live[i] = set;
            continue;
        }
        if (op->a.bank == TEMP) mark_word(&set,op->a.word);
        if (op->b.bank == TEMP) mark_word(&set,op->b.word);
        if (op->addend.bank == TEMP) mark_word(&set,op->addend.word);
        live[i] = set;
    }
}

/* Retarget an arithmetic result directly into the final assignment. The
 * source must die at the move, and the destination must be untouched
 * between the producer and the assignment. Keep the terminal select
 * pattern intact for the secondary predicate pass. */
static void forward_destinations(Image *im, ScalarOp *ops, unsigned end,
                                 const unsigned char *label, TempSet *live) {
    physical_liveness(im,ops,live,0,NULL);
    for (unsigned i = 1; i < end; ++i) {
        ScalarOp *move = ops+i;
        unsigned d = move->dst, r = move->a.word;
        if (move->kind != 'm' || move->a.bank != TEMP || (d >= 4 && d < 8) || r < 8 ||
            live_word(live[i+1],r)) continue;
        unsigned j = i;
        while (j && !label[j]) {
            ScalarOp *def = ops+--j;
            if (def->kind == 'x') continue;
            if (def->target || def->width != 1) break;
            if (def->dst == r) {
                if (j >= 2 && dot_chain(ops+j-2)) break;
                if (d < 4 && def->kind != '*') break;
                if (def->kind != '+' && def->kind != '-' && def->kind != '*' &&
                    def->kind != 'F' && def->kind != 'D' && def->kind != 'N') break;
                im->code[j] &= ~((UINT64_C(63)<<22) | (UINT64_C(3)<<39));
                im->code[j] |= (d/2<<22) | (UINT64_C(1)<<(39+(d&1)));
                def->dst = d;
                move->kind = 'x';
                break;
            }
            if (def->dst == d || reads_temp(def,d) || reads_temp(def,r)) break;
        }
    }
}

/* Reuse the last packed normal only over a short straight-line span of
 * scalar instructions. A new definition of any component invalidates it. */
static int reuse_xyz(Image *im, const ScalarOp *ops, const unsigned char *label,
                     unsigned start, unsigned i, unsigned first, unsigned out, unsigned word, unsigned r) {
    if (start > i || out-first > 20 || word != r) return 0;
    for (unsigned j = start; j < i; ++j) {
        if (label[j]) return 0;
        if (ops[j].kind == 'x') continue;
        if (ops[j].width != 1 || (ops[j].dst >= r && ops[j].dst < r+3)) return 0;
    }
    for (unsigned j = first; j < out; ++j)
        if (!protect_internal(&im->code[j])) return 0;
    return 1;
}

/* Overlap independent reciprocals before their multiplies. The scalar
 * emitter reserves r4..r7. No operand may consume a prior product. */
static unsigned divisions(const ScalarOp *q, unsigned span) {
    unsigned n = 0;
    while (n < 3 && 2*n+1 < span) {
        const ScalarOp *a = q+2*n, *m = a+1;
        if (a->kind != 'r' || m->kind != '*' || m->b.bank != TEMP || m->b.word != 4 ||
            m->dst < 8 || (a->a.bank == TEMP && a->a.word < 8) ||
            (m->a.bank == TEMP && m->a.word < 8)) break;
        for (unsigned j = 0; j < n; ++j)
            if (reads_temp(a,q[2*j+1].dst)) return n;
        ++n;
    }
    return n;
}

/* Issue an independent dot beside a reciprocal. Keep the denominator
 * and its reciprocal in i2.x, the vector in i0, and the early dot in
 * r6 until its clamp. Never move a read above a definition or a label. */
static unsigned reciprocal_dot(const Image *im, const ScalarOp *ops, unsigned i,
                               unsigned end, const unsigned char *label, const TempSet *live) {
    const ScalarOp *q = ops+i;
    if (i+7 > end || label[i] || q->kind != 'F' || q->dst < 8 ||
        q[1].kind != 'r' || (im->code[i+1] & (UINT64_C(1)<<41)) ||
        q[1].a.bank != TEMP || q[1].a.word != q->dst ||
        q[2].kind != '*' || q[2].dst != q->dst || q[2].b.bank != TEMP ||
        q[2].b.word != 4 || (q[2].a.bank == TEMP && q[2].a.word < 8) ||
        reads_temp(q+2,q->dst) || live_word(live[i+3],4)) return 0;
    TempSet changed = {0};
    for (unsigned j = i; j+3 < end && j-i <= 36; ++j) {
        const ScalarOp *d = ops+j;
        if (label[j] || d->target || reads_temp(d,6)) break;
        if (j >= i+3 && dot_chain(d)) {
            unsigned v = d[1].a.word;
            if (label[j+1] || label[j+2] || label[j+3] ||
                d[3].kind != 'M' || d[3].a.bank != TEMP || d[3].a.word != d->dst ||
                (d->dst != d[3].dst && live_word(live[j+4],d->dst)) ||
                live_word(live[j+4],6) || v < 8 ||
                live_word(changed,v) || live_word(changed,v+1) || live_word(changed,v+2)) break;
            return j;
        }
        if (d->kind == 'x') continue;
        if (d->width != 1 || d->dst == 6 || (j > i+2 && d->kind != '*' &&
            d->kind != '+' && d->kind != '-' && d->kind != 'F' && d->kind != 'm')) break;
        mark_word(&changed,d->dst);
    }
    return 0;
}

/* Fold the temporary UV pair into a single vector add, preserving the
 * original SMP destination and wait. The scalar results must be dead. */
static unsigned offset_literal(Image *im, const ScalarOp *q, const TempSet *live) {
    if (!im->uniform_base || q[0].kind != 'c' || q[1].kind != '+' || q[2].kind != '+' ||
        q[1].a.bank != PA || q[1].a.word || !adjacent(q[1].a,q[2].a) ||
        q[1].b.bank != TEMP || q[1].b.word != q[0].dst ||
        q[2].b.bank != SA || q[2].b.word < 6 || q[2].b.word-6 >= im->literal_count ||
        q[3].kind != 'm' || q[4].kind != 'm' || q[5].kind != 's' ||
        q[3].dst != 4 || q[4].dst != 5 || q[3].a.bank != TEMP || q[4].a.bank != TEMP ||
        q[3].a.word != q[1].dst || q[4].a.word != q[2].dst) return 0;
    for (unsigned j = 0; j < 3; ++j)
        if (q[j].dst < 8 || live_word(*live,q[j].dst)) return 0;
    uint32_t y = im->literals[q[2].b.word-6];
    for (unsigned j = im->one_word > 1 ? 4 : 0; j+1 < im->literal_count; j += 2)
        if (!im->literals[j] && im->literals[j+1] == y) return 6+j;
    unsigned j = (im->literal_count+1u)&~1u;
    if (6+j+2 > im->uniform_base) return 0;
    im->literals[j] = 0;
    im->literals[j+1] = y;
    im->literal_count = j+2;
    return 6+j;
}

/* Delay a chain of weighted uniform RGB additions until all the weights
 * are ready. Only the short final reduction needs internal registers.
 * Intermediate weights come from clamps which reuse one physical word.
 * Rename them into unused words, preserving the other uses of each clamp. */
typedef struct {
    unsigned at, count, first, uniform, bias, last, consume;
    uint64_t final_mad;
    TempSet weights;
    uint64_t code[20];
} ColorSum;

static int color_term(const ScalarOp *q, const ScalarOp *prev) {
    for (unsigned k = 0; k < 3; ++k) {
        const ScalarOp *s = q+k;
        if (s->kind != 'F' || s->a.bank != TEMP || s->a.word != q->a.word ||
            s->b.bank != SA || s->b.word != q->b.word+k || s->dst < 8 ||
            (prev ? s->addend.bank != TEMP || s->addend.word != prev[k].dst :
                    s->addend.bank != SA || s->addend.word != q->addend.word)) return 0;
        for (unsigned j = 0; j < k; ++j)
            if (q[j].dst == s->dst || reads_temp(s,q[j].dst)) return 0;
    }
    return 1;
}

static ColorSum delay_colors(Image *im, ScalarOp *ops, unsigned end,
                             const unsigned char *label, const TempSet *live) {
    ColorSum result = {0};
    for (unsigned i = 1; i+3 <= end; ++i) {
        if (!color_term(ops+i,NULL) || label[i] || label[i+1] || label[i+2]) continue;
        unsigned term[8] = {i}, n = 1, weight = 0;
        TempSet used = live[i];
        unsigned first = ops[i].a.word;
        for (unsigned j = i+3; j+3 <= end && n < 8; ++j) {
            ScalarOp *q = ops+j, *prev = ops+term[n-1];
            if (label[j] || q->target) break;
            if (!label[j+1] && !label[j+2] && color_term(q,prev)) {
                if (j == term[n-1]+3 || q[-1].kind != 'M' || q[-1].dst != q->a.word ||
                    (n > 1 && weight != q->a.word) || q->a.word == first) break;
                weight = q->a.word;
                unsigned k = 0;
                while (k < 3 && (prev[k].dst == q[k].dst ||
                       !live_word(live[j+3],prev[k].dst) ||
                       prev[k].dst == q[0].dst || prev[k].dst == q[1].dst ||
                       prev[k].dst == q[2].dst)) ++k;
                if (k < 3) break;
                term[n++] = j;
                j += 2;
                continue;
            }
            if (q->kind == 'x') continue;
            if (q->width != 1 || q->dst == first) break;
            unsigned k = 0;
            while (k < 3 && !reads_temp(q,prev[k].dst) && q->dst != prev[k].dst) ++k;
            if (k != 3) break;
            mark_word(&used,q->dst);
        }
        if (n < 4 || first < 8 || weight < 8) continue;
        unsigned last = term[n-1];
        if (live_word(live[last+3],weight)) continue;
        for (unsigned t = 0; t < n; ++t)
            for (unsigned k = 0; k < 3; ++k) mark_word(&used,ops[term[t]+k].dst);
        unsigned base;
        for (base = 8; base+n-1 <= im->temps; base += 2) {
            unsigned k = 0;
            while (k < n-1 && !live_word(used,base+k)) ++k;
            if (k == n-1) break;
        }
        if (base+n-1 > im->temps) continue;
        /* Verify the complete rename before changing the stream. */
        int safe = 1;
        for (unsigned t = 1; t < n; ++t) {
            unsigned stop = t+1 < n ? term[t+1] : last+3;
            for (unsigned j = term[t]+3; j < stop; ++j) {
                ScalarOp *s = ops+j;
                if (s->kind == 'x') continue;
                if ((s->dst == weight && j+1 != stop) ||
                    (reads_temp(s,weight) && ((s->kind != 'F' && s->kind != '*') ||
                     s->a.bank != TEMP || s->a.word != weight ||
                     (s->b.bank == TEMP && s->b.word == weight) ||
                     (s->addend.bank == TEMP && s->addend.word == weight)))) safe = 0;
            }
        }
        for (unsigned t = 0; t+1 < n; ++t)
            for (unsigned k = 0; k < 3; ++k)
                if (ops[term[t]+k].dst == first || ops[term[t]+k].dst == weight) safe = 0;
        if (!safe) continue;

        result.first = first;
        result.uniform = ops[i].b.word;
        result.bias = ops[i].addend.word;
        uint64_t *code = result.code;
        *code++ = broadcast(1,SA,ops[i].addend.word,7);
        *code++ = broadcast(2,TEMP,first,1);
        for (unsigned t = 0; t < n; ++t) {
            unsigned lane = t ? (t-1)%3 : 0;
            if (t && !lane) {
                unsigned r = base+t-1;
                *code++ = t+1 == n ? broadcast(2,TEMP,r,1) :
                          t+2 == n && !(r&1) ? UINT64_C(0x38800d2003f80000) | (r/2<<6) :
                          pack_xyz((Reg){TEMP,r},2);
            }
            unsigned u = ops[term[t]].b.word;
            if (t+1 < n) {
                *code++ = UINT64_C(0x18b18b80ef411100) | (lane<<18) | ((u&1)<<6) | u/2;
                continue;
            }
            result.last = (unsigned)(code-result.code);
            result.final_mad = UINT64_C(0x18b18b80ef411100) | (lane<<18) | ((u&1)<<6) | u/2;
            /* Write the last multiply-add straight to the consumer's
             * physical XY pair and Z word, without spilling i1 first. */
            for (unsigned k = 0; k < 3; ++k) {
                unsigned dst = ops[last+k].dst;
                unsigned pair = !k && !(dst&1) && ops[last+1].dst == dst+1;
                unsigned src = u+k;
                unsigned mask = pair ? 3u : 1u<<(dst&1);
                *code++ = UINT64_C(0x18b18800e0001000) | ((uint64_t)mask<<39) |
                          (dst/2<<22) | (lane<<18) | ((pair ? 4u : k)<<14) |
                          (((src&1)+(pair ? 4u : 0u))<<6) | src/2;
                k += pair;
            }
        }
        mark_word(&result.weights,first);
        for (unsigned t = 1; t < n; ++t) mark_word(&result.weights,base+t-1);
        result.at = last;
        result.count = (unsigned)(code-result.code);
        if (result.count > 3*n) return (ColorSum){0};
        for (unsigned t = 1; t < n; ++t) {
            unsigned r = base+t-1, clamp = term[t]-1;
            ops[clamp].dst = r;
            im->code[clamp] = (im->code[clamp] & ~((UINT64_C(63)<<22)|(UINT64_C(3)<<39))) |
                              (r/2<<22) | (UINT64_C(1)<<(39+(r&1)));
            for (unsigned j = term[t]+3; t+1 < n && j < term[t+1]; ++j) {
                ScalarOp *s = ops+j;
                if (s->kind == 'x' || !reads_temp(s,weight)) continue;
                s->a.word = r;
                if (s->kind == 'F')
                    im->code[j] = (im->code[j] & ~UINT64_C(0x7f000)) | (r/2<<12) | ((r&1)<<18);
                else
                    im->code[j] = (im->code[j] & ~UINT64_C(0x0004000000248fc0)) |
                                  (r/2<<6) | (r&1 ? UINT64_C(0x0004000000248000) : 0);
            }
        }
        for (unsigned t = 0; t+1 < n; ++t)
            for (unsigned k = 0; k < 3; ++k) ops[term[t]+k].kind = 'x';
        return result;
    }
    return result;
}

/* A straight-line RGB expression can stay in internal registers if all
 * intermediate values die here. Verify each edge against the original
 * physical writes, including sources reused by later lanes. */
static int input_from(const ScalarOp *q, unsigned use, Reg src, int def) {
    if (src.bank == TEMP)
        for (int j = (int)use-1; j >= 0; --j)
            if (q[j].dst == src.word) return j == def;
    return def < 0;
}

static int triplet(const ScalarOp *q, unsigned i, char kind, int a, int b) {
    for (unsigned k = 0; k < 3; ++k) {
        const ScalarOp *s = q+i+k;
        if (s->kind != kind || !input_from(q,i+k,s->a,a < 0 ? -1 : a+(int)k) ||
            !input_from(q,i+k,s->b,b)) return 0;
    }
    return 1;
}

static int same_source(Reg x, Reg y) {
    return x.bank == y.bank && x.word == y.word;
}

static int splat_b(const ScalarOp *q) {
    return same_source(q->b,q[1].b) && same_source(q->b,q[2].b);
}

/* Reuse the output and coordinate words for a pair of sampled RGB
 * operands. The surrounding window must consist solely of the three
 * samples, two coordinate adds, waits and alpha copies. The first
 * request reads PA directly, so r4 can hold it while r0 stages UV. */
static int place_samples(uint64_t *w, Reg a, Reg b, TempSet after) {
    const uint64_t wait = UINT64_C(0xf920080000000000);
    const uint64_t sample = UINT64_C(0xe001c400e0000000);
    const uint64_t add = UINT64_C(0x08244184b0841000);
    const uint64_t store = UINT64_C(127)<<21;
    unsigned paint = (unsigned)(w[4]>>21)&127;
    if ((after.bits[0]&255u) || a.word < 8 || b.word < 8 ||
        a.word == b.word || a.word == paint || b.word == paint ||
        (w[0]&~UINT64_C(0x3f80)) != (sample | (UINT64_C(1)<<34) | (b.word<<21)) ||
        w[1] != wait || w[7] != wait ||
        (w[3]&~UINT64_C(63)) != add || (w[5]&~UINT64_C(63)) != add ||
        (w[4]&~(store|UINT64_C(0x3f80))) != (sample | 0x8000u) || paint < 8 ||
        (w[6]&~UINT64_C(0x3f80)) != (sample | (a.word<<21) | 0x8000u)) return 0;
    for (unsigned k = 0; k < 4; ++k)
        if (live_word(after,a.word+k) || live_word(after,b.word+k)) return 0;
    for (unsigned k = 0; k < 2; ++k) {
        uint64_t m = w[k ? 8 : 2];
        unsigned src = k ? a.word : b.word;
        unsigned dst = (unsigned)(m>>18)&63;
        if (dst < 4 || (dst >= a.word/2 && dst < a.word/2+2) ||
            (dst >= b.word/2 && dst < b.word/2+2) ||
            (m & ~UINT64_C(0x03000000) & ~(UINT64_C(63)<<18)) !=
            (UINT64_C(0x3880050800000000) | ((src+2)/2<<6))) return 0;
    }
    /* Issue both normal sources before waiting. The third sample
     * uses its own destination pair as UV, leaving both normals live. */
    uint64_t alpha = (w[2]&~UINT64_C(0xfc0)) | (3u<<6);
    uint64_t other_uv = (w[3]&~(UINT64_C(63)<<22)) | (paint/2<<22);
    uint64_t other = (w[4]&~UINT64_C(0x8000)) | (paint/2<<14);
    w[0] = (w[0]&~store) | (4u<<21);
    w[1] = w[5]&~(UINT64_C(63)<<22);
    w[2] = w[6]&~(store | UINT64_C(0x8000));
    w[3] = wait;
    w[4] = alpha;
    w[5] = other_uv;
    w[6] = other;
    w[8] = (w[8]&~UINT64_C(0xfc0)) | (1u<<6);
    return 1;
}

/* A sampled W lane can stay in r3 or r7 through the selection chain.
 * Only the two scalar ALU forms and replicated moves below may use the
 * copy. The scheduler uses r0..2 and r4..6 for RGB and coordinate scratch. */
static int keep_alpha(Image *im, ScalarOp *ops, const unsigned char *label,
                      unsigned begin, unsigned tail, const uint64_t *window) {
    if (tail >= im->count || begin+22 >= tail || !im->mask_offset) return 0;
    unsigned saved[2];
    for (unsigned k = 0; k < 2; ++k) {
        uint64_t move = window[k ? 4 : 8];
        if (((move>>24)&3) != 2) return 0;
        saved[k] = ((move>>18)&63)*2+1;
    }
    unsigned paint = (unsigned)(window[6]>>21)&127;
    if (saved[0] == saved[1] || (saved[1] >= paint && saved[1] < paint+4)) return 0;
    for (unsigned i = begin; i+1 < im->count; ++i) {
        const ScalarOp *op = ops+i;
        if (i < tail && (label[i] || op->target)) return 0;
        if (op->kind == 'x') continue;
        for (unsigned k = 0; k < 2; ++k) {
            unsigned r = saved[k];
            if ((r >= op->dst && r < op->dst+op->width) ||
                (3+4*k >= op->dst && 3+4*k < op->dst+op->width &&
                 i+2 != im->count)) return 0;
            if (!reads_temp(op,r)) continue;
            if (i < begin+22 || (op->kind != '-' && op->kind != '*' &&
                !(op->kind == 'm' && i >= tail+7))) return 0;
        }
    }
    for (unsigned i = begin+22; i+1 < im->count; ++i) {
        ScalarOp *op = ops+i;
        if (op->kind == 'x') continue;
        for (unsigned k = 0; k < 2; ++k) {
            unsigned pair = 1+2*k;
            if (op->a.bank == TEMP && op->a.word == saved[k]) {
                op->a.word = pair*2+1;
                im->code[i] = (im->code[i]&~UINT64_C(0xfc0)) | (pair<<6);
            }
            if (op->b.bank == TEMP && op->b.word == saved[k]) {
                op->b.word = pair*2+1;
                im->code[i] = (im->code[i]&~UINT64_C(63)) | pair;
            }
        }
    }
    return 1;
}

/* Interpolate two RGB inputs, remap the encoded vector, then apply
 * n * (bias - scale * dot(n,n)). The encoded color remains available
 * for diagnostic outputs. Only the temporary intermediates may die. */
static int normal_rgb(const ScalarOp *q, const TempSet *live, uint64_t *code) {
    if (!triplet(q,0,'-',-1,-1) || !triplet(q,3,'F',0,-1) ||
        !triplet(q,6,'m',3,-1) || !triplet(q,9,'*',3,-1) ||
        !triplet(q,19,'*',12,18) || !splat_b(q+3) || !splat_b(q+9) ||
        q->a.bank != TEMP || q->b.bank != TEMP || ((q->a.word|q->b.word)&1) ||
        q[3].b.bank != SA || q[9].b.bank != SA || q[12].a.bank != SA ||
        q[18].kind != 'N' || q[18].b.bank != SA || q[18].addend.bank != SA ||
        !input_from(q,18,q[18].a,17)) return 0;
    unsigned enc = q[6].dst, dst = q[19].dst;
    if ((enc&1) || enc < 8 || dst < 8 || !(dst&1) ||
        (enc < q->a.word+3 && q->a.word < enc+3) ||
        (enc < dst+3 && dst < enc+3)) return 0;
    for (unsigned k = 0; k < 3; ++k) {
        if (q[k].a.word != q->a.word+k || q[k].b.word != q->b.word+k ||
            q[k].a.bank != TEMP || q[k].b.bank != TEMP ||
            !same_source(q[k+3].addend,q[k].a) ||
            !input_from(q,3+k,q[k+3].addend,-1) || q[6+k].dst != enc+k ||
            q[12+k].kind != '-' || !same_source(q[12+k].a,q[12].a) ||
            !input_from(q,12+k,q[12+k].b,9+k) || q[19+k].dst != dst+k) return 0;
        /* The scalar dot starts with Y squared, then adds X and Z. */
        unsigned lane = k == 0 ? 1 : k == 1 ? 0 : 2;
        const ScalarOp *d = q+15+k;
        if (d->kind != (k ? 'F' : '*') || !input_from(q,15+k,d->a,12+lane) ||
            !same_source(d->a,d->b) || (k && !input_from(q,15+k,d->addend,14+k))) return 0;
    }
    for (unsigned j = 0; j < 19; ++j) {
        unsigned r = q[j].dst;
        if (j >= 6 && j < 9) continue;
        if (j >= 9 && r >= enc && r < enc+3) return 0;
        if (live_word(live[22],r) && !(r >= enc && r < enc+3) &&
            !(r >= dst && r < dst+3)) return 0;
    }
    unsigned mix = q[3].b.word, mul = q[9].b.word, off = q[12].a.word;
    unsigned scale = q[18].b.word, bias = q[18].addend.word;
    code[0] = pack_xyz(q->b,0);
    code[1] = UINT64_C(0x18218bc40f1d0100) | q->a.word/2;
    for (unsigned k = 0; k <= 2; k += 2)
        code[2+k/2] = (k ? UINT64_C(0x00000880c00bc000) : UINT64_C(0x00208980c003c000)) |
                      ((enc+k)/2<<22) | ((mix&1)<<20) | (mix/2<<6) | (q->a.word+k)/2;
    code[4] = UINT64_C(0x00200b88ff000000) | (enc/2<<12) | ((mul&1)<<20) |
              (mul/2<<6) | ((uint64_t)(off&1)<<45) | off/2;
    code[5] = UINT64_C(0x180188800f51a23c);
    code[6] = UINT64_C(0x000008a0ff43d000) | ((scale&1)<<20) | (scale/2<<6) |
              ((uint64_t)(bias&1)<<45) | bias/2;
    code[7] = UINT64_C(0x0880090000000f3d) | (dst/2<<22);
    code[8] = UINT64_C(0x0880098400288f3d) | ((dst+1)/2<<22);
    return 1;
}

/* The SDK groups lerp(x,1,t) as (t - x*t) + x. Put its MAD in
 * i2 and issue the final add alongside the normal scale in i0. Only
 * accept the literal one and a dead subtraction result. */
static int pair_normal_scale(const Image *im, const ScalarOp *q, unsigned next, const TempSet *live,
                             uint64_t *code) {
    const ScalarOp *sub = q+next, *mad = sub+1;
    unsigned dst = q[19].dst, x = sub->a.word, t = mad->b.word;
    if (!im->literal_one || sub->kind != '-' || sub->b.bank != SA || sub->b.word != im->one_word ||
        sub->a.bank != TEMP || x < 8 || sub->dst == x || mad->kind != 'F' ||
        mad->a.bank != TEMP || mad->a.word != sub->dst || mad->b.bank != SA ||
        !same_source(sub->a,mad->addend) || mad->dst < 8 ||
        (sub->dst != mad->dst && live_word(live[next+2],sub->dst)) ||
        (x >= dst && x < dst+3) || (mad->dst >= dst && mad->dst < dst+3)) return 0;
    code[7] = UINT64_C(0x000008a0ff800000) | ((uint64_t)(t&1)<<45) |
              ((t&1)<<20) | ((x&1)<<18) | (x/2<<12) | (t/2<<6) | t/2;
    code[8] = UINT64_C(0x2000390000069380) | (mad->dst<<21) | x;
    /* Materialize the three lanes for later blocks. Leave i0 intact
     * for following dot products on the same vector. */
    code[9] = UINT64_C(0x38800d0002000f00) | (dst/2<<18);
    code[10] = UINT64_C(0x38800d2803000f00) | ((dst+1)/2<<18);
    return 1;
}

/* Form a vector product and accumulate it into an existing RGB value.
 * Support both the interpolated color times two scales and the product
 * of two vectors times a scalar product. Preserve multiplication order. */
static unsigned specular_rgb(const ScalarOp *q, unsigned span, const TempSet *live,
                             const uint64_t *words, uint64_t *code, unsigned *size) {
    int blend = q->kind == '-';
    unsigned end = blend ? 12 : 4;
    if (span < end+3 || q->a.bank != TEMP || (q->a.word&1) ||
        !adjacent(q->a,q[1].a) || !adjacent(q[1].a,q[2].a) ||
        !triplet(q,end,'F',blend ? 9 : 0,blend ? -1 : 3)) return 0;
    const ScalarOp *sum = q+end;
    unsigned dst = sum->dst;
    if ((dst&1) || sum[1].dst != dst+1 || sum[2].dst != dst+2) return 0;
    for (unsigned k = 0; k < 3; ++k) {
        if (sum[k].addend.bank != TEMP || sum[k].addend.word != dst+k ||
            !input_from(q,end+k,sum[k].addend,-1)) return 0;
    }
    for (unsigned j = 0; j < end; ++j)
        if (live_word(live[end+3],q[j].dst)) return 0;
    uint64_t *p = code;
    if (blend) {
        if (!triplet(q,0,'-',-1,-1) || !triplet(q,3,'F',0,-1) ||
            !triplet(q,6,'*',3,-1) || !triplet(q,9,'*',6,-1) ||
            !splat_b(q) || !splat_b(q+3) || !splat_b(q+6) || !splat_b(q+9) ||
            q[3].b.bank != SA || sum->b.bank != SA ||
            !adjacent(sum->b,sum[1].b) || !adjacent(sum[1].b,sum[2].b)) return 0;
        for (unsigned j = 0; j < 3; ++j)
            if (!same_source(q[3+j].addend,q[j].a) ||
                !input_from(q,3+j,q[3+j].addend,-1)) return 0;
        *p++ = pack_xyz(q->a,2);
        *p++ = UINT64_C(0x08a40ba40f441000) | (q->a.word/2<<6) |
               ((uint64_t)q->b.bank<<28) | ((uint64_t)(q->b.word&1)<<44) | q->b.word/2;
        unsigned factor = q[3].b.word;
        *p++ = UINT64_C(0x18b18b80df512000) | ((factor&1)<<6) | factor/2;
        for (unsigned j = 6; j <= 9; j += 3) {
            Reg r = q[j].b;
            *p++ = UINT64_C(0x08a40b840f440000) | (61u<<6) |
                   ((uint64_t)r.bank<<28) | ((uint64_t)(r.word&1)<<44) | r.word/2;
        }
    } else {
        if (!triplet(q,0,'*',-1,-1) || q->b.bank != SA ||
            !adjacent(q->b,q[1].b) || !adjacent(q[1].b,q[2].b) ||
            q[3].kind != '*' || !input_from(q,3,q[3].a,-1) ||
            !input_from(q,3,q[3].b,-1)) return 0;
        *p++ = UINT64_C(0x08a44b843f440000) | (q->a.word/2<<6) |
               ((uint64_t)(q->b.word&1)<<44) | q->b.word/2;
        *p++ = words[3] | (UINT64_C(1)<<43);
    }
    *p++ = pack_xyz(sum->addend,2);
    for (unsigned k = 0; k < 3; k += 2) {
        Reg r = sum[k].b;
        unsigned sw = (r.word&1) + (!k && blend ? 4u : 0u);
        *p++ = UINT64_C(0x18b1880010002000) | ((uint64_t)r.bank<<30) |
               ((uint64_t)(k ? 1 : 3)<<39) | ((dst+k)/2<<22) |
               ((k ? 2u : 4u)<<18) | ((k ? 2u : 4u)<<14) | (sw<<6) | r.word/2;
    }
    *size = (unsigned)(p-code);
    return end+3;
}

/* A local producer with a single multiply or MAD consumer can share
 * a longer-lived result even when the allocator reused its old word.
 * Keep the value in an unused physical word, never across control flow. */
static unsigned product_use(const ScalarOp *ops, const unsigned char *label,
                            const TempSet *live, unsigned i, unsigned end) {
    unsigned d = ops[i].dst;
    for (unsigned j = i+1; j < end && j <= i+6; ++j) {
        const ScalarOp *q = ops+j;
        if (label[j] || q->target || q->width != 1 || q->kind == 'x') break;
        if (reads_temp(q,d)) {
            if (q->dst != d && live_word(live[j+1],d)) break;
            int a = q->a.bank == TEMP && q->a.word == d;
            int b = q->b.bank == TEMP && q->b.word == d;
            if (q->kind == '*' && a && !b) return j;
            if (q->kind == 'F' && b && !a &&
                !(q->addend.bank == TEMP && q->addend.word == d)) return j;
            break;
        }
        if (q->dst == d) break;
    }
    return 0;
}

static void share_products(Image *im, ScalarOp *ops, unsigned end,
                           const unsigned char *label, const TempSet *live, TempSet claimed) {
    for (unsigned i = 0; i < end; ++i) {
        ScalarOp *q = ops+i;
        if ((q->kind != '-' && q->kind != '*') || q->dst < 8 ||
            (q->a.bank != SA && q->b.bank != SA) || reads_temp(q,q->dst)) continue;
        unsigned def[8] = {i}, use[8], n = 1;
        use[0] = product_use(ops,label,live,i,end);
        if (!use[0]) continue;
        TempSet occupied = live[i];
        merge_words(&occupied,claimed);
        for (unsigned j = i; j < end && n < 8; ++j) {
            const ScalarOp *s = ops+j;
            if ((j > i && label[j]) || s->target || s->width != 1 || reads_temp(q,s->dst)) break;
            mark_word(&occupied,s->dst);
            if (j <= use[n-1] || s->kind != q->kind || s->dst < 8 ||
                !same_source(q->a,s->a) || !same_source(q->b,s->b)) continue;
            use[n] = product_use(ops,label,live,j,end);
            if (use[n]) def[n++] = j;
        }
        if (n < 2) continue;
        for (unsigned j = def[n-1]; j <= use[n-1]; ++j) mark_word(&occupied,ops[j].dst);
        unsigned r = 8;
        while (r < im->temps && live_word(occupied,r)) ++r;
        if (r >= im->temps) continue;
        mark_word(&claimed,r);
        q->dst = r;
        im->code[i] = (im->code[i] & ~((UINT64_C(63)<<22)|(UINT64_C(3)<<39))) |
                      (r/2<<22) | (UINT64_C(1)<<(39+(r&1)));
        for (unsigned t = 0; t < n; ++t) {
            unsigned j = use[t];
            if (t) ops[def[t]].kind = 'x';
            if (ops[j].kind == 'F') {
                ops[j].b.word = r;
                im->code[j] = (im->code[j] & ~UINT64_C(0x100fc0)) | (r/2<<6) | ((r&1)<<20);
            } else {
                ops[j].a.word = r;
                im->code[j] = (im->code[j] & ~UINT64_C(0x0004000000248fc0)) |
                              (r/2<<6) | (r&1 ? UINT64_C(0x0004000000248000) : 0);
            }
        }
    }
}

/* Keep the RGB numerator in i0 across x/(x+b) and the following
 * selections. The reciprocal instructions still operate on single lanes.
 * r0..r2 or r4..r6 hold the reciprocal vector, i1 the first selection mask. */
static int tone_rgb(const Image *im, const ScalarOp *q, const uint64_t *words,
                    const TempSet *live, uint64_t *code, int product_ready) {
    unsigned mask = im->uniform_base+im->loaded_words+im->mask_offset;
    if ((mask&1) || !splat_b(q) || q->b.bank != SA ||
        !splat_b(q+3) || q[3].b.bank != SA || !triplet(q,3,'+',0,-1) ||
        (live[12].bits[0]&0x70u)) return 0;
    ScalarOp product[3] = {0}, base[3] = {0};
    for (unsigned k = 0; k < 3; ++k) {
        unsigned j = 6+2*k;
        if (q[k].kind != 'F' || q[k].a.bank != TEMP || q[k].addend.bank != TEMP ||
            !input_from(q,k,q[k].a,-1) || !input_from(q,k,q[k].addend,-1) ||
            q[j].kind != 'r' || (words[j] & (UINT64_C(1)<<41)) ||
            !input_from(q,j,q[j].a,3+k) || q[j+1].kind != '*' ||
            !input_from(q,j+1,q[j+1].a,k) || !input_from(q,j+1,q[j+1].b,j) ||
            !input_from(q,12,q[12+k].a,j+1)) return 0;
        product[k].a = q[k].a;
        base[k].a = q[k].addend;
    }
    uint64_t *p = code;
    if (!product_ready) p += load_rgb(p,product,0);
    p += load_rgb(p,base,2);
    unsigned factor = q->b.word, bias = q[3].b.word;
    *p++ = UINT64_C(0x18b18b80cf112000) | ((factor&1)<<6) | factor/2;
    *p++ = UINT64_C(0x18a18b84cf9d0000) | ((bias&1)<<6) | bias/2;
    /* Use the output words as reciprocal scratch when their old
     * contents are dead, as in the SDK vector path. */
    unsigned r = live[12].bits[0]&7u ? 4 : 0;
    *p++ = UINT64_C(0x20807400d0150b80) | ((uint64_t)!!im->mask_offset<<50) | (r<<21) | mask/2;
    *p++ = UINT64_C(0x3080080800003f02) | (r<<20);
    *p++ = UINT64_C(0x3080081000203f01) | (r<<20);
    *p++ = UINT64_C(0x18e18b800f118100) | r/2;
    return (int)(p-code);
}

/* Recognize the product of a squared interpolated RGB vector and a
 * second interpolation with a scalar power. Reuse the original scalar
 * power sequence in order, including its rounding at every multiply. */
static unsigned squared_mix(const ScalarOp *q, const uint64_t *words, uint64_t *code, unsigned len) {
    /* Ten inputs, one or more multiplies, three RGB operations
     * and twelve tone map operations. */
    unsigned blend = len-21;
    if (q->a.bank != TEMP || (q->a.word&1) || q->b.bank != TEMP || (q->b.word&1) ||
        !triplet(q,0,'-',-1,-1) || !triplet(q,3,'F',0,-1) || !splat_b(q+3) ||
        q[3].b.bank != TEMP || q[6].kind != '-' ||
        !input_from(q,6,q[6].a,-1) || !input_from(q,6,q[6].b,-1) ||
        !triplet(q,7,'-',-1,-1) || !splat_b(q+7) || q[7].b.bank != SA ||
        q[7].a.bank != TEMP || (q[7].a.word&1) ||
        !triplet(q,blend,'F',7,(int)blend-1)) return 0;
    for (unsigned j = 10; j < blend; ++j)
        if (q[j].kind != '*' || !input_from(q,j,q[j].a,j == 10 ? 6 : (int)j-1) ||
            !input_from(q,j,q[j].b,6)) return 0;
    for (unsigned k = 0; k < 3; ++k) {
        if (k && (!adjacent(q[k-1].a,q[k].a) || !adjacent(q[k-1].b,q[k].b) ||
                  !adjacent(q[6+k].a,q[7+k].a))) return 0;
        if (!same_source(q[3+k].addend,q[k].a) || !input_from(q,3+k,q[3+k].addend,-1) ||
            !same_source(q[blend+k].addend,q[7+k].a) || !input_from(q,blend+k,q[blend+k].addend,-1) ||
            q[blend+3+k].kind != '*' || !input_from(q,blend+3+k,q[blend+3+k].a,3+k) ||
            !input_from(q,blend+3+k,q[blend+3+k].b,3+k) ||
            q[blend+6+k].kind != '*' || !input_from(q,blend+6+k,q[blend+6+k].a,blend+3+k) ||
            !input_from(q,blend+6+k,q[blend+6+k].b,blend+k) ||
            !input_from(q,blend+9+k,q[blend+9+k].a,blend+6+k) || !input_from(q,blend+9+k,q[blend+9+k].addend,-1)) return 0;
    }
    uint64_t *p = code;
    unsigned f = q[3].b.word, one = q[7].b.word, power = q[blend-1].dst;
    for (unsigned j = 0; j < 3; ++j)
        if (reads_temp(q+j,q[6].dst)) return 0;
    if (f == q[6].dst) return 0;
    *p++ = words[6] | (UINT64_C(1)<<43);
    *p++ = pack_xyz(q->a,0);
    *p++ = UINT64_C(0x18a18b940f5d0100) | q->b.word/2;
    *p++ = UINT64_C(0x18b18b801f110000) | ((f&1)<<6) | f/2;
    *p++ = UINT64_C(0x18e18b800f11813c);
    for (unsigned j = 10; j < blend; ++j) *p++ = words[j] | (UINT64_C(1)<<43);
    *p++ = pack_xyz(q[7].a,2);
    *p++ = UINT64_C(0x08a40ba43f441000) | (q[7].a.word/2<<6) |
           ((uint64_t)(one&1)<<44) | one/2;
    *p++ = UINT64_C(0x18b18b801f512000) | ((power&1)<<6) | power/2;
    *p++ = UINT64_C(0x18e18b800f11813d);
    return (unsigned)(p-code);
}

/* Two different aligned sample destinations can share a DRC0 wait.
 * Only the coordinate calculation may intervene. Both forms below
 * read PA or r4 and literals, never the pending sample destination. */
static int independent_samples(const ScalarOp *q, const uint64_t *words, unsigned gap) {
    return q->kind == 's' && q[gap].kind == 's' && q->dst != q[gap].dst &&
           q->dst >= 8 && q[gap].dst >= 8 &&
           !((words[0] | words[gap]) & (UINT64_C(3)<<32)) &&
           words[1] == UINT64_C(0xf920080000000000) &&
           words[gap+1] == UINT64_C(0xf920080000000000);
}

static int pool_word(const Image *im, Reg r) {
    return r.bank == SA && r.word >= 6 && r.word-6 < im->literal_count;
}

/* For (u,v) and (u+dx,v+0), pack the original components straight
 * into r4.xy and reuse the existing (0,dx) literal with a YX swizzle. */
static unsigned shifted_samples(const Image *im, unsigned i, const ScalarOp *q,
                                const TempSet *live, uint64_t *code) {
    if (!im->uniform_base || !independent_samples(q+2,im->code+i+2,7) ||
        q[4].kind != 'c' || ((im->code[i+4]>>15)&7) != 4 ||
        q[5].b.bank != SA || q[5].b.word < 6 || q[5].b.word-6 >= im->literal_count ||
        q[6].b.bank != TEMP || q[6].b.word != q[4].dst) return 0;
    for (unsigned k = 0; k < 2; ++k) {
        Reg r = q[k].a;
        if (q[k].kind != 'm' || q[k].dst != 4+k || r.bank != TEMP || r.word < 8 ||
            (r.word >= q[2].dst && r.word < q[2].dst+4) ||
            q[5+k].kind != '+' || !same_source(q[5+k].a,r) ||
            q[7+k].kind != 'm' || q[7+k].dst != 4+k || q[7+k].a.bank != TEMP ||
            q[7+k].a.word != q[5+k].dst || r.word == q[4].dst) return 0;
    }
    if (q[5].dst == q[6].a.word || q[5].dst == q[4].dst || q[5].dst == q[6].dst) return 0;
    for (unsigned j = 4; j <= 6; ++j)
        if (q[j].dst < 8 || live_word(*live,q[j].dst)) return 0;
    uint32_t dx = im->literals[q[5].b.word-6];
    for (unsigned j = im->one_word > 1 ? 4 : 0; j+1 < im->literal_count; j += 2) {
        if (im->literals[j] || im->literals[j+1] != dx) continue;
        unsigned u = q[0].a.word, v = q[1].a.word;
        code[0] = UINT64_C(0x40800d8c00820000) | (u/2<<8) | (v&~1u) |
                  (u&1) | ((v&1)<<16);
        code[1] = im->code[i+2];
        code[2] = UINT64_C(0x08804180c0809002) | ((6+j)/2<<6);
        code[3] = im->code[i+9];
        code[4] = im->code[i+10];
        return 5;
    }
    return 0;
}

static int project_offsets(Image *im, uint32_t u, uint32_t v, uint32_t dx) {
    if ((u&0x7f800000u) == 0x7f800000u || (dx&0x7f800000u) == 0x7f800000u) return 0;
    float a, b;
    memcpy(&a,&u,4);
    memcpy(&b,&dx,4);
    double exact = (double)a+b;
    if (exact > FLT_MAX || exact < -FLT_MAX) return 0;
    float sum = (float)exact;
    if ((double)sum != exact || exact-a != b || exact-b != a) return 0;
    memcpy(im->literals,&sum,4);
    im->literals[1] = v;
    im->literals[2] = u;
    im->literals[3] = v;
    im->project_slots = 0;
    return 1;
}

/* Two dot products feed a scaled UV pair and a second tap at U+dx.
 * Gather into r4.xy and use two aligned literal pairs for the MADs.
 * Require an exactly representable combined offset. */
static int project_samples(Image *im, unsigned i, const ScalarOp *q,
                           const TempSet *live, uint64_t *code) {
    if (!im->project_slots || (live[20].bits[0] & 3u) ||
        q[6].kind != '*' || q[7].kind != 'F' || q[8].kind != '+' ||
        !input_from(q,6,q[6].a,5) || !input_from(q,7,q[7].a,2) ||
        !input_from(q,8,q[8].a,6) || !input_from(q,9,q[9].a,7) ||
        !input_from(q,10,q[10].a,8) || !same_source(q[6].b,q[7].b) ||
        !pool_word(im,q[6].b) || !pool_word(im,q[7].addend) || !pool_word(im,q[8].b) ||
        (q[6].b.word&1) || q[1].a.word < 8) return 0;
    for (unsigned j = 0; j < 9; ++j) {
        unsigned r = q[j].dst;
        if (r < 8 || (live_word(live[20],r) &&
            !(r >= q[11].dst && r < q[11].dst+4) &&
            !(r >= q[18].dst && r < q[18].dst+4))) return 0;
    }
    uint64_t old[5];
    if (!shifted_samples(im,i+9,q+9,live+20,old)) return 0;
    uint32_t u = im->literals[q[7].addend.word-6], v = im->literals[q[8].b.word-6];
    uint32_t dx = im->literals[q[14].b.word-6];
    if (!project_offsets(im,u,v,dx)) return 0;
    uint64_t mad = UINT64_C(0x00208180f0002000) | (q[6].b.word/2<<6);
    code[0] = mad | 4u;
    code[1] = old[1] & ~UINT64_C(0x8000);
    code[2] = mad | 3u;
    code[3] = old[3] & ~UINT64_C(0x8000);
    code[4] = old[4];
    return 1;
}

/* Put the large fall-through path first for a nested, terminal
 * if / else if / else. Both short arms must join at the last pack.
 * The branch count and all three destinations are checked before
 * moving code. No other jump may enter or leave a relocated range. */
static void layout_returns(Image *im, const ScalarOp *ops, const unsigned *pc, unsigned end, unsigned *anchor) {
    unsigned br[4], n = 0;
    for (unsigned j = 0; j < end; ++j) {
        if (!ops[j].target) continue;
        if (n == 4) return;
        br[n++] = pc[j];
    }
    if (n != 4 || im->count < 10) return;
    uint64_t *w = im->code, saved[32];
    const uint64_t neg = UINT64_C(0xfd00004000000000);
    const uint64_t pos = UINT64_C(0xf900004000000000);
    const uint64_t jump = UINT64_C(0xf800004000000000);
    unsigned pack = im->count-1, first = br[0]+1, big = br[3]+1;
    if (w[pack] != PACK_RESULT ||
        first >= br[1] || br[1]+1 >= br[2] || br[2]+1 >= br[3] || big >= pack ||
        big-first > 32 || pack-big <= big-first ||
        w[br[0]] != (neg | (big-br[0])) || w[br[1]] != (neg | (br[2]+1-br[1])) ||
        w[br[2]] != (jump | (pack-br[2])) || w[br[3]] != (jump | (pack-br[3]))) return;
    unsigned test = br[1]-first, a = br[2]-br[1]-1, b = br[3]-br[2]-1;
    if (*anchor >= big) *anchor -= big-first;
    unsigned next = first+pack-big;
    memcpy(saved,w+first,(big-first)*sizeof *w);
    memmove(w+first,w+big,(pack-big)*sizeof *w);
    w[br[0]] = pos | (next+1-br[0]);
    w[next] = jump | (pack-next);
    unsigned lit_exit = next;
    memcpy(w+next+1,saved,test*sizeof *w);
    next += 1+test;
    w[next] = pos | (b+2);
    memcpy(w+next+1,saved+br[2]+1-first,b*sizeof *w);
    w[next+b+1] = jump | (a+1);
    memcpy(w+pack-a,saved+test+1,a*sizeof *w);

    /* The selected RGB is still in i0. Put the uniform alpha in W and
     * pack straight to PA0. As in the SDK, this arm skips the shared
     * pack and branches to the fragment patch point after the stream. */
    unsigned p = lit_exit;
    if (p < first+4 || w[p-4] != UINT64_C(0x38804da007f3dfbc) ||
        w[p-3] != UINT64_C(0x38800d2003000f00) ||
        w[p-2] != UINT64_C(0x3880051001040f00) ||
        (w[p-1]&~UINT64_C(0x800000fc0)) != UINT64_C(0x38800500c2040000)) return;
    w[p-3] = UINT64_C(0x38800500c8f00000) | (w[p-1]&UINT64_C(0x800000fc0));
    w[p-2] = UINT64_C(0x40810d7e2019bc00);
    w[p-1] = jump | (pack-p+1);
    memmove(w+p,w+p+1,(pack-p)*sizeof *w);
    w[br[0]] = pos | (p-br[0]);
    --im->count;
}

/* Scale a product while squaring an independent sum. VDUAL reads
 * the old i1 and i2 before replacing i1 with the square. The dead
 * product word then holds the complement for both interpolation MADs. */
static int paired_scales(const ScalarOp *q, const uint64_t *w, TempSet after,
                         uint64_t *code) {
    static const char pattern[] = "*x*-F+**m-F-F**";
    for (unsigned j = 0; j < 15; ++j)
        if (q[j].kind != pattern[j]) return 0;
    unsigned product = q->dst, factor = q[8].dst, scaled = q[14].dst;
    if ((product&1) || (factor&1) || product < 8 || factor < 8 || scaled < 8 ||
        product == factor || product == scaled || live_word(after,product) ||
        q[3].a.bank != SA || q[3].b.bank != TEMP || q[3].b.word != product ||
        q[14].a.bank != TEMP || q[14].a.word != product ||
        q[14].b.bank != SA || q[14].b.word >= 64 ||
        q[7].b.bank != SA || !(q[7].b.word&1) ||
        !same_source(q[6].a,q[6].b) || !input_from(q,6,q[6].a,5) ||
        !input_from(q,7,q[7].a,6) || !input_from(q,8,q[8].a,7) ||
        !input_from(q,9,q[9].a,7) || !input_from(q,10,q[10].b,9) ||
        !input_from(q,10,q[10].addend,7) || !input_from(q,11,q[11].a,8) ||
        !input_from(q,12,q[12].b,11) || !input_from(q,12,q[12].addend,8) ||
        q[9].b.bank != SA || !same_source(q[9].b,q[11].b)) return 0;
    for (unsigned j = 2; j < 14; ++j) {
        if (q[j].dst == product || (j != 3 && reads_temp(q+j,product)) ||
            (j >= 6 && (q[j].dst == scaled || reads_temp(q+j,scaled)))) return 0;
    }
    /* All discarded definitions must die or be replaced before use.
     * The two MAD multiplicands and final product keep their inputs. */
    for (unsigned j = 5; j <= 11; ++j) {
        if (j == 8 || j == 10) continue;
        unsigned r = q[j].dst;
        unsigned k = j+1;
        for (; k < 15; ++k) {
            if ((k == 10 || k == 12) && q[k].a.bank == TEMP && q[k].a.word == r) return 0;
            if (k == 13 && reads_temp(q+k,r)) return 0;
            if (q[k].dst == r) break;
        }
        if (k == 15 && live_word(after,r)) return 0;
    }
    const uint64_t dst = (UINT64_C(63)<<22) | (UINT64_C(3)<<39);
    code[0] = (w[0]&~dst) | (61u<<22) | (UINT64_C(1)<<39);
    code[1] = w[2];
    code[2] = (w[3]&~UINT64_C(63)) | 61u;
    code[3] = w[4];
    code[4] = (w[5]&~dst) | (62u<<22) | (UINT64_C(1)<<39);
    for (unsigned j = 0; j < 5; ++j)
        if (!protect_internal(code+j)) return 0;
    code[5] = UINT64_C(0x20c02c00d009a480) | (scaled<<21) | q[14].b.word;
    code[6] = UINT64_C(0x18e18880d0018040) | (factor/2<<22) | q[7].b.word/2;
    code[7] = (w[11]&~dst) | (product/2<<22) | (UINT64_C(1)<<39);
    for (unsigned j = 0; j < 2; ++j)
        code[8+j] = (w[10+2*j]&~UINT64_C(0x200000100fff)) | (product/2<<6) | factor/2;
    code[10] = w[13];
    return 1;
}

/* Keep the complement across later pairs of interpolation MADs until
 * either operand changes. The second MAD must retire the scratch word. */
static void reuse_complement(Image *im, ScalarOp *ops, const unsigned char *label,
                             unsigned begin, unsigned end) {
    const ScalarOp *sub = ops+begin+11;
    unsigned r = ops[begin].dst;
    for (unsigned i = begin+15; i+2 < end; ++i) {
        ScalarOp *q = ops+i;
        if (label[i] || q->target) break;
        if (q->kind == 'x') continue;
        if (q->width != 1 || q->dst == r || q->dst == sub->a.word) break;
        if (q->kind != '-' || !same_source(q->a,sub->a) || !same_source(q->b,sub->b) ||
            label[i+1] || label[i+2] || q[1].kind != 'F' || q[2].kind != 'F' ||
            q[1].dst == q->dst || q[2].dst != q->dst) continue;
        unsigned k = 1;
        for (; k <= 2; ++k) {
            const ScalarOp *m = q+k;
            if (m->b.bank != TEMP || m->b.word != q->dst ||
                (m->a.bank == TEMP && m->a.word == q->dst) ||
                !same_source(m->addend,sub->a) || m->dst == r || m->dst == sub->a.word) break;
        }
        if (k != 3) continue;
        q->kind = 'x';
        for (k = 1; k <= 2; ++k) {
            q[k].b.word = r;
            im->code[i+k] = (im->code[i+k]&~UINT64_C(0x100fc0)) | (r/2<<6);
        }
    }
}

/* Reuse the released output RGB lanes for the base color. Fuse the
 * dielectric term before the metal blend, and consume the delayed light
 * sum in i1 before writing the diffuse product back to temporaries. */
static int material_rgb(const Image *im, const ScalarOp *ops, const unsigned char *label,
                        const TempSet *live, unsigned i, ColorSum *sum, uint64_t *code) {
    unsigned end = sum->at;
    if (!sum->count || sum->consume || end < i+13 || end+10 > im->count ||
        !im->literal_one || (sum->first&1) || sum->last+6 > 20) return 0;
    const ScalarOp *q = ops+i, *d = ops+end;
    if (!triplet(q,0,'*',-1,-1) || !triplet(q,3,'m',0,-1) ||
        q[6].kind != '-' || q[6].a.bank != TEMP || q[6].a.word != 7 ||
        q[6].b.bank != SA || q[6].b.word != im->one_word ||
        !triplet(q,7,'*',0,-1) || !splat_b(q+7) || !same_source(q[7].b,q[6].a) ||
        q[10].kind != 'F' || q[11].kind != 'F' || q[12].kind != 'F' || q[10].b.bank != SA || !splat_b(q+10) ||
        (q[10].dst&1) || q[11].dst != q[10].dst+1 || q[12].dst != q[10].dst+2 ||
        d[6].kind != '-' || !same_source(d[6].a,q[6].a) || !same_source(d[6].b,q[6].b) ||
        !triplet(d,3,'*',0,-1) || !triplet(d,7,'*',3,6) ||
        (d[7].dst&1) || d[8].dst != d[7].dst+1 || (d[9].dst&1) ||
        d[9].dst == d[7].dst || (live[end+10].bits[0]&7)) return 0;
    for (unsigned k = 0; k < 3; ++k) {
        unsigned saved = q[3+k].dst;
        if (!input_from(q,10+k,q[10+k].a,6) || !input_from(q,10+k,q[10+k].addend,7+k) ||
            d[3+k].b.bank != TEMP || d[3+k].b.word != saved || saved < 8 ||
            live_word(live[end+10],saved)) return 0;
        for (unsigned j = 4+k; j < end-i+3+k; ++j)
            if (q[j].kind != 'x' && (q[j].dst == saved || reads_temp(q+j,saved))) return 0;
    }
    for (unsigned j = i; j < end+10; ++j) {
        const ScalarOp *s = ops+j;
        if (label[j] || s->target) return 0;
        if (s->kind == 'x') continue;
        if (s->width != 1 || s->dst < 3 || s->dst == 7 ||
            reads_temp(s,0) || reads_temp(s,1) || reads_temp(s,2)) return 0;
        if (j < i+10 && (j < i+3 || j >= i+6) && live_word(live[i+13],s->dst)) return 0;
        if (j >= end && j < end+7 && live_word(live[end+10],s->dst) &&
            s->dst != d[7].dst && s->dst != d[8].dst && s->dst != d[9].dst) return 0;
    }
    uint64_t xy = im->code[i];
    if (!pack_xy(q,&xy)) return 0;
    const uint64_t dst = (UINT64_C(63)<<22) | (UINT64_C(3)<<39);
    code[0] = (xy&~dst) | (UINT64_C(3)<<39);
    code[1] = (im->code[i+2]&~dst) | (1u<<22) | (UINT64_C(1)<<39) | (UINT64_C(1)<<43);
    unsigned f = q[10].b.word, mul = f;
    if ((f&1) && f >= 6 && f-5 < im->literal_count &&
        im->literals[f-6] == im->literals[f-5]) mul = f+1;
    code[2] = UINT64_C(0x008008a0ff843000) | ((uint64_t)(f&1)<<45) |
              ((mul&1)<<20) | (mul/2<<6) | f/2;
    code[3] = UINT64_C(0x008019800004303e) | (q[10].dst/2<<22);
    code[4] = UINT64_C(0x008008800004307e) | (q[12].dst/2<<22);

    /* Start with the first weighted color. Apply the scalar bias once
     * after the remaining multiply-adds, as in the SDK schedule. */
    uint64_t *p = sum->code;
    *p++ = UINT64_C(0x08804b803f400000) | (sum->first/2<<6) |
           ((uint64_t)(sum->uniform&1)<<44) | sum->uniform/2;
    memmove(p,sum->code+3,(sum->last-3)*sizeof *p);
    p += sum->last-3;
    *p++ = sum->final_mad;
    *p++ = UINT64_C(0x18a18b84cf5d1000) | ((sum->bias&1)<<6) | sum->bias/2;
    *p++ = (im->code[end+6]&~dst) | (62u<<22) | (UINT64_C(1)<<39) | (UINT64_C(1)<<43);
    *p++ = UINT64_C(0x18e18b802f818100);
    *p++ = UINT64_C(0x18e189801011813e) | (d[7].dst/2<<22);
    *p++ = UINT64_C(0x08802880000d0fbd) | (d[9].dst/2<<22);
    sum->count = (unsigned)(p-sum->code);
    sum->consume = 10;
    return 1;
}

/* Only move a contribution across straight-line arithmetic that
 * neither consumes nor overwrites the running RGB sum. */
static int untouched_sum(const ScalarOp *ops, const unsigned char *label,
                         unsigned from, unsigned to, unsigned dst, TempSet *used) {
    for (unsigned j = from; j < to; ++j) {
        const ScalarOp *s = ops+j;
        if (label[j] || s->target) return 0;
        if (s->kind == 'x') continue;
        if (s->width != 1 || (s->dst >= dst && s->dst < dst+3)) return 0;
        for (unsigned k = 0; k < 3; ++k)
            if (reads_temp(s,dst+k)) return 0;
        mark_word(used,s->dst);
    }
    return 1;
}

/* Weight two light colors before multiplying by the common reflectance.
 * Keep the first scalar weight in a dead even lane until the second
 * weight is ready. Both contributions must have passed specular_rgb. */
static int combine_lights(Image *im, const ScalarOp *ops, const unsigned char *label,
                          const TempSet *live, unsigned prev, unsigned i, unsigned at,
                          uint64_t *code) {
    const ScalarOp *a = ops+prev, *b = ops+i;
    unsigned dst = b[4].dst, base = b->a.word;
    if (a[4].dst != dst || !same_source(a->a,b->a) || i < prev+7) return 0;
    for (unsigned j = 0; j < 4; ++j)
        for (unsigned k = 0; k < 3; ++k)
            if (reads_temp(b+j,dst+k)) return 0;
    TempSet used = live[prev+7];
    if (!untouched_sum(ops,label,prev+7,i,dst,&used)) return 0;
    for (unsigned j = prev; j < i; ++j) {
        const ScalarOp *s = ops+j;
        if (s->kind != 'x' && s->dst >= base && s->dst < base+3) return 0;
    }
    unsigned r = 8;
    while (r < im->temps && live_word(used,r)) r += 2;
    if (r >= im->temps) return 0;
    const uint64_t target = (UINT64_C(63)<<22) | (UINT64_C(3)<<39);
    im->code[at] = (im->code[at+1]&~target) | (r/2<<22) | (UINT64_C(1)<<39);
    unsigned u = a->b.word, v = b->b.word;
    code[0] = UINT64_C(0x08804b803f400000) | (r/2<<6) | ((uint64_t)(u&1)<<44) | u/2;
    code[1] = (code[1]&~target) | (62u<<22) | (UINT64_C(1)<<39);
    code[2] = UINT64_C(0x18b18b80ef411100) | ((v&1)<<6) | v/2;
    code[3] = pack_xyz(b[4].addend,2);
    code[4] = UINT64_C(0x18b1898010112100) | (dst/2<<22) | base/2;
    code[5] = UINT64_C(0x18b188801008a080) | ((dst+2)/2<<22) | base/2;
    return 1;
}

/* With a Y destination, apply the X broadcast to the condition too.
 * Both the comparison and the false input must read the same scalar. */
static uint64_t clamp_x(unsigned dst, unsigned x) {
    return UINT64_C(0x38c24d0040000000) | ((uint64_t)(dst&1)<<53) |
           (1u<<(24+(dst&1))) | (dst/2<<18) | (x<<12) | x;
}

/* Hoist the XY terms to the first clamped dot on the same normal.
 * The two original Z coefficients have completed in the first DRC1
 * batch. Gather them in secondary code for a single paired multiply. */
static int split_projection(Image *im, const ScalarOp *ops, const unsigned char *label,
                            const TempSet *live, unsigned from, unsigned i, unsigned at,
                            unsigned out, unsigned pair, unsigned masks, unsigned tail,
                            const ColorSum *folded) {
    unsigned x = ops[i+1].b.word, y = ops[i+4].b.word, normal = ops[i+1].a.word;
    unsigned z = im->uniform_base+im->loaded_words+4*masks;
    if (from >= i || at < 2 || at > out || out+2 > i || pair < 8 || pair+1 >= 120 ||
        !masks || !im->mask_offset || z+2 > 120 || ((x|y|z)&1) ||
        im->load_prefix != 2 || im->load_count < 4+2*LOAD_BATCH ||
        im->load_count > 4+3*LOAD_BATCH || im->loads[2].dst != x || im->loads[4].dst != y ||
        im->loads[2].width != 3 || im->loads[4].width != 3 ||
        ops[tail+3].a.word != im->loads[1+LOAD_BATCH].dst ||
        live_word(live[i],pair) || live_word(live[i],pair+1)) return 0;
    unsigned cost = 2+3*masks;
    for (unsigned k = 0; k < masks; ++k) {
        unsigned rhs = ops[tail+4+7*k].a.word;
        if (rhs >= im->uniform_base) return 0;
        cost += rhs&1;
    }
    if (cost > 23) return 0;
    for (unsigned j = from; j < i; ++j) {
        const ScalarOp *s = ops+j;
        if (label[j] || s->target) return 0;
        if (s->kind == 'x') continue;
        if (s->width != 1 || s->dst/2 == pair/2 ||
            (s->dst >= normal && s->dst < normal+3)) return 0;
        if ((j < folded->at || j >= folded->at+folded->consume) &&
            (reads_temp(s,pair) || reads_temp(s,pair+1))) return 0;
    }
    uint64_t *w = im->code;
    if (!protect_internal(w+at-2) || !protect_internal(w+at-1)) return 0;
    memmove(w+at+2,w+at,(out-at)*sizeof *w);
    w[at]   = UINT64_C(0x18018880c03e4200) | (pair/2<<22) | x/2;
    w[at+1] = UINT64_C(0x18018900c03e4200) | (pair/2<<22) | y/2;
    w[out+2] = UINT64_C(0x18618180c0098100) | z/2;
    w[out+3] = UINT64_C(0x0824418400841000) | (pair/2<<6);
    /* Reserve the pair even if the selection tail later falls back
     * to scalar branches. emit_selects replaces this standalone pack. */
    im->projection_pack = UINT64_C(0x40800d8ea0020000) | (z<<21) | ((x+2)<<7) | (y+2);
    im->mask_words = 4*masks+2;
    im->predicates[0] = im->projection_pack;
    im->predicate_count = 1;
    return 1;
}

/* A short return reads an entire uniform, but the lighting path only
 * needs its XYZ direction. Count the original scalar uses before
 * scheduling so an additional reader prevents shortening either row. */
static int local_return_inputs(const Image *im, const ScalarOp *ops, unsigned tail) {
    unsigned n = im->load_count;
    if (!im->load_prefix || n < 18 || n > 24 || tail >= im->count ||
        !im->direction_row || im->direction_row >= n) return 0;
    unsigned row = im->direction_row;
    unsigned full = im->loads[n-3].dst, other = im->loads[row].dst;
    unsigned selector = im->loads[1+LOAD_BATCH].dst;
    if (im->loads[n-3].width != 4 || im->loads[row].width != 3 ||
        (full&1) || (row != n-1 && im->loads[n-1].dst+3 != other) || im->loads[1].offset+4 > im->uniforms) return 0;
    unsigned a = 0, b = 0;
    for (unsigned i = 0; i < im->count; ++i) {
        const ScalarOp *q = ops+i;
        Reg src[] = {q->a,q->b,q->addend};
        for (unsigned k = 0; k < 3; ++k) {
            if (src[k].bank != SA) continue;
            unsigned u = src[k].word;
            if (u >= full && u < full+4) ++a;
            if (u >= other && u < other+3) ++b;
            if (u == selector && (i < tail+3 || (i-tail-3)%7 || k)) return 0;
        }
    }
    return a == 11 && b == 3;
}

/* Match both complete return arms after branch relocation. The primary
 * load and sample use distinct registers and share one DRC0 wait.
 * The compact secondary layout depends on these being the only full
 * vector reads. Commit both rewrites together or keep the old layout. */
static void stage_return_inputs(Image *im) {
    unsigned n = im->load_count;
    if (!im->projection_pack || !im->overlap_masks || im->count < 14 ||
        im->count > MAX_CODE-2 || im->predicate_count < 2) return;
    unsigned row = im->direction_row;
    unsigned full = im->loads[n-3].dst, other = im->loads[row].dst;
    unsigned selector = im->loads[1+LOAD_BATCH].dst;
    unsigned end = im->count-11;
    uint64_t *w = im->code+end;
    const uint64_t jump = UINT64_C(0xf800004000000000);
    const uint64_t branch = UINT64_C(0xf900004000000000);
    unsigned sample = (unsigned)(w[3]>>21)&127;
    if (w[0] != (jump|11) || (w[1]&~UINT64_C(0x1fff)) != UINT64_C(0x4808c691f0038000) ||
        w[2] != (branch|6) ||
        w[3] != (UINT64_C(0xe001c404e0000080) | (sample<<21)) || (sample&1) ||
        w[4] != UINT64_C(0xf920080000000000) ||
        w[5] != (UINT64_C(0x08a4418430040000) | (sample/2<<6) | full/2) ||
        w[6] != (UINT64_C(0x08a4418430440000) | ((sample/2+1)<<6) | (full/2+1)) ||
        w[7] != (jump|3) || w[8] != (UINT64_C(0x38800520c3000000) | (full/2<<6)) ||
        w[9] != (UINT64_C(0x38800520c3040000) | ((full/2+1)<<6)) ||
        w[10] != PACK_RESULT ||
        im->predicates[0] != broadcast(0,PA,selector,7)) return;

    unsigned first = end, second = end;
    for (unsigned i = 0; i < end; ++i) {
        uint64_t v = im->code[i];
        if (v == dot_xyz(122,(Reg){SA,full},0)) first = i;
        if ((v&~(UINT64_C(127)<<21)) == (UINT64_C(0x20847010e0050880)|((uint64_t)(other&1)<<48)|other/2)) second = i;
    }
    if (first == end || second == end) return;
    unsigned shared = n == 18;
    if (shared && (im->predicate_count >= sizeof im->predicates/sizeof im->predicates[0] ||
                   im->uniform_base+im->loaded_words != selector+5)) return;
    im->code[first] = dot_xyz(122,(Reg){SA,other},0);
    im->code[second] = (im->code[second]&~UINT64_C(0x100000000003f)) | full/2;
    if (shared) {
        unsigned sa = im->uniform_base+im->loaded_words-4;
        unsigned pair = sa/2;
        /* Issue the full return load on DRC1 immediately before the
         * projection pack. The existing final wait covers it. */
        unsigned last = im->predicate_count++;
        im->predicates[last] = im->predicates[last-1];
        im->predicates[last-1] = UINT64_C(0xe8833085a0000000) |
            (sa<<21) | (im->loads[n-3].offset<<7);
        w[0] = jump|10;
        w[1] |= UINT64_C(5)<<53;
        w[2] = branch|7;
        w[3] = UINT64_C(0xe001c404e0000080);
        w[5] = UINT64_C(0x40c00dbc0f998002);
        w[6] = UINT64_C(0x40800dbcffb98000) | (pair<<8) | ((pair+1)<<1);
        w[7] = UINT64_C(0x10a4478600040f3d);
        w[8] = jump|2;
        w[9] = UINT64_C(0x40800d7ef0198000) | (pair<<8) | ((pair+1)<<1);
        --im->count;
    } else {
        uint64_t load = UINT64_C(0xe8873004a0000000) | (im->loads[n-3].offset<<7);
        w[0] = jump|13;
        w[1] |= UINT64_C(5)<<53;
        w[2] = branch|8;
        w[3] = UINT64_C(0xe001c404e0800080);
        w[4] = load;
        w[5] = UINT64_C(0xf920080000000000);
        w[6] = UINT64_C(0x40c00dbc0f998206);
        w[7] = UINT64_C(0x40800dbc0fb98002);
        w[8] = UINT64_C(0x10a4478600040f3d);
        w[9] = jump|4;
        w[10] = load;
        w[11] = UINT64_C(0xf920000000000000);
        w[12] = PACK_RESULT;
        im->count += 2;
    }
    /* Stage XY in the high end of the uniform range. After the wait
     * copy them down before the later direction and ambient loads
     * overwrite them. Z stays in the gap between these two rows. */
    im->staged_xy = im->loads[1].dst;
    im->loads[1].dst = full+1;
    im->loads[1].width = 4;
    /* Restore the displaced color when both glossy directions fit
     * in the first batch. Otherwise the displaced row is the direction. */
    if (row != n-1) {
        im->loads[1+LOAD_BATCH] = im->loads[n-1];
        im->loads[n-1] = im->loads[row];
    } else row = 1+LOAD_BATCH;
    im->loads[row] = im->loads[n-3];
    im->loads[row].dst = other;
    im->loads[row].width = 3;
    im->loads[n-3] = im->loads[n-1];
    im->loads[n-3].dst = full;
    im->predicates[0] = broadcast(0,PA,full+3,7);
    --im->load_count;
}

/* Fold the square and visibility product into a single scalar VDUAL.
 * Five scalar instructions precede the denominator MAD. The two x
 * entries are producers already eliminated by common-value reuse. */
static int pair_denominator(const ScalarOp *q, const unsigned char *label,
                            const TempSet *live, uint64_t *w, uint64_t *mad) {
    static const char kinds[] = "FxFF*x*F";
    for (unsigned k = 0; k < 8; ++k)
        if (label[k] || q[k].kind != kinds[k]) return 0;
    unsigned d = q[0].dst, left = q[2].dst, right = q[3].dst, square = q[6].dst;
    if (right >= 120 || right != q[4].dst || d == left || d == right || left == right ||
        reads_temp(q+2,d) || reads_temp(q+3,d) || reads_temp(q+3,left) ||
        !input_from(q,4,q[4].a,2) || !input_from(q,4,q[4].b,3) ||
        !input_from(q,6,q[6].a,0) || !same_source(q[6].a,q[6].b) ||
        !input_from(q,7,q[7].a,6) || !input_from(q,7,q[7].b,4) ||
        q[7].addend.bank != SA || live_word(live[5],left) ||
        live_word(live[7],d) || live_word(live[8],square)) return 0;
    const uint64_t dst = (UINT64_C(63)<<22) | (UINT64_C(3)<<39);
    static const unsigned index[] = {0,2,3,4,6};
    for (unsigned k = 0; k < 5; ++k) {
        unsigned r = q[index[k]].dst;
        if ((w[k]>>59) != (unsigned)(k>=3) ||
            (w[k]&dst) != ((r/2<<22) | (UINT64_C(1)<<(39+(r&1))))) return 0;
    }
    w[0] = (w[0]&~dst) | (62u<<22) | (UINT64_C(1)<<39);
    w[1] = (w[1]&~dst) | (61u<<22) | (UINT64_C(1)<<39);
    w[3] = UINT64_C(0x20c02c001009a480) | (right<<21) | right;
    *mad = (*mad&~UINT64_C(0x7f000)) | (61u<<12);
    return 1;
}

/* Keep the normalized vector in i0 through the final projected Z term.
 * Check both the scalar uses and the scheduled internal destinations
 * before removing either half of the spill or any reload. */
static unsigned keep_normal(uint64_t *code, const ScalarOp *ops, const unsigned char *label,
                            TempSet after, unsigned start, unsigned end, unsigned first,
                            unsigned out, unsigned r) {
    if (first+2 >= out || code[first] != (UINT64_C(0x38800d0002000f00) | (r/2<<18)) ||
        code[first+1] != (UINT64_C(0x38800d2803000f00) | ((r+1)/2<<18))) return out;
    for (unsigned k = 0; k < 3; ++k)
        if (live_word(after,r+k)) return out;
    for (unsigned j = start; j < end; ++j) {
        const ScalarOp *q = ops+j;
        if (label[j] || q->target) return out;
        if (q->kind == 'x') continue;
        if (j+3 <= end && dot_chain(q) && q[1].a.word == r &&
            !label[j+1] && !label[j+2]) {
            j += 2;
            continue;
        }
        if (q->width != 1 || (q->dst >= r && q->dst < r+3)) return out;
        for (unsigned k = 0; k < 3; ++k)
            if (reads_temp(q,r+k)) return out;
    }
    uint64_t reload = pack_xyz((Reg){TEMP,r},0);
    for (unsigned j = first+2; j+1 < out; ++j) {
        uint64_t v = code[j];
        if (v == reload) continue;
        switch (v>>59) {
        case 0: case 1: case 3:
            if (((v>>22)&63) == 60) return out;
            break;
        case 7: if (((v>>18)&63) == 60) return out; break;
        case 8: if (((v>>21)&127) == 124) return out; break;
        case 4:
            /* Only the scalar product/square and reciprocal/dot pairs.
             * VDUAL has no standalone no-schedule bit. */
            if (((v>>21)&127) >= 120 ||
                ((v & ~((UINT64_C(127)<<21)|127|(UINT64_C(3)<<30))) != UINT64_C(0x20c02c001009a480) &&
                 (v & ~((UINT64_C(127)<<21)|63|(UINT64_C(1)<<48))) != UINT64_C(0x20847010e0050880)))
                return out;
            break;
        default: return out;
        }
    }
    unsigned next = first;
    for (unsigned j = first+2; j < out; ++j) {
        if (code[j] == reload) continue;
        if (j+1 < out) protect_internal(code+j);
        code[next++] = code[j];
    }
    return next;
}

#include "surface.h"
#include "short_lighting.h"

static void schedule_vectors(Image *im, ScalarOp *ops, unsigned *pc, unsigned char *label, TempSet *live) {
    unsigned count = im->count;
    memset(label,0,count);
    for (unsigned i = 0; i < count; ++i)
        if (ops[i].target) label[ops[i].target] = 1;
    unsigned tail = count;
    for (unsigned i = count > 50 ? count-50 : 0; i < count; ++i)
        if (select_chain(im,ops,i)) { tail = i; break; }
    unsigned selections = tail < count ? select_chain(im,ops,tail) : 0;
    if (selections) {
        unsigned n = selections;
        if (im->uniform_base+im->loaded_words+4*n <= 120) im->mask_offset = 4*(n-1);
    }
    int local = selections && local_return_inputs(im,ops,tail);
    /* With room for one final full vector, fetch the return value
     * once in the secondary program, before the packed masks. */
    if (local && im->load_count == 18) {
        if (im->uniform_base+im->loaded_words+4+4*selections+2 <= 120)
            im->loaded_words += 4;
        else local = 0;
    }
    unsigned exponent = 0;
    unsigned glossy_tail = selections == 5 ? surface_lights(im,ops,tail,&exponent) : 0;
    if (glossy_tail && glossy_tail < 4 && schedule_short_lights(im,ops+tail,glossy_tail,exponent)) return;
    forward_destinations(im,ops,tail,label,live);
    physical_liveness(im,ops,live,0,NULL);
    ColorSum colors = delay_colors(im,ops,tail,label,live);
    share_products(im,ops,colors.count ? colors.at : tail,label,live,colors.weights);
    physical_liveness(im,ops,live,colors.at,colors.count ? &colors.weights : NULL);
    int mask_ready = 0;
    unsigned seed = count, previous = count;
    unsigned pair = 0, from = count, at = 0, axis = 0;
    /* A final glossy light keeps its weight live past the color sum.
     * Reserve a fresh projection pair if no folded copy releases one. */
    if (local && im->load_count == 18 && im->temps <= 118)
        pair = (im->temps+1u)&~1u;
    unsigned projection = 0, normal_pc = 0, normal_start = 0, normal_word = 0;
    unsigned block = 0, out = 0, folded = count, cached = count, first = 0, cached_word = 0;
    for (unsigned i = 0; i < count;) {
        const ScalarOp *q = ops+i;
        pc[i] = out;
        if (label[i]) block = out;
        if (q->kind == 'x') { ++i; continue; }
        if (colors.count && i == colors.at) {
            protect_internal(&im->code[out-1]); /* final clamp */
            memcpy(im->code+out,colors.code,colors.count*sizeof(uint64_t));
            out += colors.count;
            if (!colors.consume) cached = count;
            i += colors.consume ? colors.consume : 3;
            continue;
        }
        if (q->kind == '*' && i+13 <= colors.at && q->a.bank == SA && ops[i+3].kind == 'm') {
            uint64_t code[5];
            if (material_rgb(im,ops,label,live,i,&colors,code)) {
                memcpy(im->code+out,code,sizeof code);
                out += 5;
                /* The folded base-color copy releases a possible XY pair. */
                pair = q[5].dst & ~1u;
                i += 13;
                continue;
            }
        }
        unsigned selects = i == tail ? selections : 0;
        if (selects && out && protect_internal(&im->code[out-1])) {
            folded = i;
            out = emit_selects(im,out,q,selects,mask_ready);
            i = count-2; /* Keep the alpha move and the common output pack. */
            continue;
        }
        unsigned span = 1;
        while (span < 27 && i+span < count && !label[i+span]) ++span;
        if (tail < count && ((i+32 <= tail && i+38 >= tail) || i+12 == tail) && out) {
            unsigned len = tail-i, j = 0;
            while (j < len && !label[i+j] && q[j].width == 1 &&
                   !live_word(live[tail+3],q[j].dst)) ++j;
            if (j == len) {
                uint64_t code[32];
                unsigned n = len == 12 ? 0 : squared_mix(q,im->code+i,code,len);
                if (n || len == 12) {
                    unsigned size = tone_rgb(im,ops+tail-12,im->code+tail-12,live+tail-12,code+n,n != 0);
                    if (size && (n || protect_internal(&im->code[out-1]))) {
                        memcpy(im->code+out,code,(n+size)*sizeof(uint64_t));
                        out += n+size;
                        mask_ready = 2;
                        i = tail;
                        continue;
                    }
                }
            }
        }
        if (span >= 22 && q->kind == '-' && out && !label[i]) {
            uint64_t code[11];
            if (normal_rgb(q,live+i,code)) {
                int placed = out >= block+9 && place_samples(im->code+out-9,q->a,q->b,live[i+22]);
                if (placed) {
                    code[0] = pack_xyz((Reg){TEMP,4},0);
                    code[1] &= ~UINT64_C(63);
                    code[2] &= ~UINT64_C(63);
                    code[3] = (code[3]&~UINT64_C(63)) | 1u;
                }
                if (protect_internal(&im->code[out-1])) {
                    if (placed && keep_alpha(im,ops,label,i,tail,im->code+out-9)) {
                        memmove(im->code+out-5,im->code+out-4,3*sizeof(uint64_t));
                        out -= 2;
                    }
                    unsigned next = 22;
                    while (next < span && q[next].kind == 'x') ++next;
                    int paired = next+2 <= span && pair_normal_scale(im,q,next,live+i,code);
                    unsigned size = paired ? 11 : 9;
                    memcpy(im->code+out,code,size*sizeof *code);
                    out += size;
                    i += paired ? next+2 : 22;
                    cached = paired ? i : count;
                    if (paired) {
                        first = out-2;
                        cached_word = q[19].dst;
                        normal_pc = first;
                        normal_start = i;
                        normal_word = cached_word;
                    }
                    continue;
                }
            }
        }
        if (span >= 15 && q->kind == '*' && !label[i] && out) {
            uint64_t code[11];
            if (paired_scales(q,im->code+i,live[i+15],code) && protect_internal(&im->code[out-1])) {
                memcpy(im->code+out,code,sizeof code);
                out += 11;
                reuse_complement(im,ops,label,i,colors.count ? colors.at : tail);
                cached = count;
                i += 15;
                continue;
            }
        }
        if (span >= 11 && q->kind == 'm') {
            uint64_t code[5];
            unsigned n = shifted_samples(im,i,q,live+i+11,code);
            if (n) {
                memcpy(im->code+out,code,n*sizeof(uint64_t));
                out += n;
                cached = count;
                i += 11;
                continue;
            }
        }
        /* VSUB can compare an odd uniform component directly with
         * constant-bank zero. Elide the zero producer only if it dies. */
        if (span >= 4 && q->kind == 'c' && q->dst >= 8 &&
            ((im->code[i]>>15)&7) == 4 && !live_word(live[i+4],q->dst) &&
            q[1].kind == 'm' && q[1].dst == 4 && q[1].a.bank == SA && (q[1].a.word&1) &&
            q[2].kind == 'm' && q[2].dst == 6 && q[2].a.bank == TEMP &&
            q[2].a.word == q->dst && im->code[i+3] == UINT64_C(0x4808868100038103) &&
            !live_word(live[i+4],4) && !live_word(live[i+4],6)) {
            im->code[out++] = UINT64_C(0x48a9c691d0038000) | (q[1].a.word/2<<7);
            i += 4;
            continue;
        }
        if (span >= 6 && q->kind == 'c' && ((im->code[i]>>15)&7) == 4) {
            unsigned xy = offset_literal(im,q,live+i+5);
            if (xy) {
                im->code[out++] = UINT64_C(0x08244184b0841000) | xy/2;
                im->code[out++] = im->code[i+5];
                if (span >= 14 && independent_samples(q+5,im->code+i+5,7) &&
                    q[7].kind == 'c' && ((im->code[i+7]>>15)&7) == 4) {
                    unsigned next = offset_literal(im,q+7,live+i+12);
                    if (next) {
                        im->code[out++] = UINT64_C(0x08244184b0841000) | next/2;
                        im->code[out++] = im->code[i+12];
                        im->code[out++] = im->code[i+13];
                        i += 14;
                        continue;
                    }
                }
                i += 6;
                continue;
            }
        }
        if (span >= 3 && !label[i] && q->kind == 'm' && q[1].kind == 'm' &&
            q[2].kind == 'm' && q->a.bank == SA && !(q->a.word&1) &&
            adjacent(q->a,q[1].a) && adjacent(q[1].a,q[2].a) &&
            q->dst >= 8 && !(q->dst&1) && q[1].dst == q->dst+1 && q[2].dst == q->dst+2)
            seed = i;
        if (out && !label[i] && i < tail && (q->kind == '-' || q->kind == '*')) {
            uint64_t code[8];
            unsigned size = 0;
            unsigned len = specular_rgb(q,span < tail-i ? span : tail-i,live+i,im->code+i,code,&size);
            if (len && protect_internal(&im->code[out-1])) {
                /* A uniform seed that reaches the blend untouched can
                 * feed VPCK directly, eliminating its two staging moves. */
                if (len == 15 && seed < i && ops[seed].dst == q[12].dst &&
                    pc[seed] > block && pc[seed]+2 < out && pc[seed+2] == pc[seed]+1) {
                    unsigned at = pc[seed], dst = q[12].dst;
                    TempSet used = {0};
                    if (untouched_sum(ops,label,seed+3,i+12,dst,&used) &&
                        protect_internal(&im->code[at-1])) {
                        code[5] = pack_xyz(ops[seed].a,2);
                        memmove(im->code+at,im->code+at+2,(out-at-2)*sizeof *code);
                        out -= 2;
                    }
                }
                seed = count;
                if (len == 7 && previous < i && pc[previous] >= block &&
                    pc[previous]+5 < out && combine_lights(im,ops,label,live,previous,i,pc[previous],code)) {
                    if (((im->code[pc[previous]]>>22)&63) == pair/2) pair = 0;
                    unsigned at = pc[previous];
                    memmove(im->code+at+1,im->code+at+5,(out-at-5)*sizeof *code);
                    out -= 4;
                    size = 6;
                    previous = count;
                } else previous = len == 7 ? i : count;
                memcpy(im->code+out,code,size*sizeof(uint64_t));
                out += size;
                cached = count;
                i += len;
                continue;
            }
        }
        unsigned dot = reciprocal_dot(im,ops,i,tail,label,live);
        if (dot && out && protect_internal(&im->code[out-1])) {
            uint64_t mad = im->code[i], mul = im->code[i+2];
            Reg uniform = ops[dot+1].b;
            if (!reuse_xyz(im,ops,label,cached,i,first,out,cached_word,ops[dot+1].a.word))
                im->code[out++] = pack_xyz(ops[dot+1].a,0);
            else if (i >= 7 && out >= block+6 && first <= out-5 &&
                     pair_denominator(ops+i-7,label+i-7,live+i-7,im->code+out-5,&mad))
                --out;
            im->code[out++] = (mad & ~((UINT64_C(63)<<22)|(UINT64_C(3)<<39))) |
                              (UINT64_C(62)<<22) | (UINT64_C(1)<<39) | (UINT64_C(1)<<43);
            im->code[out++] = UINT64_C(0x20847010e0050880) | (6u<<21) |
                              ((uint64_t)(uniform.word&1)<<48) | uniform.word/2;
            im->code[out++] = (mul & ~UINT64_C(63)) | 62u;
            for (unsigned j = dot; j < dot+3; ++j) ops[j].kind = 'x';
            ops[dot+3].a.word = 6;
            im->code[dot+3] = (im->code[dot+3] & ~((UINT64_C(1)<<44)|63u)) | 3u;
            cached = count;
            i += 3;
            continue;
        }
        /* The last reciprocal can fetch the first selection mask in
         * parallel. Move the other two reciprocals above the final add
         * only when neither uses its result or clobbers an input. */
        if (i+7 == tail && tail < count && span >= 7 && !label[i] &&
            q->kind == '+' && q->dst >= 8 && !reads_temp(q,4) && !reads_temp(q,5) &&
            divisions(q+1,6) == 3 && !reads_temp(q+1,q->dst) && !reads_temp(q+2,q->dst) &&
            !reads_temp(q+3,q->dst) && !reads_temp(q+4,q->dst) &&
            q[5].a.bank == TEMP && q[5].a.word == q->dst &&
            !(im->code[i+5] & (UINT64_C(1)<<41)) && !reads_temp(q+6,q->dst) &&
            !live_word(live[tail],q->dst) && !(live[tail].bits[0]&0x70u) &&
            q[2].dst != q->dst && q[4].dst != q->dst &&
            !((im->uniform_base+im->loaded_words)&1)) {
            uint64_t add = im->code[i], mul = im->code[i+2];
            ScalarOp pair[] = {q[2],q[4]};
            pair[1].b.word = 5;
            if (pack_xy(pair,&mul)) {
                uint64_t last = im->code[i+6] + 1;
                im->code[out++] = im->code[i+1];
                im->code[out++] = (im->code[i+3]+1) | (UINT64_C(1)<<43);
                im->code[out++] = (add & ~((UINT64_C(63)<<22)|(UINT64_C(3)<<39))) |
                                  (62u<<22) | (UINT64_C(1)<<39) | (UINT64_C(1)<<43);
                im->code[out++] = UINT64_C(0x20807400d0150b80) | (6u<<21) |
                                  ((uint64_t)!!im->mask_offset<<50) |
                                  (im->uniform_base+im->loaded_words+im->mask_offset)/2;
                im->code[out++] = mul | (UINT64_C(1)<<43);
                im->code[out++] = last | (UINT64_C(1)<<43);
                mask_ready = 1;
                i += 7;
                continue;
            }
        }
        /* VMOVC preserves the original ordered test (x < 0 ? 0 : x).
         * An even source exposes the scalar through the X swizzle. */
        if (q->kind == 'M' && q->a.bank == TEMP && !(q->a.word&1)) {
            unsigned x = q->a.word/2;
            im->code[out++] = clamp_x(q->dst,x);
            ++i;
            continue;
        }
        unsigned batch = divisions(q,span);
        if (batch >= 2 && !(live[i+2*batch].bits[0] & 0x70u)) {
            uint64_t mul[3];
            for (unsigned j = 0; j < batch; ++j) {
                mul[j] = im->code[i+2*j+1] + j/2 + ((uint64_t)(j&1)<<44);
                im->code[out++] = im->code[i+2*j] + (j/2<<21) + (j&1);
            }
            ScalarOp pair[] = {q[1],q[3]};
            pair[1].b.word = 5;
            int merged = pack_xy(pair,mul);
            im->code[out++] = mul[0];
            if (!merged) im->code[out++] = mul[1];
            if (batch == 3) im->code[out++] = mul[2];
            i += 2*batch;
        } else if (span >= 3 && q[0].kind == 'm' && q[1].kind == 'm' &&
            q[0].dst == 4 && q[1].dst == 5 && q[2].kind == 's' &&
            q[0].a.bank == PA && q[0].a.word == 0 && adjacent(q[0].a,q[1].a)) {
            /* Use the interpolator directly instead of staging PA0.xy in r4. */
            im->code[out++] = (im->code[i+2] & ~UINT64_C(0x8000)) | (UINT64_C(1)<<34);
            i += 3;
        } else if (span >= 3 && q[0].kind == 'm' && q[1].kind == 'm' &&
                   q[0].dst == 4 && q[1].dst == 6 &&
                   (im->code[i+2] == UINT64_C(0x4808868100038103) ||
                    im->code[i+2] == UINT64_C(0x48088a8100038103)) &&
                   (q[0].a.word%2 || !(q[1].a.word%2)) &&
                   !(q[1].a.bank == TEMP && q[1].a.word == 4)) {
            /* VTST selects one channel for both operands, or broadcasts
             * the second source's X channel. r4/r6 are ABI scratch. */
            Reg a = q[0].a, b = q[1].a;
            im->code[out++] = (im->code[i+2] & ~UINT64_C(0x3fff)) |
                ((uint64_t)(a.word&1)<<36) | ((uint64_t)!(b.word&1)<<46) |
                ((uint64_t)a.bank<<30) | ((uint64_t)b.bank<<28) |
                (a.word/2<<7) | b.word/2;
            i += 3;
        } else if (span >= 3 && dot_chain(q) && out && !label[i] && protect_internal(&im->code[out-1])) {
            Reg normal = q[1].a;
            if (!reuse_xyz(im,ops,label,cached,i,first,out,cached_word,normal.word)) {
                first = out;
                im->code[out++] = pack_xyz(normal,0);
                cached = i+3;
                cached_word = normal.word;
            }
            if (span >= 6 && dot_chain(q+3) && normal.word == q[4].a.word) {
                /* Issue the first dot alongside the next uniform vector
                 * load. Slots 0/1 read i0/i1, U reads SA, i2 gets XYZ. */
                uint64_t samples[5];
                int projected = span >= 20 && project_samples(im,i,q,live+i,samples);
                if (projected && axis == normal.word && at >= block &&
                    split_projection(im,ops,label,live,from,i,at,out,pair,selections,tail,&colors)) {
                    out += 4;
                    if (im->temps < pair+2) im->temps = pair+2;
                    if (normal_pc && normal_pc >= block && normal_pc+2 <= at && normal_word == normal.word) {
                        unsigned next = keep_normal(im->code,ops,label,live[i+6],normal_start,i,normal_pc,out,normal_word);
                        if (next < out && normal_word == 19) projection = next-normal_pc+1;
                        out = next;
                    }
                    memcpy(im->code+out,samples,sizeof samples);
                    out += 5;
                    cached = count;
                    i += 20;
                    continue;
                }
                unsigned d = q[3].dst;
                int direct = span >= 7 && q[6].kind == 'm' && q[6].a.bank == TEMP &&
                             q[6].a.word == d && q[6].dst >= 8 && !live_word(live[i+7],d);
                /* Consume both dots immediately in i1, skipping the uniform
                 * pack and the move of the second result. The first clamp
                 * may move ahead of the second dot only if the normal
                 * survives and neither raw result has another consumer. */
                if (!projected && direct && span >= 9 && q[7].kind == 'M' && q[8].kind == 'M' &&
                    q[7].a.bank == TEMP && q[7].a.word == q->dst &&
                    q[8].a.bank == TEMP && q[8].a.word == q[6].dst &&
                    q->dst != d && q->dst != q[6].dst && q[7].dst != q[6].dst &&
                    (q->dst < normal.word || q->dst >= normal.word+3) &&
                    (q[7].dst == q->dst || !live_word(live[i+8],q->dst)) &&
                    (q[8].dst == q[6].dst || !live_word(live[i+9],q[6].dst))) {
                    im->code[out++] = dot_xyz(122,q[1].b,0);
                    im->code[out++] = clamp_x(q[7].dst,61);
                    im->code[out++] = dot_xyz(122,q[4].b,0);
                    im->code[out++] = clamp_x(q[8].dst,61);
                    i += 9;
                    continue;
                }
                unsigned dx = projected ? 4 : q->dst;
                im->code[out++] = pack_xyz(q[1].b,1);
                im->code[out++] = UINT64_C(0x20841510e0161380) | ((uint64_t)(q[4].b.word&1)<<48) |
                                  (dx<<21) | q[4].b.word/2;
                if (projected) {
                    im->code[out++] = dot_xyz(5,normal,2);
                    if (normal_pc && normal_pc >= block && normal_pc+2 <= at && normal_word == normal.word)
                        out = keep_normal(im->code,ops,label,live[i+6],normal_start,i,normal_pc,out,normal_word);
                    memcpy(im->code+out,samples,sizeof samples);
                    out += 5;
                    cached = count;
                    i += 20;
                    continue;
                }
                im->code[out++] = dot_xyz(direct ? q[6].dst : d,normal,2);
                cached = count;
                i += direct ? 7 : 6;
            } else {
                const ScalarOp *clamp = q+3;
                if (span >= 4 && clamp->kind == 'M' &&
                    clamp->a.bank == TEMP && clamp->a.word == q->dst &&
                    (clamp->dst == q->dst || !live_word(live[i+4],q->dst)) &&
                    protect_internal(&im->code[out-1])) {
                    im->code[out++] = dot_xyz(122,q[1].b,0);
                    im->code[out++] = clamp_x(clamp->dst,61);
                    if (pair && from == count && (normal.word+2 < pair || normal.word > pair+1) &&
                        clamp->dst/2 != pair/2 && (clamp->dst < normal.word || clamp->dst >= normal.word+3)) {
                        from = i+4;
                        at = out;
                        axis = normal.word;
                    }
                    i += 4;
                } else {
                    im->code[out++] = dot_xyz(q->dst,q[1].b,0);
                    i += 3;
                }
            }
        } else {
            uint64_t w = im->code[i];
            i += span >= 2 && pack_xy(q,&w) ? 2 : 1;
            im->code[out++] = w;
        }
    }
    for (unsigned i = 0; i < folded; ++i)
        if (ops[i].target) im->code[pc[i]] |= pc[ops[i].target]-pc[i];
    im->count = out;
    layout_returns(im,ops,pc,folded,&normal_pc);
    if (local) stage_return_inputs(im);
    if (glossy_tail == 4) schedule_final_gloss(im,exponent);
    else if (projection) schedule_surface(im,ops,count,normal_start,normal_pc-1,projection);
}
