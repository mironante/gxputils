/* Fixed-register F32 forms shared by the lighting matcher and emitter.
 * Scalar arguments are word addresses. The vector bank aliases i1 and
 * i2 at pairs 61 and 62. */
enum { LIGHT_I1 = 122, LIGHT_I2 = 124 };

static uint64_t light_rcp_dot(unsigned dst, unsigned direction) {
    return UINT64_C(0x20847010e0050880) | (dst<<21) | direction/2 |
           ((uint64_t)(direction&1)<<48);
}

static uint64_t light_color(unsigned lane, unsigned color) {
    return UINT64_C(0x18b18b80ef411100) | (lane<<18) | ((color&1)<<6) | color/2;
}

static unsigned light_sa(uint64_t v) {
    return (unsigned)((v&63)*2+((v>>6)&1));
}

/* Physical word assignments for the matched three-highlight block.
 * A longer multiply chain changes which triples can reuse the lanes
 * of the base color, Schlick complement and key-light weight. */
typedef struct {
    unsigned direction[2], key, base, reflectance, complement, view;
    unsigned k, visibility, scale, projection, squares, offset;
    unsigned diffuse, specular, environment, key_rgb;
} LightRegs;

static const LightRegs *light_registers(unsigned fills, unsigned power) {
    static const LightRegs plans[] = {
        /* dirs    key base F0 inv view  k 1-k coef UV h2 a4  diff spec env RGB */
        {{36,38},  14,  4, 28, 10, 8,  26,20,21,40,46,50,  42,48,22,32},
        {{36,40},   6, 12, 28,  8, 4,  26,20,21,38,46,50,  42,48,22,32},
        {{32,38},   6,  8, 26, 12, 4,  30,20,21,40,48,50,  42,46,22,34},
        {{30,36},  14,  4, 26, 10, 8,  32,20,21,38,46,48,  40,44,22,32},
        {{30,36},  14,  4, 26, 10, 8,  32,24,23,38,48,46,  40,44,20,32},
        {{28,30},  12,  4, 24, 20, 8,  14,10,23,36,46,44,  40,38,20,32},
        {{36,42},  14,  4, 30,  8,22,  12, 2,21,34,38,44,  26,46, 4,22}
    };
    if (fills == 4) {
        static const LightRegs compact[] = {
            {{32,36},6,12,28,8,4,22,20,23,34,42,44,38,46,24,20},
            {{32,36},6,8,28,12,4,22,20,23,34,42,46,38,44,24,20},
            {{28,34},12,4,24,20,8,14,10,23,36,44,46,38,42,20,30},
            {{28,30},12,4,24,20,8,14,10,23,36,46,44,38,42,20,32}
        };
        static const LightRegs quadratic = {{40,44},12,4,34,8,20,14,2,21,28,38,46,30,48,4,24};
        if (power == 2) return &quadratic;
        if (power == 3 || power == 4) return compact+power-3;
        if (power >= 6) return compact+(power == 8 ? 3 : 2);
        return plans;
    }
    /* The quadratic case pairs its only multiply with the complement
     * move. Longer chains share a plan once their live ranges stabilize. */
    if (power == 2) return plans+6;
    return plans+(power >= 7 ? 5 : power-2);
}

typedef struct {
    unsigned half_vector[3], incidence[3], color[6];
    unsigned ambient, fresnel, power, fills, paired_square;
    const LightRegs *regs;
    Reg one, epsilon, k;
} Lighting;

/* The two later highlights use the same distribution and masking
 * functions. Each reciprocal also computes a different incidence dot.
 * The two independent scalar products must read the old internal lanes. */
static int highlight(const uint64_t *p, const Lighting *l, unsigned index) {
    unsigned v = 42+index;
    return p[0] == dot_xyz(LIGHT_I1,(Reg){SA,l->half_vector[index]},0) &&
           p[1] == clamp_x(36,61) && p[2] == f32_mul(36,36,36) &&
           p[3] == f32_mad(LIGHT_I2,36,15,l->one) &&
           p[4] == f32_mad(LIGHT_I1,v,34,l->k) &&
           p[5] == (UINT64_C(0x20c02c001009a480) | (24u<<21) | 20u) &&
           p[6] == f32_mad(LIGHT_I2,LIGHT_I1,24,l->epsilon) &&
           p[7] == light_rcp_dot(2,l->incidence[index]) &&
           p[8] == f32_mul(36,21,LIGHT_I2);
}

/* Check the entire material region before moving a dot or delaying a
 * reciprocal. Bind the light directions, colors, bias and tap operands
 * from the generated program. An extra user or changed grouping falls
 * back to the existing independent light schedule. */
static int match_lighting(const uint64_t *p, Lighting *l) {
    const int short_fill = l->fills == 4;
    const uint64_t *h = p+14, *d = p+(short_fill ? 61 : 63);
    const uint64_t *env = d+(short_fill ? 15 : 16), *f = env+11;
    l->one = (Reg){SA,31};
    l->epsilon = (Reg){SA,30};
    l->k = (Reg){TEMP,32};
    l->half_vector[0] = (p[3]&63)*2+1;
    l->half_vector[1] = (h[20]&63)*2+1;
    l->half_vector[2] = (h[31]&63)*2;
    l->incidence[0] = (h[9]&63)*2;
    l->incidence[1] = (h[27]&63)*2;
    l->incidence[2] = (h[38]&63)*2;
    l->ambient = (h[16]>>7)&126;
    l->fresnel = light_sa(h[13]);
    l->color[0] = (d[0]&63)*2+short_fill;
    for (unsigned i = 1; i <= l->fills; ++i)
        l->color[i] = light_sa(d[i+1+(i>3)]);
    if (p[0] != clamp_x(43,61) || p[1] != dot_xyz(LIGHT_I1,(Reg){SA,(unsigned)(p[1]&63)*2+!short_fill},0) ||
        p[2] != clamp_x(14,61) ||
        p[3] != dot_xyz(LIGHT_I1,(Reg){SA,l->half_vector[0]},0) || p[4] != clamp_x(15,61) ||
        p[11] != UINT64_C(0x088418803fa4924f) ||
        p[12] != (UINT64_C(0x20c02c00d009a480) | (21u<<21) | 25u) ||
        p[13] != UINT64_C(0x18e18880d401804e)) return 0;
    if (h[0] != f32_mul(36,15,15) || h[1] != UINT64_C(0x0080290431d0024a) ||
        h[2] != f32_mad(36,36,15,l->one) || h[3] != UINT64_C(0x088018a03440140f) ||
        h[4] != f32_mad(24,14,34,l->k) || h[5] != f32_mad(20,0,34,l->k) ||
        h[6] != f32_mul(24,24,20) || h[7] != f32_mul(9,36,36) ||
        h[8] != f32_mad(LIGHT_I2,9,24,l->epsilon) ||
        h[9] != light_rcp_dot(2,l->incidence[0]) || h[10] != f32_mul(36,21,LIGHT_I2)) return 0;
    unsigned key = l->color[0];
    if (h[11] != pack_xyz((Reg){TEMP,26},2) || h[12] != UINT64_C(0x08a41ba43f44134f) ||
        h[13] != (UINT64_C(0x18b18b80df512000) | l->fresnel/2 | ((l->fresnel&1)<<6)) ||
        h[14] != UINT64_C(0x08a40b840f440f52) || h[15] != UINT64_C(0x08a40b840f440f47) ||
        h[16] != pack_xyz((Reg){SA,l->ambient},2) ||
        h[17] != (UINT64_C(0x18b18980d1512100) | ((key&1)<<6) | key/2) ||
        h[18] != (UINT64_C(0x18b18880d3c8a000) | ((key&1)<<6) | (key+2)/2) ||
        h[19] != clamp_x(42,1) || !highlight(h+20,l,1) || h[29] != f32_mul(12,43,36) ||
        h[30] != clamp_x(44,1) || !highlight(h+31,l,2)) return 0;
    if (!(l->color[2]&1) || (l->color[3]&1) ||
        h[40] != (UINT64_C(0x08805b803f400180) | l->color[2]/2) ||
        h[41] != f32_mul(LIGHT_I2,44,36) || h[42] != light_color(0,l->color[3]) ||
        h[43] != UINT64_C(0x40c00d9c0fc1851e) ||
        h[44] != UINT64_C(0x18b189801151210d) || h[45] != UINT64_C(0x18b1888013c8a08d) ||
        h[46] != clamp_x(45,1)) return 0;
    if (short_fill) {
        if (d[0] != (UINT64_C(0x08805b803f4001c0) | key/2) ||
            d[5] != broadcast(2,TEMP,45,1)) return 0;
    } else if (h[47] != dot_xyz(LIGHT_I1,(Reg){SA,(unsigned)(h[47]&63)*2},0) ||
               h[48] != clamp_x(46,61) ||
               d[0] != (UINT64_C(0x08804b803f4001c0) | key/2) ||
               d[5] != pack_xyz((Reg){TEMP,45},2)) return 0;
    if (d[1] != pack_xyz((Reg){TEMP,42},2)) return 0;
    for (unsigned i = 1; i <= l->fills; ++i)
        if (d[i+1+(i>3)] != light_color((i-1)%3,l->color[i])) return 0;
    d += l->fills+3;
    if ((d[0]&~UINT64_C(127)) != UINT64_C(0x18a18b84cf5d1000) ||
        d[1] != UINT64_C(0x088418a03fa490cf) || d[2] != UINT64_C(0x18e18b802f818102) ||
        d[3] != UINT64_C(0x18e1898011d1813e) || d[4] != UINT64_C(0x08802880018d0fbd) ||
        (d[5]&~UINT64_C(0xfc0)) != UINT64_C(0x00a08980c3107005) ||
        d[6] != (UINT64_C(0x00800880c190600f) | (d[5]&0xfc0)) ||
        d[7] != UINT64_C(0x088018a031c0100f)) return 0;
    if (l->paired_square &&
        ((env[2]&~UINT64_C(63)) != UINT64_C(0x00208180f0002380) ||
         (env[4]&~UINT64_C(63)) != UINT64_C(0x00208180f0002380))) return 0;
    if ((env[0]&~UINT64_C(63)) != UINT64_C(0x18618980c0098100) ||
        env[1] != UINT64_C(0x08244184008414c0) ||
        env[3] != UINT64_C(0xe001c400e4800080) || env[5] != UINT64_C(0xe001c400e5800080) ||
        env[6] != UINT64_C(0xf920080000000000) || env[7] != pack_xyz((Reg){TEMP,36},0) ||
        env[8] != UINT64_C(0x18a18b940f5d0116) || env[9] != UINT64_C(0x18b18b801f110049) ||
        env[10] != UINT64_C(0x18e18b800f11813c)) return 0;
    /* The allocator alternates the two scratch lanes. An even power
     * ends in the expired input lane instead of the odd scratch lane. */
    unsigned src = 14;
    for (unsigned j = 2; j <= l->power; ++j) {
        unsigned dst = j&1 ? 11 : j == l->power ? 14 : 10;
        if (*f++ != f32_mul(dst,src,14)) return 0;
        src = dst;
    }
    return f[0] == h[11] && f[1] == h[12] &&
           f[2] == (UINT64_C(0x18b18b801f512000) | ((src&1)<<6) | src/2) &&
           f[3] == UINT64_C(0x18e18b800f11813d) && f[4] == UINT64_C(0x40c00d9c0fc18c0c) &&
           (f[5]&~UINT64_C(127)) == UINT64_C(0x18b18b80cf112000);
}

/* The paired square delays the view subtraction. Preserve these
 * scalar products through projection and the two dependent taps. */
static unsigned view_product(const Lighting *l) {
    return l->fills == 3 ? 36 : l->fills == 4 ? 42 : 40;
}

static unsigned fill_product(const Lighting *l) {
    return l->fills == 4 ? 22 : 20;
}

/* While i0 holds the normal, issue the two half-angle dots back to
 * back. The second dot reads i0 and squares the previous i2 in parallel.
 * PA0 is free after the fourth power and PA1 after the last UV read. */
static void schedule_key(uint64_t *out, const uint64_t *p, const Lighting *l) {
    const uint64_t *h = p+14;
    const LightRegs *r = l->regs;
    uint64_t *q = out;
    *q++ = (h[1]&~((UINT64_C(63)<<22)|(UINT64_C(3)<<39))) | f32_dst(r->offset);
    *q++ = dot_xyz(LIGHT_I2,(Reg){SA,l->half_vector[1]},0);
    *q++ = clamp_x(124,62);
    *q++ = UINT64_C(0x20841810e0088880) | (r->squares<<21) | l->half_vector[2]/2;
    *q++ = clamp_x(124,62);
    *q++ = f32_scale(r->squares+1,2,LIGHT_I2);

    /* Reuse the square still in i1 to form 1-k. Keep the view term
     * in PA0.x across the key light, diffuse sum and environment reads. */
    *q++ = UINT64_C(0x008028a0f003d000) | f32_dst(r->visibility) | (29u/2<<6) | l->one.word/2 | (1u<<20);
    if (l->paired_square) {
        /* Delay 1-N.V until the single square can issue with the RGB
         * move. Keep the view and visibility product across diffuse. */
        *q++ = f32_mad(view_product(l),r->visibility,r->view,l->k);
    } else {
        *q++ = f32_mad(0,r->visibility,0,l->k) | (UINT64_C(2)<<32);
        *q++ = UINT64_C(0x08a418a430041000) | (r->view/2<<22) | l->one.word/2;
    }
    *q++ = UINT64_C(0x08a519a410041001) | (r->complement/2<<22) | (r->reflectance/2<<6);
    *q++ = UINT64_C(0x08c118a810041001) | ((r->complement/2+1)<<22) | ((r->reflectance+2)/2<<6);
    *q++ = p[3];
    *q++ = clamp_x(122,61);
    *q++ = f32_scale(LIGHT_I1,1,LIGHT_I1);
    *q++ = f32_mad(LIGHT_I1,LIGHT_I1,r->offset,l->one);
    *q++ = f32_scale(LIGHT_I1,1,LIGHT_I1);
    *q++ = f32_mad(LIGHT_I2,r->visibility,r->key,l->k);
    /* Pair the denominator product with the last fill-light dot,
     * then the reciprocal with the penultimate fill-light dot. */
    unsigned last = l->fills == 4 ? l->incidence[2] : (unsigned)(h[47]&63)*2;
    if (l->paired_square) {
        *q++ = UINT64_C(0x20841812d0088480) | last/2;
        *q++ = f32_mad(LIGHT_I2,0,view_product(l),l->epsilon) | (UINT64_C(4)<<32);
        *q++ = light_rcp_dot(0,l->incidence[l->fills == 4 ? 0 : 2]) | (l->fills == 4 ? 0 : UINT64_C(2)<<32);
    } else {
        *q++ = UINT64_C(0x20841812d0288480) | last/2;
        *q++ = f32_mad(LIGHT_I2,1,0,l->epsilon) | (UINT64_C(4)<<32) | (UINT64_C(2)<<30);
        *q++ = l->fills == 4 ? light_rcp_dot(2,l->incidence[0]) : light_rcp_dot(0,l->incidence[2]);
    }
    *q++ = f32_scale(LIGHT_I2,2,r->scale);
    *q++ = f32_scale(r->specular,2,r->key);
    if (l->fills == 4) {
        *q++ = clamp_x(0,61) | ((uint64_t)l->paired_square<<33);
        *q++ = clamp_x(LIGHT_I1,l->paired_square ? 0 : 1);
        return;
    }
    *q++ = clamp_x(l->paired_square ? 0 : 2,61);
    *q++ = clamp_x(0,0) | (l->paired_square ? UINT64_C(0x620000000) : 0);
    *q++ = dot_xyz(LIGHT_I1,(Reg){SA,l->incidence[0]},0);
    *q++ = clamp_x(124,61);
}

/* Keep one diffuse accumulator in i1. The two Fresnel terms share
 * 1-F0 and use independent factors, (1-N.V)^power and F.w. */
static void schedule_fresnel(uint64_t *out, const uint64_t *p, const Lighting *l) {
    const uint64_t *d = p+(l->fills == 4 ? 68 : 71);
    const LightRegs *r = l->regs;
    uint64_t *q = out;
    unsigned key = l->color[0];
    if (l->fills == 4) {
        /* Keep the first fill weight in i1 and seed i2 with key RGB. */
        *q++ = UINT64_C(0x08c00b84cfa88000) | (key/2<<6) | r->key/2;
        *q++ = UINT64_C(0x18b18b80df412100) | ((l->color[1]&1)<<6) | l->color[1]/2;
    } else {
        *q++ = UINT64_C(0x08a40b84cf440000) | (key/2<<6) | r->key/2;
        *q++ = light_color(0,l->color[1]);
    }
    const unsigned weights[] = {r->direction[0],r->direction[1],0,l->paired_square ? 0u : 2u};
    for (unsigned i = 0; i < l->fills-1; ++i) {
        *q++ = broadcast(2,l->paired_square && i == 2 ? PA : TEMP,weights[i],1);
        *q++ = light_color(0,l->color[i+2]);
    }
    *q++ = d[0];
    *q++ = d[1];
    *q++ = (d[2]&~UINT64_C(63)) | r->base/2;
    *q++ = (d[3]&~(UINT64_C(63)<<22)) | (r->diffuse/2<<22);
    *q++ = (d[4]&~(UINT64_C(63)<<22)) | ((r->diffuse/2+1)<<22);

    if (l->paired_square) {
        *q++ = f32_mad(fill_product(l),r->visibility,r->direction[1],l->k);
        *q++ = f32_mad(2,r->visibility,r->direction[0],l->k);
        *q++ = UINT64_C(0x08a418a43f441000) | (r->view/2<<6) | l->one.word/2;
        *q++ = UINT64_C(0x20c4240220161780) | r->complement/2; /* square || move 1-F0 */
    } else {
        *q++ = f32_mul(l->power == 2 ? 0 : LIGHT_I1,r->view,r->view);
        for (unsigned j = 3; j <= l->power; ++j)
            *q++ = f32_scale(j == l->power ? 0 : LIGHT_I1,1,r->view);
        *q++ = pack_xyz((Reg){TEMP,r->complement},2);
    }
    *q++ = pack_xyz((Reg){TEMP,r->reflectance},1);
    *q++ = UINT64_C(0x18b1898020111000) | ((uint64_t)l->paired_square<<31) | (r->environment/2<<22);
    *q++ = UINT64_C(0x18b1888020089000) | ((uint64_t)l->paired_square<<31) | ((r->environment/2+1)<<22);
    if (!l->paired_square) {
        *q++ = f32_mad(6,r->visibility,r->direction[1],l->k);
        *q++ = f32_mad(2,r->visibility,r->direction[0],l->k);
    }
    *q++ = UINT64_C(0x18b18b80ef511000) | ((l->fresnel&1)<<6) | l->fresnel/2;
    *q++ = UINT64_C(0x18e18980d0118100) | ((key&1)<<6) | (r->key_rgb/2<<22) | key/2;
    if (key&1) *q++ = UINT64_C(0x08c02088c008803d) | ((r->key_rgb/2+1)<<22) | ((key+2)/2<<6);
    else *q++ = UINT64_C(0x18e18080d0098500) | ((r->key_rgb/2+1)<<22) | (key+2)/2;
}

static void schedule_reflections(uint64_t *out, const uint64_t *env, const Lighting *l) {
    const LightRegs *r = l->regs;
    uint64_t *q = out;
    /* Project only after the last normal use. Keep both dependent taps
     * on a single wait and move them into the expired Fresnel scratch. */
    /* With a paired square the environment weight lives in r4..6,
     * so PA0 takes both projected texture coordinates. */
    int resident_base = l->fills == 3;
    uint64_t pa = (uint64_t)(l->paired_square || resident_base)<<33;
    if (resident_base) {
        *q++ = UINT64_C(0x08004182b0000000) | (env[0]&63);
        *q++ = UINT64_C(0x0824418420041000) | (l->paired_square ? 0u : 2u<<22) | (r->projection/2<<6);
    } else {
        *q++ = (env[0]&~(UINT64_C(1)<<43)) | pa;
        *q++ = (l->paired_square ? UINT64_C(0x0824418420041000) : UINT64_C(0x0824418400841000)) | (r->projection/2<<6);
    }
    for (unsigned i = 0; i < 2; ++i) {
        *q++ = (l->paired_square ? env[2+2*i]&~UINT64_C(0x3f000) : env[2+2*i]) | pa;
        *q++ = (env[3+2*i]&~(UINT64_C(127)<<21)) | ((8u+4*i)<<21) | (pa<<1);
    }
    *q++ = env[6];
    *q++ = pack_xyz((Reg){TEMP,8},0);
    *q++ = (env[8+resident_base]&~UINT64_C(63)) | 6u;
    *q++ = resident_base ? UINT64_C(0x18b18b801f110049) : env[9];
    *q++ = env[10+resident_base];

    /* Evaluate both remaining distribution denominators as XY. Each
     * reciprocal overlaps an independent multiply. The two weighted
     * colors are summed before multiplying by the common F0. */
    if (l->paired_square) {
        /* Issue the environment product alongside the second GGX
         * denominator. Use i1 for the weighted color after the divide. */
        *q++ = UINT64_C(0x00a0298030000000) | (61u<<22) | (r->squares/2<<12) | (r->offset/2<<6) | l->one.word/2;
        *q++ = UINT64_C(0x18e188801f858000) | view_product(l)/2;
        *q++ = UINT64_C(0x2084385200088780) | r->environment/2;
        *q++ = f32_mad(LIGHT_I2,0,fill_product(l),l->epsilon) | (UINT64_C(4)<<32);
        *q++ = UINT64_C(0x2080780220091880) | view_product(l);
        *q++ = f32_scale(LIGHT_I2,2,r->direction[1]);
        *q++ = UINT64_C(0x18e188809f418000);
        *q++ = f32_mad(LIGHT_I1,LIGHT_I1,2,l->epsilon);
        *q++ = UINT64_C(0x20c02400101d1880) | r->scale;
    } else {
        *q++ = UINT64_C(0x00a0298030000000) | (2u<<22) | (r->squares/2<<12) | (r->offset/2<<6) | l->one.word/2;
        *q++ = resident_base ? UINT64_C(0x0880190000000002) : UINT64_C(0x0880190280000002); /* PA0.y = PA0.x * r4.y */
        *q++ = resident_base ? UINT64_C(0x08a4498400040002) : UINT64_C(0x08a4498480040002); /* r0.xy = PA0.xy * r4.xy */
        *q++ = f32_mad(LIGHT_I1,1,6,l->epsilon);
        *q++ = UINT64_C(0x20843012001c0780) | r->environment/2; /* i0 *= environment Fresnel || PA0 = rcp(i1) */
        *q++ = f32_mul(LIGHT_I1,0,r->direction[1]) | (UINT64_C(2)<<30);
        *q++ = f32_mul(LIGHT_I2,0,4);
        *q++ = f32_mad(LIGHT_I2,LIGHT_I2,2,l->epsilon);
        *q++ = UINT64_C(0x20c02400101d2480) | r->scale; /* r0 = i1 * scale || i1 = rcp(i2) */
    }
    *q++ = f32_scale(LIGHT_I1,1,r->direction[0]);
    *q++ = f32_scale(LIGHT_I1,1,r->scale);
    unsigned sum = l->paired_square ? 61 : 62;
    *q++ = UINT64_C(0x18e18b80d0018140) | (sum<<22) | l->color[2]/2;
    *q++ = UINT64_C(0x00809982c0000000) | sum | (l->color[3]/2<<6);
    *q++ = UINT64_C(0x00804880cf400000) | sum | ((l->color[3]+2)/2<<6);
    *q++ = UINT64_C(0x00a099843f800000) | (r->reflectance/2<<6) | l->ambient/2;
    *q++ = UINT64_C(0x00800a003f83d000) | ((r->reflectance/2+1)<<6) | (l->ambient+2)/2;

    /* Accumulate ambient and fill specular, environment, diffuse,
     * then the key highlight. Preserve the original scale operands. */
    *q++ = env[15+l->power+resident_base]; /* Original environment scale and i2 addend. */
    *q++ = pack_xyz((Reg){TEMP,r->diffuse},2);
    *q++ = UINT64_C(0x18b18b80ef110040) | ((env[resident_base ? -2 : -3]>>6)&63);
    *q++ = pack_xyz((Reg){TEMP,r->key_rgb},2);
    *q++ = UINT64_C(0x18b18b802f110000) | r->specular/2;
}

static void schedule_highlights(Image *im, uint64_t *p, unsigned roughness_pc) {
    Lighting l;
    /* The scalar diagnostics following tone mapping must still read
     * the texture alpha lanes, encoded normal, roughness and F0.
     * The caller has already checked the final F0 pack. */
    enum { key = 14, max_power = 8 };
    if (roughness_pc < 107 || roughness_pc > 108+max_power) return;
    int compact = (p[61]&~UINT64_C(63)) == UINT64_C(0x08805b803f4001c0);
    l.fills = compact ? 4 : 5;
    l.power = roughness_pc-(compact ? 105 : 108);
    if (l.power < 2 || l.power > max_power) return;
    l.paired_square = l.power == 2;
    unsigned shrink = (unsigned)compact + l.paired_square;
    unsigned tone = roughness_pc-13;
    if (im->temps > 49 || im->pa < 2 ||
        p[tone+5] != broadcast(2,TEMP,3,7) ||
        p[tone+8] != pack_xyz((Reg){TEMP,16},2) ||
        p[tone+10] != broadcast(1,TEMP,7,7) ||
        p[tone+13] != broadcast(1,TEMP,19,7) || !match_lighting(p,&l)) return;
    /* Either the shorter diffuse chain or the paired square frees a slot. Relocate
     * the single conditional edge over the verified straight-line block. */
    if (p != im->code+28 || im->count != 28+tone+34 ||
        im->code[2] != (UINT64_C(0xf900004000000000) | (im->count-14)) ||
        p[-4] != clamp_x(0,61) || p[-3] != UINT64_C(0x18018880c4fe4213) || p[-2] != UINT64_C(0x18018900c4fe4216) ||
        p[5] != UINT64_C(0x08a4498430840110) || p[6] != UINT64_C(0x08c00888c0c40445) ||
        p[9] != UINT64_C(0x00801980034430be) || p[10] != UINT64_C(0x00800880038430fe) ||
        p[tone+17] != pack_xyz((Reg){TEMP,26},2)) return;
    const LightRegs *r = light_registers(l.fills,l.power);
    l.regs = r;
    l.k.word = r->k;
    uint64_t code[95+max_power];
    memcpy(code,p,key*sizeof *p);
    code[0] = clamp_x(r->direction[0],61);
    unsigned fill = compact ? 1 : 3;
    code[fill] = dot_xyz(LIGHT_I1,(Reg){SA,l.incidence[1]},0);
    code[fill+1] = clamp_x(r->direction[1],61);
    if (compact) code[3] = p[1];
    code[compact ? 4 : 2] = clamp_x(r->key,61);
    for (unsigned i = 0; i < 2; ++i) {
        code[5+i] = (p[5+i]&~(UINT64_C(63)<<22)) | ((r->base/2+i)<<22);
        code[9+i] = (p[9+i]&~((UINT64_C(63)<<22)|UINT64_C(0xfc0))) |
                    ((r->reflectance/2+i)<<22) | ((r->base/2+i)<<6);
    }
    code[12] = (p[12]&~(UINT64_C(127)<<21)) | (r->scale<<21);
    code[13] = (p[13]&~(UINT64_C(63)<<22)) | (r->k/2<<22);
    schedule_key(code+key,p,&l);
    schedule_fresnel(code+(compact ? 38 : 40)-l.paired_square,p,&l);
    schedule_reflections(code+tone-32-shrink,p+(compact ? 76 : 79),&l);
    for (int j = -3; j <= -2; ++j)
        p[j] = (p[j]&~(UINT64_C(63)<<22)) | (r->projection/2<<22);
    p[tone+17] = pack_xyz((Reg){TEMP,r->reflectance},2);
    if (l.paired_square) p[-4] = clamp_x(r->view,61);
    if (shrink) {
        memmove(p+tone-shrink,p+tone,34*sizeof *p);
        im->code[2] -= shrink;
        im->count -= shrink;
    }
    memcpy(p,code,(tone-shrink)*sizeof *code);
    /* The paired squares occupy XY. The offset occupies X only. */
    im->temps = r->squares > r->offset ? r->squares+2 : r->offset+1;
    if (r->specular >= im->temps) im->temps = r->specular+1;
    im->exact_temps = 1;
}
