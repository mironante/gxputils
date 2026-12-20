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
        q[1].a.bank != TEMP || q[1].b.bank != SA || (q[1].b.word&1) ||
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

static void schedule_vectors(Image *im, const ScalarOp *ops, unsigned *pc, unsigned char *label) {
    unsigned count = im->count;
    memset(label,0,count);
    for (unsigned i = 0; i < count; ++i)
        if (ops[i].target) label[ops[i].target] = 1;
    unsigned out = 0;
    for (unsigned i = 0; i < count;) {
        const ScalarOp *q = ops+i;
        pc[i] = out;
        unsigned span = 1;
        while (span < 6 && i+span < count && !label[i+span]) ++span;
        if (span >= 3 && q[0].kind == 'm' && q[1].kind == 'm' &&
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
        } else if (span >= 3 && dot_chain(q)) {
            Reg normal = q[1].a;
            im->code[out++] = pack_xyz(normal,0);
            if (span == 6 && dot_chain(q+3) && normal.word == q[4].a.word) {
                /* Issue the first dot alongside the next uniform vector
                 * load. Slots 0/1 read i0/i1, U reads SA, i2 gets XYZ. */
                im->code[out++] = pack_xyz(q[1].b,1);
                im->code[out++] = UINT64_C(0x20841510e0161380) |
                                  (q->dst<<21) | q[4].b.word/2;
                im->code[out++] = dot_xyz(q[3].dst,normal,2);
                i += 6;
            } else {
                im->code[out++] = dot_xyz(q->dst,q[1].b,0);
                i += 3;
            }
        } else {
            uint64_t w = im->code[i];
            i += span >= 2 && pack_xy(q,&w) ? 2 : 1;
            im->code[out++] = w;
        }
    }
    for (unsigned i = 0; i < count; ++i)
        if (ops[i].target) im->code[pc[i]] |= pc[ops[i].target]-pc[i];
    im->count = out;
}
