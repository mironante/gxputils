/* Fixed-register F32 forms shared by the lighting matcher and emitter.
 * Scalar arguments are word addresses. The vector bank aliases i1 and
 * i2 at pairs 61 and 62. */
enum { LIGHT_I1 = 122, LIGHT_I2 = 124 };

static uint64_t light_dst(unsigned word) {
    return (word/2<<22) | (UINT64_C(1)<<(39+(word&1)));
}

static uint64_t light_mul(unsigned dst, unsigned a, unsigned b) {
    return UINT64_C(0x0880080000000000) | light_dst(dst) | (a/2<<6) | b/2 |
           ((a&1) ? UINT64_C(0x0004000000248000) : 0) | ((uint64_t)(b&1)<<44);
}

/* MAD with two register inputs and a register or SA addend. */
static uint64_t light_mad(unsigned dst, unsigned a, unsigned b, Reg c) {
    return UINT64_C(0x0080080000000000) | light_dst(dst) | (a/2<<12) | ((a&1)<<18) |
           (b/2<<6) | ((b&1)<<20) | c.word/2 | ((uint64_t)(c.word&1)<<45) |
           ((uint64_t)c.bank<<28);
}

static uint64_t light_scale(unsigned dst, unsigned internal, unsigned factor) {
    return UINT64_C(0x18e1880000018000) | light_dst(dst) | (internal<<28) |
           ((factor&1)<<6) | factor/2;
}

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

typedef struct {
    unsigned half_vector[3], incidence[3], color[6];
    unsigned ambient, fresnel;
    Reg one, epsilon, k;
} Lighting;

/* The two later highlights use the same distribution and masking
 * functions. Each reciprocal also computes a different incidence dot.
 * The two independent scalar products must read the old internal lanes. */
static int highlight(const uint64_t *p, const Lighting *l, unsigned index) {
    unsigned v = 42+index;
    return p[0] == dot_xyz(LIGHT_I1,(Reg){SA,l->half_vector[index]},0) &&
           p[1] == clamp_x(36,61) && p[2] == light_mul(36,36,36) &&
           p[3] == light_mad(LIGHT_I2,36,15,l->one) &&
           p[4] == light_mad(LIGHT_I1,v,34,l->k) &&
           p[5] == (UINT64_C(0x20c02c001009a480) | (24u<<21) | 20u) &&
           p[6] == light_mad(LIGHT_I2,LIGHT_I1,24,l->epsilon) &&
           p[7] == light_rcp_dot(2,l->incidence[index]) &&
           p[8] == light_mul(36,21,LIGHT_I2);
}

/* Check the entire material region before moving a dot or delaying a
 * reciprocal. Bind the light directions, colors, bias and tap operands
 * from the generated program. An extra user or changed grouping falls
 * back to the existing independent light schedule. */
static int match_lighting(const uint64_t *p, Lighting *l) {
    const uint64_t *h = p+14, *d = p+63, *env = p+79, *f = p+90;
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
    l->color[0] = (d[0]&63)*2;
    for (unsigned i = 1; i < 6; ++i)
        l->color[i] = light_sa(d[i+1+(i>3)]);
    if (p[0] != clamp_x(43,61) || p[1] != dot_xyz(LIGHT_I1,(Reg){SA,(unsigned)(p[1]&63)*2+1},0) ||
        p[2] != clamp_x(14,61) ||
        p[3] != dot_xyz(LIGHT_I1,(Reg){SA,l->half_vector[0]},0) || p[4] != clamp_x(15,61) ||
        p[11] != UINT64_C(0x088418803fa4924f) ||
        p[12] != (UINT64_C(0x20c02c00d009a480) | (21u<<21) | 25u) ||
        p[13] != UINT64_C(0x18e18880d401804e)) return 0;
    if (h[0] != light_mul(36,15,15) || h[1] != UINT64_C(0x0080290431d0024a) ||
        h[2] != light_mad(36,36,15,l->one) || h[3] != UINT64_C(0x088018a03440140f) ||
        h[4] != light_mad(24,14,34,l->k) || h[5] != light_mad(20,0,34,l->k) ||
        h[6] != light_mul(24,24,20) || h[7] != light_mul(9,36,36) ||
        h[8] != light_mad(LIGHT_I2,9,24,l->epsilon) ||
        h[9] != light_rcp_dot(2,l->incidence[0]) || h[10] != light_mul(36,21,LIGHT_I2)) return 0;
    unsigned key = l->color[0];
    if (h[11] != pack_xyz((Reg){TEMP,26},2) || h[12] != UINT64_C(0x08a41ba43f44134f) ||
        h[13] != (UINT64_C(0x18b18b80df512000) | l->fresnel/2 | ((l->fresnel&1)<<6)) ||
        h[14] != UINT64_C(0x08a40b840f440f52) || h[15] != UINT64_C(0x08a40b840f440f47) ||
        h[16] != pack_xyz((Reg){SA,l->ambient},2) ||
        h[17] != (UINT64_C(0x18b18980d1512100) | key/2) ||
        h[18] != (UINT64_C(0x18b18880d3c8a000) | (key+2)/2) ||
        h[19] != clamp_x(42,1) || !highlight(h+20,l,1) || h[29] != light_mul(12,43,36) ||
        h[30] != clamp_x(44,1) || !highlight(h+31,l,2)) return 0;
    if (!(l->color[2]&1) || (l->color[3]&1) ||
        h[40] != (UINT64_C(0x08805b803f400180) | l->color[2]/2) ||
        h[41] != light_mul(LIGHT_I2,44,36) || h[42] != light_color(0,l->color[3]) ||
        h[43] != UINT64_C(0x40c00d9c0fc1851e) ||
        h[44] != UINT64_C(0x18b189801151210d) || h[45] != UINT64_C(0x18b1888013c8a08d) ||
        h[46] != clamp_x(45,1) || h[47] != dot_xyz(LIGHT_I1,(Reg){SA,(unsigned)(h[47]&63)*2},0) ||
        h[48] != clamp_x(46,61)) return 0;
    if (d[0] != (UINT64_C(0x08804b803f4001c0) | key/2) ||
        d[1] != pack_xyz((Reg){TEMP,42},2) || d[5] != pack_xyz((Reg){TEMP,45},2)) return 0;
    for (unsigned i = 1; i < 6; ++i)
        if (d[i+1+(i>3)] != light_color((i-1)%3,l->color[i])) return 0;
    if ((d[8]&~UINT64_C(127)) != UINT64_C(0x18a18b84cf5d1000) ||
        d[9] != UINT64_C(0x088418a03fa490cf) || d[10] != UINT64_C(0x18e18b802f818102) ||
        d[11] != UINT64_C(0x18e1898011d1813e) || d[12] != UINT64_C(0x08802880018d0fbd) ||
        (d[13]&~UINT64_C(0xfc0)) != UINT64_C(0x00a08980c3107005) ||
        d[14] != (UINT64_C(0x00800880c190600f) | (d[13]&0xfc0)) ||
        d[15] != UINT64_C(0x088018a031c0100f)) return 0;
    if ((env[0]&~UINT64_C(63)) != UINT64_C(0x18618980c0098100) ||
        env[1] != UINT64_C(0x08244184008414c0) ||
        env[3] != UINT64_C(0xe001c400e4800080) || env[5] != UINT64_C(0xe001c400e5800080) ||
        env[6] != UINT64_C(0xf920080000000000) || env[7] != pack_xyz((Reg){TEMP,36},0) ||
        env[8] != UINT64_C(0x18a18b940f5d0116) || env[9] != UINT64_C(0x18b18b801f110049) ||
        env[10] != UINT64_C(0x18e18b800f11813c)) return 0;
    return f[0] == light_mul(10,14,14) && f[1] == light_mul(11,10,14) &&
           f[2] == light_mul(10,11,14) && f[3] == f[1] && f[4] == h[11] && f[5] == h[12] &&
           f[6] == UINT64_C(0x18b18b801f512045) && f[7] == UINT64_C(0x18e18b800f11813d) &&
           f[8] == UINT64_C(0x40c00d9c0fc18c0c) &&
           (f[9]&~UINT64_C(127)) == UINT64_C(0x18b18b80cf112000);
}

/* While i0 holds the normal, issue the two half-angle dots back to
 * back. The second dot reads i0 and squares the previous i2 in parallel.
 * PA0 is free after the fourth power and PA1 after the last UV read. */
static void schedule_key(uint64_t *out, const uint64_t *p, const Lighting *l) {
    const uint64_t *h = p+14;
    uint64_t *q = out;
    *q++ = (h[1]&~((UINT64_C(63)<<22)|(UINT64_C(3)<<39))) | light_dst(48);
    *q++ = dot_xyz(LIGHT_I2,(Reg){SA,l->half_vector[1]},0);
    *q++ = clamp_x(124,62);
    *q++ = UINT64_C(0x20841810e0088880) | (46u<<21) | l->half_vector[2]/2;
    *q++ = clamp_x(124,62);
    *q++ = light_scale(47,2,LIGHT_I2);

    /* Reuse the square still in i1 to form 1-k. Keep the view term
     * in PA0.x across the key light, diffuse sum and environment reads. */
    *q++ = UINT64_C(0x008028a0f003d000) | light_dst(20) | (29u/2<<6) | l->one.word/2 | (1u<<20);
    *q++ = light_mad(0,20,0,l->k) | (UINT64_C(2)<<32);
    *q++ = UINT64_C(0x08a418a431041000) | l->one.word/2;
    *q++ = UINT64_C(0x08a519a411441001) | (26u/2<<6);
    *q++ = UINT64_C(0x08c118a811841001) | (28u/2<<6);
    *q++ = p[3];
    *q++ = clamp_x(122,61);
    *q++ = light_scale(LIGHT_I1,1,LIGHT_I1);
    *q++ = light_mad(LIGHT_I1,LIGHT_I1,48,l->one);
    *q++ = light_scale(LIGHT_I1,1,LIGHT_I1);
    *q++ = light_mad(LIGHT_I2,20,14,l->k);
    /* Pair the denominator product with the last fill-light dot,
     * then the reciprocal with the penultimate fill-light dot. */
    *q++ = UINT64_C(0x20841812d0288480) | (h[47]&63);
    *q++ = light_mad(LIGHT_I2,1,0,l->epsilon) | (UINT64_C(4)<<32) | (UINT64_C(2)<<30);
    *q++ = light_rcp_dot(0,l->incidence[2]);
    *q++ = light_scale(LIGHT_I2,2,21);
    *q++ = light_scale(44,2,14);
    *q++ = clamp_x(2,61);
    *q++ = clamp_x(0,0);
    *q++ = dot_xyz(LIGHT_I1,(Reg){SA,l->incidence[0]},0);
    *q++ = clamp_x(124,61);
}

/* Keep one diffuse accumulator in i1. The two Fresnel terms share
 * 1-F0 in r10..12 and use independent factors, (1-N.V)^5 and F.w. */
static void schedule_fresnel(uint64_t *out, const uint64_t *p, const Lighting *l) {
    const uint64_t *d = p+63;
    uint64_t *q = out;
    unsigned key = l->color[0];
    *q++ = UINT64_C(0x08a40b84cf440000) | (key/2<<6) | 7u;
    *q++ = light_color(0,l->color[1]);
    static const unsigned weights[] = {30,36,0,2};
    for (unsigned i = 0; i < 4; ++i) {
        *q++ = broadcast(2,TEMP,weights[i],1);
        *q++ = light_color(0,l->color[i+2]);
    }
    *q++ = d[8];
    *q++ = d[9];
    *q++ = d[10];
    *q++ = (d[11]&~(UINT64_C(63)<<22)) | (20u<<22);
    *q++ = (d[12]&~(UINT64_C(63)<<22)) | (21u<<22);

    *q++ = light_mul(LIGHT_I1,8,8);
    *q++ = light_scale(LIGHT_I1,1,8);
    *q++ = light_scale(LIGHT_I1,1,8);
    *q++ = light_scale(0,1,8);
    *q++ = pack_xyz((Reg){TEMP,10},2);
    *q++ = pack_xyz((Reg){TEMP,26},1);
    *q++ = UINT64_C(0x18b1898020111000) | (11u<<22);
    *q++ = UINT64_C(0x18b1888020089000) | (12u<<22);
    *q++ = light_mad(6,20,36,l->k);
    *q++ = light_mad(2,20,30,l->k);
    *q++ = UINT64_C(0x18b18b80ef511000) | ((l->fresnel&1)<<6) | l->fresnel/2;
    *q++ = UINT64_C(0x18e18980d0118100) | (16u<<22) | key/2;
    *q++ = UINT64_C(0x18e18080d0098500) | (17u<<22) | (key+2)/2;
}

static void schedule_reflections(uint64_t *out, const uint64_t *p, const Lighting *l) {
    const uint64_t *env = p+79;
    uint64_t *q = out;
    /* Project only after the last normal use. Keep both dependent taps
     * on a single wait and move them into the expired Fresnel scratch. */
    *q++ = env[0]&~(UINT64_C(1)<<43);
    *q++ = env[1];
    for (unsigned i = 0; i < 2; ++i) {
        *q++ = env[2+2*i];
        *q++ = (env[3+2*i]&~(UINT64_C(127)<<21)) | ((8u+4*i)<<21);
    }
    *q++ = env[6];
    *q++ = pack_xyz((Reg){TEMP,8},0);
    *q++ = (env[8]&~UINT64_C(63)) | 6u;
    *q++ = env[9];
    *q++ = env[10];

    /* Evaluate both remaining distribution denominators as XY. Each
     * reciprocal overlaps an independent multiply. The two weighted
     * colors are summed before multiplying by the common F0. */
    *q++ = UINT64_C(0x00a0298030000000) | (2u<<22) | (23u<<12) | (24u<<6) | l->one.word/2;
    *q++ = UINT64_C(0x0880190280000002); /* PA0.y = PA0.x * r4.y */
    *q++ = UINT64_C(0x08a4498480040002); /* r0.xy = PA0.xy * r4.xy */
    *q++ = light_mad(LIGHT_I1,1,6,l->epsilon);
    *q++ = UINT64_C(0x20843012001c0780) | 11u; /* i0 *= environment Fresnel || PA0 = rcp(i1) */
    *q++ = light_mul(LIGHT_I1,0,36) | (UINT64_C(2)<<30);
    *q++ = light_mul(LIGHT_I2,0,4);
    *q++ = light_mad(LIGHT_I2,LIGHT_I2,2,l->epsilon);
    *q++ = UINT64_C(0x20c02400101d2480) | 21u; /* r0 = i1 * scale || i1 = rcp(i2) */
    *q++ = light_scale(LIGHT_I1,1,30);
    *q++ = light_scale(LIGHT_I1,1,21);
    *q++ = UINT64_C(0x18e18b80df818140) | l->color[2]/2;
    *q++ = UINT64_C(0x00809982c000003e) | (l->color[3]/2<<6);
    *q++ = UINT64_C(0x00804880cf40003e) | ((l->color[3]+2)/2<<6);
    *q++ = UINT64_C(0x00a099843f800000) | (13u<<6) | l->ambient/2;
    *q++ = UINT64_C(0x00800a003f83d000) | (14u<<6) | (l->ambient+2)/2;

    /* Accumulate ambient and fill specular, environment, diffuse,
     * then the key highlight. Preserve the original scale operands. */
    *q++ = p[99]; /* Original environment scale and i2 addend. */
    *q++ = pack_xyz((Reg){TEMP,40},2);
    *q++ = UINT64_C(0x18b18b80ef110040) | ((p[76]>>6)&63);
    *q++ = pack_xyz((Reg){TEMP,32},2);
    *q++ = UINT64_C(0x18b18b802f110000) | 22u;
}

static void schedule_highlights(Image *im, uint64_t *p, unsigned roughness_pc) {
    Lighting l;
    /* The scalar diagnostics following tone mapping must still read
     * the texture alpha lanes, encoded normal, roughness and F0.
     * The caller has already checked the final F0 pack. */
    enum { key = 14, diffuse = 40, reflection = 68, tone = 100 };
    if (roughness_pc != tone+13 || im->temps > 49 || im->pa < 2 ||
        p[tone+5] != broadcast(2,TEMP,3,7) ||
        p[tone+8] != pack_xyz((Reg){TEMP,16},2) ||
        p[tone+10] != broadcast(1,TEMP,7,7) ||
        p[tone+13] != broadcast(1,TEMP,19,7) || !match_lighting(p,&l)) return;
    uint64_t code[tone];
    memcpy(code,p,key*sizeof *p);
    code[0] = clamp_x(30,61);
    code[3] = dot_xyz(LIGHT_I1,(Reg){SA,l.incidence[1]},0);
    code[4] = clamp_x(36,61);
    schedule_key(code+key,p,&l);
    schedule_fresnel(code+diffuse,p,&l);
    schedule_reflections(code+reflection,p,&l);
    memcpy(p,code,sizeof code);
    /* Only X of the final pair is written or read. */
    im->temps = 49;
    im->exact_temps = 1;
}
