/* Match the scalar dataflow of a refracted ray and a straight ray.
 * Value numbers follow moves, so the matcher does not depend on a
 * particular temporary assignment. No code changes until the output
 * pack and both sample dependencies have been checked. */
static unsigned ray_clamp(ScalarTrace *t, unsigned value, unsigned bound, int upper) {
    trace_moves(t);
    unsigned i = t->pc;
    if (t->failed || i+3 > t->image->count) {
        t->failed = 1;
        return 0;
    }
    const ScalarOp *q = t->ops+i;
    uint64_t test = upper ? UINT64_C(0x48088a8100038103) : UINT64_C(0x4808868100038103);
    if (t->value[4] != value || t->value[6] != bound || t->image->code[i] != test ||
        q[1].kind != '?' || q[1].target != i+3 || q[2].kind != 'm' ||
        t->value[q[2].dst] != value || trace_input(t,q[2].a) != bound) t->failed = 1;
    t->pc += 3;
    return t->value[q[2].dst] = TRACE_VALUE+i;
}

static unsigned ray_sample(ScalarTrace *t, const unsigned *p, int clamp) {
    unsigned coord[2];
    for (unsigned k = 0; k < 2; ++k) {
        unsigned v = trace_op(t,'*',21+k,p[k],0);
        unsigned inv = trace_op(t,'r',p[2],0,0);
        coord[k] = trace_op(t,k ? 'N' : 'F',v,inv,20);
    }
    if (clamp) for (unsigned k = 0; k < 2; ++k) {
        coord[k] = ray_clamp(t,coord[k],23,0);
        coord[k] = ray_clamp(t,coord[k],24,1);
    }
    trace_moves(t);
    unsigned i = t->pc;
    if (t->failed || i+2 > t->image->count || t->value[4] != coord[0] || t->value[5] != coord[1] ||
        t->ops[i].kind != 's' || t->ops[i].dst > 116 || (t->image->code[i]&~(UINT64_C(127)<<21)) != UINT64_C(0xe001c400e0008400) ||
        t->image->code[i+1] != UINT64_C(0xf920080000000000)) {
        t->failed = 1;
        return 0;
    }
    unsigned base = TRACE_VALUE+MAX_CODE*(clamp ? 1 : 2);
    for (unsigned k = 0; k < 4; ++k) t->value[t->ops[i].dst+k] = base+k;
    t->pc += 2;
    return base;
}

static int refracted_pair(const Image *im, const ScalarOp *ops, unsigned *power) {
    if (im->uniforms != 16 || (im->literal_count != 16 && im->literal_count != 17) || im->dependent != 1 ||
        im->pa != 2 || im->load_count || im->query != 1 || im->count < 2 ||
        im->code[0] != UINT64_C(0xfa44070000000000)) return 0;
    for (unsigned i = 0; i < im->count; ++i) {
        const ScalarOp *q = ops+i;
        if (q->dst >= 120 || q->width > 120-q->dst || q->a.word >= 120 ||
            q->b.word >= 120 || q->addend.word >= 120) return 0;
    }
    ScalarTrace t = {im,ops,1,{0},0};
    for (unsigned j = 0; j < 120; ++j) t.value[j] = ~0u;
    unsigned p[3], incident[3], ray[3], hit[3];
    for (unsigned j = 0; j < 3; ++j) p[j] = trace_op(&t,'F',TRACE_PA,4+j,j);
    for (unsigned j = 0; j < 3; ++j) p[j] = trace_op(&t,'F',TRACE_PA+1,8+j,p[j]);
    unsigned norm = trace_op(&t,'*',p[1],p[1],0);
    norm = trace_op(&t,'F',p[0],p[0],norm);
    norm = trace_op(&t,'F',p[2],p[2],norm);
    unsigned inv = trace_op(&t,'s',norm,0,0);
    for (unsigned j = 0; j < 3; ++j) incident[j] = trace_op(&t,'*',p[j],inv,0);
    unsigned zero = trace_op(&t,'0',0,0,0);
    unsigned dot = trace_op(&t,'*',13,incident[1],0);
    dot = trace_op(&t,'F',incident[0],12,dot);
    dot = trace_op(&t,'F',incident[2],14,dot);
    unsigned cosine = trace_op(&t,'-',dot,zero,0);
    unsigned one = trace_op(&t,'1',0,0,0);
    unsigned eta2 = trace_op(&t,'*',3,3,0);
    unsigned unit = trace_op(&t,'1',0,0,0);
    unsigned sine2 = trace_op(&t,'N',cosine,cosine,unit);
    unsigned k = trace_op(&t,'N',eta2,sine2,one);
    unsigned bias = trace_op(&t,'*',3,cosine,0);
    inv = trace_op(&t,'s',k,0,0);
    unsigned offset = trace_op(&t,'N',k,inv,bias);
    for (unsigned j = 0; j < 3; ++j) ray[j] = trace_op(&t,'*',12+j,offset,0);
    for (unsigned j = 0; j < 3; ++j) ray[j] = trace_op(&t,'F',incident[j],3,ray[j]);
    for (unsigned j = 0; j < 3; ++j) hit[j] = trace_op(&t,'F',ray[j],7,p[j]);
    unsigned scene = ray_sample(&t,hit,1);
    unsigned original = ray_sample(&t,p,0);
    one = trace_op(&t,'1',0,0,0);
    unsigned f = trace_op(&t,'-',cosine,one,0);
    unsigned fresnel = trace_op(&t,'*',26,f,0);
    /* Count only a dependent chain of the same Fresnel factor.
     * The final multiply is part of the bias multiply-add. */
    *power = 2;
    trace_moves(&t);
    while (!t.failed && t.pc < im->count && ops[t.pc].kind == '*') {
        fresnel = trace_op(&t,'*',fresnel,f,0);
        ++*power;
        trace_moves(&t);
    }
    if (*power > MAX_CODE-56) return 0;
    fresnel = trace_op(&t,'F',fresnel,f,25);
    unsigned sky = trace_op(&t,'*',27,cosine,0);
    sky = trace_op(&t,'F',sky,13,incident[1]);
    sky = trace_op(&t,'F',sky,20,20);
    sky = trace_op(&t,'*',sky,sky,0);
    unsigned reflection[3], trans[3], rgb[3];
    for (unsigned j = 0; j < 3; ++j) reflection[j] = trace_op(&t,'F',sky,31+j,28+j);
    unsigned blue = im->literal_count == 17 ? 36 : trace_op(&t,'1',0,0,0);
    for (unsigned j = 0; j < 3; ++j) trans[j] = trace_op(&t,'*',scene+j,j==2 ? blue : 34+j,0);
    for (unsigned j = 0; j < 3; ++j) rgb[j] = trace_op(&t,'-',trans[j],reflection[j],0);
    for (unsigned j = 0; j < 3; ++j) rgb[j] = trace_op(&t,'F',rgb[j],fresnel,trans[j]);
    for (unsigned j = 0; j < 3; ++j) rgb[j] = trace_op(&t,'-',original+j,rgb[j],0);
    one = trace_op(&t,'1',0,0,0);
    unsigned weight = trace_op(&t,'-',original+3,one,0);
    for (unsigned j = 0; j < 3; ++j) rgb[j] = trace_op(&t,'F',rgb[j],weight,original+j);
    one = trace_op(&t,'1',0,0,0);
    trace_moves(&t);
    return !t.failed && t.pc+1 == im->count && im->code[t.pc] == UINT64_C(0x40c40d7e00198002) &&
           t.value[0] == rgb[0] && t.value[1] == rgb[1] && t.value[2] == rgb[2] && t.value[3] == one;
}

/* The secondary program evaluates eta squared and the vertical
 * reflection coefficient. Pack thresholds beside RGB triples and
 * duplicate one for the projection and transmission ports. */
static void ray_constants(Image *im) {
    uint32_t old[16];
    memcpy(old,im->literals,sizeof old);
    uint32_t *lit = im->literals;
    lit[0] = old[4]; /* upper clamp */
    memcpy(lit+1,old+8,3*sizeof *lit);
    lit[4] = old[3]; /* lower clamp */
    memcpy(lit+5,old+11,3*sizeof *lit);
    lit[8] = old[14];
    lit[9] = old[15];
    lit[10] = im->literal_count == 17 ? lit[16] : 0x3f800000u;
    lit[11] = old[7];
    lit[12] = old[5];
    lit[13] = old[6];
    lit[14] = old[2];
    lit[15] = old[1];
    lit[16] = 0x3f800000u;
    lit[17] = old[0];
    im->literal_count = 18;
    im->mask_words = 3;
    im->predicate_count = 2;
    im->predicates[0] = UINT64_C(0x08841082a0248000) | (40u<<21) | (1u<<6) | 1u;
    im->predicates[1] = UINT64_C(0x08841082a0248000) | (38u<<21) | (15u<<6) | 6u;
}

static uint64_t ray_pack(unsigned bank, unsigned first, unsigned internal, int protect) {
    uint64_t v = pack_xyz((Reg){bank,first},internal) & ~(UINT64_C(1)<<55);
    return protect ? v : v & ~(UINT64_C(1)<<54);
}

static uint64_t ray_fetch(unsigned dst, unsigned sampler, int overlap) {
    return UINT64_C(0xe001c404e0000000) | ((uint64_t)overlap<<54) | (dst<<21) | (sampler/2<<7);
}

static uint64_t ray_mad4(unsigned dst, unsigned src, unsigned lane, unsigned sa, unsigned acc) {
    return UINT64_C(0x18318b80c0010100) | (src<<28) | ((60+dst)<<22) |
           (lane<<18) | (acc<<12) | sa/2;
}

static uint64_t ray_rsq(unsigned src) {
    return UINT64_C(0x30000a000fa00001) | ((124+src)<<7);
}

/* Keep p in i0 and save a copy in r4..6. The inverse length and
 * inverse depth share i1. Launch the straight sample before evaluating
 * Snell's law. PA0 is available for both projected coordinate pairs. */
static uint64_t *ray_incident(uint64_t *q, unsigned sampler) {
    *q++ = UINT64_C(0xf800094000000000); /* scheduling NOP */
    *q++ = UINT64_C(0x38000d2083f00000); /* i0.xy = uv */
    *q++ = ray_pack(SA,0,1,1);
    *q++ = ray_mad4(1,0,1,8,1);
    *q++ = ray_mad4(0,0,0,4,1);
    *q++ = UINT64_C(0x20042100105400fc); /* VSSQ || save p.xy */
    *q++ = ray_rsq(1);
    *q++ = UINT64_C(0x300008100fa03e02); /* i1.y = 1 / p.z */
    *q++ = UINT64_C(0x20412000200c04fd); /* p.x/z || normalized XY */
    *q++ = UINT64_C(0x00002882f013e000) | (17u<<6) | 18u;
    *q++ = UINT64_C(0x38000510010c0f00); /* r6.x = p.z */
    *q++ = UINT64_C(0x0804418400450f3d); /* normalized Z and p.y/z */
    *q++ = UINT64_C(0x00002122f0041000) | (17u<<6) | 18u;
    *q++ = ray_fetch(8,sampler,1);
    *q++ = ray_pack(TEMP,0,0,0);
    *q++ = dot_xyz(7,(Reg){SA,12},0) & ~(UINT64_C(1)<<55);
    return q;
}

static uint64_t *ray_refract(uint64_t *q) {
    /* r6.y holds N.I. Evaluate k from the squared dot and eta^2. */
    *q++ = UINT64_C(0x080518a01f2480c1);
    *q++ = UINT64_C(0x186188c00f018143);
    *q++ = UINT64_C(0x000008a0ff03c000) | (20u<<6) | 20u;
    *q++ = UINT64_C(0x18218894cf9d0000) | 18u;
    *q++ = ray_rsq(2);
    *q++ = UINT64_C(0x084018a43f2880c1); /* -eta * dot */
    *q++ = UINT64_C(0x183188c01f00003e); /* subtract k * rsqrt(k) */
    *q++ = UINT64_C(0x08241b843f440001); /* i1.xyz = eta * incident */
    *q++ = ray_mad4(0,0,0,12,1);
    *q++ = ray_pack(TEMP,4,1,1);
    *q++ = UINT64_C(0x18318b80cf111040) | 3u; /* p + ray * distance */
    *q++ = UINT64_C(0x300000100fa03e01);
    *q++ = UINT64_C(0x186181820011803d); /* PA0.xy = hit.xy / hit.z */
    *q++ = UINT64_C(0x00002086f0100000) | (17u<<6) | 18u;
    *q++ = UINT64_C(0x00002926f0040000) | (17u<<6) | 18u;
    return q;
}

/* Lower four conditional bounds to ordered selects. Pair the Y test
 * move with the X upper-bound subtraction, then wait for both samples. */
static uint64_t *ray_bounds(uint64_t *q, unsigned sampler) {
    unsigned lo = 24/2, hi = 20/2;
    *q++ = UINT64_C(0x082449a4ef001000) | (lo<<6);
    *q++ = UINT64_C(0x38404d00e1f7c000) | (lo<<6);
    *q++ = UINT64_C(0x2000d842c0051080) | (hi*2);
    *q++ = UINT64_C(0x38000d0881f80000);
    *q++ = UINT64_C(0x38404d00c1fbc03e) | (lo<<6);
    *q++ = UINT64_C(0x182188c4cf1c2100) | hi;
    *q++ = UINT64_C(0x38404d8031f3cf80) | hi;
    *q++ = UINT64_C(0x3840458631000f40) | hi;
    *q++ = UINT64_C(0x3800050202000f00);
    *q++ = ray_fetch(2,sampler,0);
    *q++ = UINT64_C(0xf920080000000000);
    return q;
}

static uint64_t *ray_blend(uint64_t *q, unsigned power) {
    *q++ = pack_xyz((Reg){TEMP,2},0);
    *q++ = UINT64_C(0x08801880cf401483); /* f = 1 + dot */
    *q++ = UINT64_C(0x20843812c0084780) | 14u; /* transmission || f^2 */
    /* f^2 is already available from the dual issue. Keep intermediate
     * powers in i2, routing only the last product to i1. */
    if (power > 2) {
        *q++ = UINT64_C(0x18e188809f018000) | ((power == 3 ? 1u : 2u)<<22);
        for (unsigned i = 4; i <= power; ++i)
            *q++ = light_scale(i == power ? 122 : 124,1,124);
    }
    *q++ = (power == 2 ? UINT64_C(0x00800886f0100000) : UINT64_C(0x00800882f013d000)) |
           (16u<<6) | 16u;
    /* Sky gradient and the straight sample can share an issue slot. */
    *q++ = UINT64_C(0x008028a0cf443000) | (19u<<6);
    *q++ = UINT64_C(0x00802880ff53d000) | (18u<<6) | 18u;
    *q++ = UINT64_C(0x20c420002fb61484);
    *q++ = UINT64_C(0x18b18b90ef810140) | 12u;
    *q++ = UINT64_C(0x18a18b84cf9d2140) | 10u;
    *q++ = UINT64_C(0x18b18b80af110000); /* Fresnel blend */
    *q++ = UINT64_C(0x18a18bc40f1d013d);
    *q++ = UINT64_C(0x088408a03fa49152); /* 1 - original.w */
    *q++ = UINT64_C(0x18b18b800f11103e);
    *q++ = UINT64_C(0x08c517841f040f01); /* append opaque alpha */
    *q++ = UINT64_C(0x40810d7e2019bc00);
    return q;
}

static int schedule_refraction(Image *im, const ScalarOp *ops) {
    unsigned power;
    if (!refracted_pair(im,ops,&power)) return 0;
    ray_constants(im);
    uint64_t *q = ray_incident(im->code+1,im->uniforms);
    q = ray_refract(q);
    q = ray_bounds(q,im->uniforms);
    q = ray_blend(q,power);
    im->count = (unsigned)(q-im->code);
    /* The final blend always supplies opaque alpha. */
    im->flags &= ~4u;
    im->temps = 12;
    return 1;
}
