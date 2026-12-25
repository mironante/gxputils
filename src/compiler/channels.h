/* Convert an early return and its fallthrough to a predicated half pack.
 * Check both complete arms before removing any control flow. */
static int schedule_select(Image *im) {
    if (!im->iterator || im->query || im->uniforms != 8 ||
        (im->count != 15 && im->count != 16) ||
        im->code[im->count-1] != UINT64_C(0x40c40d7e00198002)) return 0;
    const uint64_t *p = im->code+im->count-14;
    if (p[3] != UINT64_C(0xfd00004000000006) || p[8] != UINT64_C(0xf800004000000005)) return 0;
    for (unsigned i = 0; i < 8; ++i)
        if (p[4+i+(i>=4)] != move_word((Reg){TEMP,i%4},(Reg){SA,i})) return 0;
    unsigned y = p[0] == move_word((Reg){TEMP,4},(Reg){PA,1});
    if (!y && p[0] != move_word((Reg){TEMP,4},(Reg){PA,0})) return 0;
    unsigned gt = p[2] == UINT64_C(0x48088a8100038103);
    if (!gt && p[2] != UINT64_C(0x4808868100038103)) return 0;
    uint64_t test;
    unsigned both = 0, preserve = 0;
    if (im->count == 16) {
        if (p[1] != move_word((Reg){TEMP,6},(Reg){TEMP,8})) return 0;
        if (p[-1] == UINT64_C(0x0883108091120001)) test = UINT64_C(0x4889868190038000);
        else if (p[-1] == UINT64_C(0x0883108091168001)) test = UINT64_C(0x4889868190038002);
        else return 0;
    } else if (p[1] == move_word((Reg){TEMP,6},(Reg){PA,!y})) {
        both = 1;
        test = y ? UINT64_C(0x48888681a0038000) : UINT64_C(0x488cc691a0008000);
    } else if (p[1] == move_word((Reg){TEMP,6},(Reg){SA,8}) && im->literal_count == 1) {
        uint32_t bits = im->literals[0];
        if (bits == 0x3f000000 || bits == 0x3e000000) {
            test = UINT64_C(0x488986819003800c) + (bits == 0x3e000000);
            im->literal_count = 0;
        } else test = UINT64_C(0x48888681b0038004);
    } else if (p[1] == move_word((Reg){TEMP,6},(Reg){SA,0})) {
        test = UINT64_C(0x48888681b0038000);
        preserve = 1;
    } else return 0;
    /* If the comparison reads SA0, place the prepacked result in SA2. */
    im->predicates[0] = UINT64_C(0x40840d7ea0198002) | (preserve<<22);
    im->predicate_count = im->secondary_has_end = 1;
    im->code[1] = (test | ((uint64_t)y<<46) | ((uint64_t)y<<36)) + ((uint64_t)gt<<42);
    im->code[2] = UINT64_C(0x38800422c5000000) | (preserve<<6);
    im->code[3] = UINT64_C(0x45800d7ef0198206);
    im->count = 4;
    im->temps = 0;
    im->pa = both || y ? 2 : 4;
    im->extended = 1;
    return 1;
}

typedef struct { Reg lane[4]; } Channels;

static int split_channels(const ScalarOp *ops, Channels value, char kind, Channels *a, Channels *b) {
    for (unsigned i = 0; i < 4; ++i) {
        Reg r = value.lane[i];
        if (r.bank != TEMP || !r.word || ops[r.word].kind != kind) return 0;
        a->lane[i] = ops[r.word].a;
        b->lane[i] = ops[r.word].b;
    }
    return 1;
}

static int vector_at(Channels v, unsigned bank, unsigned start) {
    for (unsigned i = 0; i < 4; ++i)
        if (v.lane[i].bank != bank || v.lane[i].word != start+i) return 0;
    return 1;
}

static int uniform_vector(const Image *im, Channels v) {
    unsigned start = v.lane[0].word;
    return !(start&3) && start+4 <= im->uniforms && vector_at(v,SA,start);
}

static void secondary_pair(Image *im, char kind, unsigned a, unsigned b) {
    uint64_t op = (kind == '*' ? 0 : 4096) | ((uint64_t)(kind == '-')<<37);
    im->predicates[0] = UINT64_C(0x08a44186a0040000) | op | (a/2<<6) | b/2;
    im->predicates[1] = UINT64_C(0x08c0418aa0440000) | op | ((a/2+1)<<6) | (b/2+1);
    im->predicate_count = 2;
}

/* Factor repeated weights out of the uniform sum. This reassociates
 * floating-point additions and products in the same way as SDK -O3. */
static int weighted_sum(Image *im, const ScalarOp *ops, Channels value) {
    unsigned rows[16], weights[16], n = 0;
    Channels left, right;
    for (;;) {
        int more = split_channels(ops,value,'+',&left,&right);
        Channels term = more ? right : value;
        Reg scale;
        if (n == 16 || !color_splat(ops,term.lane,'*',&scale) || scale.bank != PA ||
            !uniform_vector(im,term)) return 0;
        rows[n] = term.lane[0].word;
        weights[n++] = scale.word;
        if (!more) break;
        value = left;
    }
    if (n < 2) return 0;
    if (n == 2 && weights[0] == weights[1] && rows[0] != rows[1]) {
        unsigned y = weights[0];
        secondary_pair(im,'+',rows[1],rows[0]);
        im->code[1] = UINT64_C(0xf800094000000000);
        im->code[2] = load_vector(0,1,0);
        im->code[3] = color_input(1,1u<<y,0);
        im->code[4] = UINT64_C(0x10a4078600040f3d) | ((uint64_t)y<<44);
        im->count = 5;
        im->pa = y ? 2 : 4;
        return 1;
    }
    unsigned first = n-1;
    for (unsigned j = 0; j < n; ++j)
        if (weights[first-j] != (weights[first] ^ (j&1))) return 0;
    if (n == 2 && rows[0] == rows[1]) {
        /* Both terms reference one row. Drop unused trailing parameters
         * without changing any referenced resource index. */
        while (im->num && im->params[im->num-1].resource > rows[0])
            im->uniforms = im->params[--im->num].resource;
        im->code[1] = UINT64_C(0xf800094000000000);
        im->code[2] = f32_mul(120,weights[1],weights[0]) | UINT64_C(0xa0001000);
        im->code[3] = load_vector(1,1,rows[0])&~(UINT64_C(1)<<54);
        im->code[4] = UINT64_C(0x10a4078600040f7c);
        im->count = 5;
        return 1;
    }
    /* Factor a vector shared between the two UV components. */
    if (n == 3 && rows[0] == rows[1] && rows[1] != rows[2]) {
        im->code[1] = UINT64_C(0xf800094000000000);
        im->code[2] = f32_mul(120,weights[2],weights[1]) | UINT64_C(0xa0001000);
        im->code[3] = UINT64_C(0x08a40f84ef440000) | (rows[2]/2<<6) | ((uint64_t)weights[2]<<44);
        im->code[4] = load_vector(2,1,rows[0])&~(UINT64_C(1)<<54);
        im->code[5] = UINT64_C(0x04a082820003ef3d);
        im->count = 6;
        return 1;
    }
    /* When the same weighted input is used twice, accumulate it in I1
     * and reserve the other vector in I2 for the final half MAD. */
    if ((n == 3 || n == 4) &&
        rows[first] == rows[first-2] && rows[first] != rows[first-1]) {
        unsigned a = rows[first]/2, b = rows[first-1];
        unsigned x = weights[first], y = 1-x;
        int combine = n == 4 && rows[0] != b;
        if (combine) {
            secondary_pair(im,'+',b,rows[0]);
            for (unsigned j = 0; j < 2; ++j) im->predicates[j] += (uint64_t)(b/2)<<22;
        }
        uint64_t *q = im->code+1;
        *q++ = UINT64_C(0xf800094000000000);
        *q++ = color_input(0,3,1);
        *q++ = UINT64_C(0x08a40f84cf44003c) | ((uint64_t)x<<44) | (a<<6);
        *q++ = UINT64_C(0x18b18f80cf411100) | (x<<18) | a;
        uint64_t load = load_vector(2,1,b);
        *q++ = n == 4 && !combine ? load : load&~(UINT64_C(1)<<54);
        if (n == 4 && !combine) *q++ = UINT64_C(0x18b187800f41113e) | (y<<18);
        *q++ = combine ? UINT64_C(0x048092820003cfbd) | (y<<18) :
                         UINT64_C(0x04a082820003ef3d) | (y<<20);
        im->count = (unsigned)(q-im->code);
        return 1;
    }
    if (n > 2) {
        if (weights[first] || rows[first]) return 0;
        /* SA0 is overwritten before the primary program starts. */
        for (unsigned j = 1; j < n; j += 2) if (!rows[first-j]) return 0;
        if (n == 5 && !rows[2] && !rows[0] && im->uniforms < 120) {
            /* Replace three equal addends with an SA scalar multiplier. */
            im->literals[im->literal_count++] = 0x40400000;
            im->predicates[0] = UINT64_C(0x08a40186a0040000) | im->uniforms/2;
            im->predicates[1] = UINT64_C(0x08c0018aa0440040) | im->uniforms/2;
            im->predicate_count = 2;
        } else if (n <= 4) secondary_pair(im,'+',0,rows[first-2]);
        else {
            uint64_t *s = im->predicates;
            *s++ = UINT64_C(0xf800094000000000);
            *s++ = load_vector(0,0,rows[first-2]) | (UINT64_C(1)<<54);
            unsigned last = first&1;
            for (unsigned j = first; j > last; j -= 2)
                if (j != first-2) *s++ = UINT64_C(0x08a44f848f04103c) | (rows[j]/2<<6);
            *s++ = UINT64_C(0x18a18186801d0100) | rows[last]/2;
            *s++ = UINT64_C(0x08804182204d1f00) | (rows[last]/2+1);
            im->predicate_count = (unsigned)(s-im->predicates);
        }
    }
    uint64_t *q = im->code+1;
    *q++ = UINT64_C(0xf800094000000000);
    *q++ = color_input(0,3,1);
    unsigned start = n == 2 ? first : first-1;
    *q++ = UINT64_C(0x08a40f84cf44003c) | ((uint64_t)weights[start]<<44) | (rows[start]/2<<6);
    for (unsigned j = 3; j < n; j += 2)
        *q++ = UINT64_C(0x18b18f80cf451100) | rows[first-j]/2;
    *q++ = load_vector(2,1,n == 2 ? rows[0] : 0)&~(UINT64_C(1)<<54);
    *q++ = n == 2 || im->literal_count ? UINT64_C(0x04a082820003ef3d) | (weights[0]<<20) :
                                        UINT64_C(0x048092820003cfbd);
    im->count = (unsigned)(q-im->code);
    return 1;
}

/* Non-dependent samples occupy PA0..3 in the scalar input. The combined
 * query places XY first, while a separate X iterator follows the sample. */
static int sample_vectors(Image *im, const ScalarOp *ops, Channels v) {
    Channels a,b;
    Reg scale = {0}, bias = {0};
    int add = color_splat(ops,v.lane,'+',&bias);
    int mul = color_splat(ops,v.lane,'*',&scale);
    uint64_t *q = im->code+2;
    if (!add && !mul && split_channels(ops,v,'+',&a,&b)) {
        if (a.lane[0].bank == SA) { Channels t = a; a = b; b = t; }
        if (!uniform_vector(im,b)) return 0;
        if (color_splat(ops,a.lane,'*',&scale) && scale.bank == PA && scale.word >= 4 &&
            vector_at(a,PA,0)) {
            unsigned y = scale.word == 5;
            *q++ = color_input(0,1u<<y,1) | (y ? 0 : 128);
            *q++ = load_vector(1,1,b.lane[0].word);
            *q++ = load_vector(2,0,y ? 2 : 0);
            *q++ = UINT64_C(0x04a082820003ef3d) | (y<<20);
            im->pa = y ? 6 : 5;
            im->flags |= 0x1000;
            im->count = (unsigned)(q-im->code);
            return 1;
        }
        if (!vector_at(a,PA,0)) return 0;
        *q++ = load_vector(0,1,b.lane[0].word);
        *q++ = load_vector(1,0,0);
        *q++ = UINT64_C(0x10a4478600041f7c);
        im->iterator = 0;
    } else {
        if ((!add && !mul) || (mul && (scale.bank != PA || scale.word < 4)) ||
            (add && (bias.bank != PA || bias.word < 4))) return 0;
        unsigned x = scale.word == 5, y = bias.word == 5;
        unsigned mask = (add ? 1u<<y : 0) | (mul ? 1u<<x : 0);
        unsigned tex = mask == 1 ? 0 : 2;
        if (vector_at(v,PA,0)) {
            *q++ = color_input(0,mask,1) | (tex ? 0 : 128);
            *q++ = load_vector(1,0,tex);
            if (mul && add)
                *q++ = UINT64_C(0x04a002820003df3c) | (x<<20) | ((uint64_t)y<<45);
            else
                *q++ = UINT64_C(0x10a4078600040f7c) | ((uint64_t)(mask == 2)<<44) | (add ? 4096 : 0);
        } else if (mul && !add && split_channels(ops,v,'*',&a,&b) &&
                   vector_at(a,PA,0) && uniform_vector(im,b)) {
            *q++ = UINT64_C(0x08a40f84ef040000) | ((uint64_t)x<<44) |
                   (b.lane[0].word/2<<6) | (tex ? 0 : 2);
            *q++ = load_vector(1,0,tex);
            *q++ = UINT64_C(0x10a4478600040f3d);
        } else return 0;
        im->pa = tex ? 6 : 5;
        im->flags |= 0x1000;
    }
    im->count = (unsigned)(q-im->code);
    return 1;
}

static int schedule_channels(Image *im, const ScalarOp *ops, const Reg *values) {
    Channels v,a,b;
    memcpy(v.lane,values,sizeof v.lane);
    if (im->query) {
        if (!sample_vectors(im,ops,v)) return 0;
    } else if (v.lane[0].bank == TEMP && v.lane[0].word) {
        char kind = ops[v.lane[0].word].kind;
        if (!split_channels(ops,v,kind,&a,&b)) return 0;
        if (uniform_vector(im,a) && uniform_vector(im,b)) {
            secondary_pair(im,kind,a.lane[0].word,b.lane[0].word);
            im->iterator = 0;
            im->pa = 2;
            im->flags = 0x180001;
            im->uniform_output = 1;
            im->code[1] = UINT64_C(0x40800d7ef0198002);
            im->count = 2;
        } else if (kind == '+' && uniform_vector(im,b)) {
            Reg scale;
            if (!color_splat(ops,a.lane,'*',&scale) || scale.bank != PA || !uniform_vector(im,a)) return 0;
            im->code[1] = UINT64_C(0xf800094000000000);
            im->code[2] = load_vector(0,1,a.lane[0].word);
            im->code[3] = color_input(1,1u<<scale.word,1);
            im->code[4] = load_vector(2,1,b.lane[0].word)&~(UINT64_C(1)<<54);
            im->code[5] = UINT64_C(0x04a082820003cf7e) | (scale.word<<20);
            im->count = 6;
            im->pa = scale.word ? 2 : 4;
            im->flags |= 4;
        } else if (kind == '*' || (kind == '+' && b.lane[0].bank == PA)) {
            Reg last;
            if (!color_splat(ops,v.lane,kind,&last) || last.bank != PA ||
                !split_channels(ops,v,'*',&a,&b) || !uniform_vector(im,a)) return 0;
            unsigned y = last.word, mask = 1u<<y;
            if (kind == '*') {
                if (!color_splat(ops,v.lane,'*',&last) || last.bank != PA) return 0;
                mask |= 1u<<last.word;
                im->code[2] = color_input(0,mask,1);
                im->code[3] = UINT64_C(0x08a40784cf44003c) | (a.lane[0].word/2<<6) | ((uint64_t)y<<44);
                im->code[4] = UINT64_C(0x10a4078600040f7c) | ((uint64_t)last.word<<44);
                im->count = 5;
            } else {
                if (!uniform_vector(im,b)) return 0;
                im->code[2] = load_vector(0,1,a.lane[0].word);
                im->code[3] = load_vector(1,1,b.lane[0].word);
                im->code[4] = color_input(2,mask,0);
                im->code[5] = UINT64_C(0x04a012820003cf7e) | ((uint64_t)y<<45);
                im->count = 6;
            }
            im->code[1] = UINT64_C(0xf800094000000000);
            im->pa = mask == 1 ? 4 : 2;
            im->flags |= 4;
        } else if (kind == '+' && weighted_sum(im,ops,v)) im->flags |= 4;
        else return 0;
    } else return 0;
    im->temps = 0;
    im->extended = 1;
    return 1;
}
