/* Short lighting paths have zero to two glossy fills after the key.
 * Verify the scalar expression graph before the general
 * vector pass changes its temporaries. SA operands refer to packed
 * uniform roles, so changing the original binding offsets is allowed. */
static unsigned surface_sample(ScalarTrace *t, unsigned x, unsigned y) {
    trace_moves(t);
    unsigned i = t->pc;
    if (t->failed || i+2 > t->image->count || t->value[4] != x || t->value[5] != y ||
        t->ops[i].kind != 's' || t->ops[i].dst > 116 ||
        (t->image->code[i]&~(UINT64_C(127)<<21)) != UINT64_C(0xe001c400e0008080) ||
        t->image->code[i+1] != UINT64_C(0xf920080000000000)) {
        t->failed = 1;
        return 0;
    }
    unsigned base = TRACE_VALUE+MAX_CODE+4*i;
    for (unsigned j = 0; j < 4; ++j) t->value[t->ops[i].dst+j] = base+j;
    t->pc += 2;
    return base;
}

static unsigned surface_dot(ScalarTrace *t, const unsigned *n, unsigned row) {
    unsigned d = trace_op(t,'*',n[1],row+1,0);
    d = trace_op(t,'F',n[0],row,d);
    return trace_op(t,'F',n[2],row+2,d);
}

static unsigned surface_gloss(ScalarTrace *t, unsigned v, unsigned h, unsigned nv,
                              unsigned a2, unsigned *k, unsigned rough, int single) {
    unsigned q = trace_op(t,'*',h,h,0);
    unsigned bias = trace_op(t,'-',31,a2,0);
    q = trace_op(t,'F',q,bias,31);
    if (rough) {
        unsigned sum = trace_op(t,'+',rough,31,0);
        sum = trace_op(t,'*',sum,sum,0);
        *k = trace_op(t,'*',sum,single ? 25 : 29,0);
    }
    unsigned inv = trace_op(t,'-',*k,31,0);
    unsigned light = trace_op(t,'F',v,inv,*k);
    if (rough) inv = trace_op(t,'-',*k,31,0);
    unsigned view = trace_op(t,'F',nv,inv,*k);
    unsigned mask = trace_op(t,'*',light,view,0);
    unsigned scale = trace_op(t,'*',a2,single ? 27 : 25,0);
    q = trace_op(t,'*',q,q,0);
    q = trace_op(t,'F',q,mask,30);
    q = trace_op(t,'r',q,0,0);
    return trace_op(t,'*',scale,q,0);
}

/* Packed source roles before the light scheduler reallocates SA. */
typedef struct {
    unsigned loads, words, view, key, half_row, key_color, ambient;
    unsigned fill, fill_color, gloss_color, gloss_half, project;
} SurfaceRows;

static const SurfaceRows surface_rows[] = {
    { 9,30,39,42,46,53,50, 0, 0, 0, 0,56},
    {11,36,39,42,46,53,50,56,59, 0, 0,62},
    {15,46,41,69,47,54,73,57,66,60,63,38},
    {18,58,41,78,47,57,82,60,75,63,69,38}
};

static unsigned surface_lights(const Image *im, const ScalarOp *ops, unsigned tail,
                               unsigned *exponent) {
    unsigned lights = 0;
    for (unsigned i = 0; i < 4; ++i)
        if (im->load_count == surface_rows[i].loads) lights = i+1;
    if (!lights || im->uniform_base != 32 || tail < 28 || im->count-tail != 43 ||
        im->literal_count != 26 || im->one_word != 31 || im->literals[21-6] != 0x40000000u ||
        im->literals[23-6] != im->literals[24-6] || im->literals[26-6] != 0x3f000000u ||
        ops[5].target != 28 || ops[27].kind != 'j' || ops[9].target != 15 ||
        ops[14].target != im->count-1 || ops[27].target != im->count-1) return 0;
    const SurfaceRows *r = surface_rows+lights-1;
    int single = lights < 3;
    if (im->loaded_words != r->words || (lights == 4 && im->direction_row != 9)) return 0;
    const uint64_t *w = im->code;
    if (w[0] != UINT64_C(0xfa44070000000000) || w[1] != UINT64_C(0x0883108091120001) ||
        w[2] != UINT64_C(0x38800508c1080440) || w[3] != UINT64_C(0x38800500010c0100) ||
        w[4] != UINT64_C(0x4808868100038103) || w[5] != UINT64_C(0xfd00004000000000) ||
        w[6] != w[2] || w[7] != UINT64_C(0x38800500c10c0280) || w[8] != w[4] || w[9] != w[5] ||
        ops[14].kind != 'j' || w[17] != UINT64_C(0xe001c400e1008080) ||
        w[18] != UINT64_C(0xf920080000000000) ||
        ops[tail+3].a.word != (single ? 38u : lights == 3 ? 76u : 85u)) return 0;
    /* Both early returns use the same complete key row. Check all
     * channels, including alpha, before shortening the lighting load. */
    for (unsigned j = 0; j < 4; ++j) {
        const ScalarOp *a = ops+10+j, *b = ops+19+j, *m = ops+23+j;
        if (a->kind != 'm' || a->dst != j || a->a.bank != SA || a->a.word != r->key+j ||
            b->kind != '*' || !same_source(a->a,b->b) || b->a.bank != TEMP ||
            b->a.word != ops[17].dst+j || m->kind != 'm' || m->dst != j ||
            m->a.bank != TEMP || !input_from(ops+19,4+j,m->a,j)) return 0;
    }
    if (ops[17].kind != 's' || ops[15].kind != 'm' || ops[16].kind != 'm' ||
        ops[15].a.bank != PA || ops[15].a.word || ops[16].a.bank != PA || ops[16].a.word != 1 ||
        ops[15].dst != 4 || ops[16].dst != 5 || ops[7].a.bank != SA || ops[7].a.word != 20 ||
        ops[tail+41].a.word != 35) return 0;
    const unsigned thresholds[] = {26,22,18,16,14};
    for (unsigned i = 0; i < 5; ++i)
        if (ops[tail+4+7*i].a.word != thresholds[i] ||
            w[tail+6+7*i] != UINT64_C(0xfd00004000000000)) return 0;
    for (unsigned i = 28; i < tail; ++i) {
        const ScalarOp *q = ops+i;
        if (q->target || q->dst >= 120 || q->a.word >= 120 ||
            q->b.word >= 120 || q->addend.word >= 120) return 0;
    }
    ScalarTrace t = {im,ops,28,{0},0};
    for (unsigned j = 0; j < 120; ++j) t.value[j] = ~0u;
    unsigned bump = surface_sample(&t,TRACE_PA,TRACE_PA+1);
    unsigned samples[2];
    for (unsigned j = 0; j < 2; ++j) {
        unsigned zero = trace_op(&t,'0',0,0,0);
        unsigned u = trace_op(&t,'+',TRACE_PA,zero,0);
        unsigned v = trace_op(&t,'+',TRACE_PA+1,j ? 26 : 11,0);
        samples[j] = surface_sample(&t,u,v);
    }
    unsigned paint = samples[0], flat = samples[1];
    unsigned n[3], enc[3], base[3], f0[3], rgb[3], diffuse[3], f[3];
    for (unsigned j = 0; j < 3; ++j) n[j] = trace_op(&t,'-',flat+j,bump+j,0);
    for (unsigned j = 0; j < 3; ++j) enc[j] = trace_op(&t,'F',n[j],36,flat+j);
    for (unsigned j = 0; j < 3; ++j) n[j] = trace_op(&t,'*',enc[j],21,0);
    for (unsigned j = 0; j < 3; ++j) n[j] = trace_op(&t,'-',31,n[j],0);
    unsigned len = trace_op(&t,'*',n[1],n[1],0);
    len = trace_op(&t,'F',n[0],n[0],len);
    len = trace_op(&t,'F',n[2],n[2],len);
    len = trace_op(&t,'N',len,26,22);
    for (unsigned j = 0; j < 3; ++j) n[j] = trace_op(&t,'*',n[j],len,0);
    unsigned rough = trace_op(&t,'-',paint+3,31,0);
    rough = trace_op(&t,'F',rough,37,paint+3);
    for (unsigned j = 0; j < 3; ++j) base[j] = trace_op(&t,'*',32+j,paint+j,0);
    unsigned metal = trace_op(&t,'-',bump+3,31,0);
    for (unsigned j = 0; j < 3; ++j) f0[j] = trace_op(&t,'*',base[j],bump+3,0);
    for (unsigned j = 0; j < 3; ++j) f0[j] = trace_op(&t,'F',metal,23,f0[j]);
    unsigned nv = surface_dot(&t,n,r->view);
    nv = trace_op(&t,'M',nv,32,0);
    unsigned nl = surface_dot(&t,n,r->key);
    unsigned nh = surface_dot(&t,n,r->half_row);
    nl = trace_op(&t,'M',nl,32,0);
    nh = trace_op(&t,'M',nh,32,0);
    unsigned a2 = rough, k = 0;
    for (unsigned j = 0; j < 3; ++j) a2 = trace_op(&t,'*',a2,rough,0);
    unsigned spec = surface_gloss(&t,nl,nh,nv,a2,&k,rough,single);
    unsigned complement[3];
    for (unsigned j = 0; j < 3; ++j) complement[j] = trace_op(&t,'-',f0[j],31,0);
    for (unsigned j = 0; j < 3; ++j) f[j] = trace_op(&t,'F',complement[j],r->half_row+3,f0[j]);
    for (unsigned j = 0; j < 3; ++j) f[j] = trace_op(&t,'*',f[j],spec,0);
    for (unsigned j = 0; j < 3; ++j) f[j] = trace_op(&t,'*',f[j],nl,0);
    for (unsigned j = 0; j < 3; ++j) rgb[j] = trace_op(&t,'F',f[j],r->key_color+j,r->ambient+j);
    for (unsigned j = 0; j < 3; ++j) diffuse[j] = trace_op(&t,'F',nl,r->key_color+j,19);
    for (unsigned i = 0; i+1 < lights; ++i) {
        unsigned color = i ? r->gloss_color+3*(i-1) : r->fill_color;
        unsigned v = surface_dot(&t,n,i ? 48+3*i : r->fill);
        v = trace_op(&t,'M',v,32,0);
        for (unsigned j = 0; j < 3; ++j) diffuse[j] = trace_op(&t,'F',v,color+j,diffuse[j]);
        if (!i) continue;
        unsigned h = surface_dot(&t,n,r->gloss_half+3*(i-1));
        h = trace_op(&t,'M',h,32,0);
        unsigned g = surface_gloss(&t,v,h,nv,a2,&k,0,0);
        for (unsigned j = 0; j < 3; ++j) f[j] = trace_op(&t,'*',f0[j],color+j,0);
        g = trace_op(&t,'*',v,g,0);
        for (unsigned j = 0; j < 3; ++j) rgb[j] = trace_op(&t,'F',f[j],g,rgb[j]);
    }
    for (unsigned j = 0; j < 3; ++j) diffuse[j] = trace_op(&t,'*',diffuse[j],base[j],0);
    metal = trace_op(&t,'-',bump+3,31,0);
    for (unsigned j = 0; j < 3; ++j) diffuse[j] = trace_op(&t,'*',diffuse[j],metal,0);
    for (unsigned j = 0; j < 3; ++j) rgb[j] = trace_op(&t,'F',diffuse[j],15,rgb[j]);
    unsigned u = surface_dot(&t,n,r->project);
    unsigned v = surface_dot(&t,n,r->project+(single ? 3 : 6));
    v = trace_op(&t,'*',v,28,0);
    u = trace_op(&t,'F',u,28,single ? 25 : 29);
    v = trace_op(&t,'+',v,single ? 29 : 27,0);
    unsigned sharp = surface_sample(&t,u,v);
    unsigned zero = trace_op(&t,'0',0,0,0);
    u = trace_op(&t,'+',u,11,0);
    v = trace_op(&t,'+',v,zero,0);
    unsigned soft = surface_sample(&t,u,v);
    for (unsigned j = 0; j < 3; ++j) n[j] = trace_op(&t,'-',sharp+j,soft+j,0);
    for (unsigned j = 0; j < 3; ++j) n[j] = trace_op(&t,'F',n[j],rough,sharp+j);
    unsigned x = trace_op(&t,'-',nv,31,0);
    for (unsigned j = 0; j < 3; ++j) f[j] = lights == 1 ? complement[j] : trace_op(&t,'-',f0[j],31,0);
    unsigned power = x;
    unsigned degree = 1;
    while (!t.failed && t.pc < tail && ops[t.pc].kind == '*' && degree < 8) {
        power = trace_op(&t,'*',power,x,0);
        ++degree;
    }
    if (degree < 2) return 0;
    *exponent = degree;
    for (unsigned j = 0; j < 3; ++j) f[j] = trace_op(&t,'F',f[j],power,f0[j]);
    for (unsigned j = 0; j < 3; ++j) n[j] = trace_op(&t,'*',n[j],n[j],0);
    for (unsigned j = 0; j < 3; ++j) n[j] = trace_op(&t,'*',n[j],f[j],0);
    for (unsigned j = 0; j < 3; ++j) rgb[j] = trace_op(&t,'F',n[j],17,rgb[j]);
    for (unsigned j = 0; j < 3; ++j) f[j] = trace_op(&t,'+',rgb[j],1,0);
    for (unsigned j = 0; j < 3; ++j) {
        unsigned inv = trace_op(&t,'r',f[j],0,0);
        rgb[j] = trace_op(&t,'*',rgb[j],inv,0);
    }
    if (t.failed || t.pc != tail) return 0;
    for (unsigned j = 0; j < 3; ++j) {
        unsigned values[] = {rgb[j],flat+3,enc[j],bump+3,rough,f0[j]};
        for (unsigned i = 0; i < 6; ++i)
            if (trace_input(&t,ops[tail+i*7+j].a) != values[i]) return 0;
    }
    return lights;
}

/* Keep base RGB in i1 until the last diffuse multiply. The normal
 * leaves i0 only after its Z lane has been saved for projection. */
static void schedule_final_gloss(Image *im, unsigned power) {
    unsigned old_tone = 137+power, removed = power < 4 ? 23 : 22;
    unsigned tone = old_tone-removed;
    uint64_t *w = im->code;
    if (!im->staged_xy || im->count != old_tone+31 || im->predicate_count != 18 ||
        w[2] != (UINT64_C(0xf900004000000000) | (im->count-11)) ||
        w[7] != UINT64_C(0x08244184b3041005) || w[18] != UINT64_C(0x2000390002c6939b) ||
        w[120] != UINT64_C(0x18618180c0098137) || w[122] != UINT64_C(0x00208180f0002384) ||
        w[124] != UINT64_C(0x00208180f0002383) || w[129] != UINT64_C(0x18a18b940f5d0116) ||
        w[130] != UINT64_C(0x18b18b801f11000b) || w[131] != UINT64_C(0x18e18b800f11813c) ||
        w[old_tone] != UINT64_C(0x18a18b84cf9d0040) || w[old_tone+13] != broadcast(1,TEMP,22,7) ||
        w[old_tone+17] != pack_xyz((Reg){TEMP,8},2)) return;
    LightRegs regs = {{32,36},6,4,28,8,4,14,12,38,34,40,46,42,48,20,24};
    if (power == 2) {
        regs = (LightRegs){{42,46},12,4,38,4,14,8,2,48,26,32,44,28,34,4,22};
    } else if (power == 3) {
        regs = (LightRegs){{34,38},6,4,30,8,4,14,12,44,28,36,46,40,48,20,24};
    } else if (power == 4) {
        regs.scale = 40;
        regs.squares = 38;
    } else if (power >= 6) {
        regs.direction[1] = 34;
        regs.projection = 36;
        if (power >= 7) {
            regs.direction[0] = 28;
            regs.projection = 38;
            regs.scale = 36;
            regs.reflectance = 24;
            regs.key_rgb = 30;
            if (power == 8) {
                regs.offset = 48;
                regs.specular = 46;
            }
        }
    }
    Lighting l = {0};
    l.regs = &regs;
    l.fills = 3;
    l.power = power;
    l.paired_square = power == 2;
    l.color[2] = 63;
    l.color[3] = 66;
    l.ambient = 82;
    l.one = (Reg){SA,31};
    l.epsilon = (Reg){SA,30};
    l.k = (Reg){TEMP,regs.k};
    const uint64_t relaxed = ~(UINT64_C(1)<<55);
    const uint64_t unprotected = ~(UINT64_C(1)<<43);
    enum { first = 7 };
    uint64_t code[115+8], *q = code+first;

    /* Signed normal reconstruction overlaps the independent paint tap. */
    *q++ = w[10]&relaxed;
    *q++ = w[11];
    *q++ = w[12]&unprotected;
    *q++ = w[13]&unprotected;
    *q++ = UINT64_C(0x002221807000810d);
    *q++ = UINT64_C(0x000220807040910d);
    *q++ = UINT64_C(0x08244186b0041000) | (w[7]&63);
    *q++ = UINT64_C(0xe001c405e1000080);
    *q++ = UINT64_C(0xf920080100000000);
    *q++ = pack_xyz((Reg){TEMP,0},0)&relaxed;
    *q++ = w[15];
    *q++ = w[16];
    *q++ = w[17]-(8u<<12);
    *q++ = UINT64_C(0x200039000266938b);
    *q++ = f32_mul(LIGHT_I1,19,19)&relaxed;
    *q++ = f32_scale(0,1,19)&relaxed;
    *q++ = dot_xyz(LIGHT_I1,(Reg){SA,41},0)&relaxed;
    unsigned nv = l.paired_square ? regs.view : 2;
    *q++ = clamp_x(nv,61)&relaxed;
    for (unsigned j = 0; j < 2; ++j)
        *q++ = UINT64_C(0x18018800c03e4200) | f32_dst(regs.projection+j) | (19+3*j);
    const unsigned rows[] = {51,54,60};
    for (unsigned i = 0; i < 3; ++i) {
        uint64_t mask = i == 2 ? relaxed : ~UINT64_C(0);
        *q++ = dot_xyz(LIGHT_I1,(Reg){SA,rows[i]},0)&mask;
        *q++ = clamp_x(i == 2 ? regs.key : regs.direction[i],61)&mask;
    }

    /* Base and metalness. Pair the masking square with the first
     * half-vector dot and reuse PA0 after the UV reads. */
    *q++ = pack_xyz((Reg){TEMP,8},1);
    *q++ = UINT64_C(0x18e18b80df518100) | 32u/2;
    *q++ = f32_mul(LIGHT_I2,0,19)&relaxed;
    *q++ = UINT64_C(0x18618880e0018040) | f32_dst(regs.scale) | 25u/2;
    *q++ = UINT64_C(0x008028a0ff84330b);
    *q++ = UINT64_C(0x18b1898010102043) | (regs.reflectance/2<<22);
    *q++ = UINT64_C(0x18b1888010082043) | ((regs.reflectance/2+1)<<22);
    *q++ = UINT64_C(0x080418803fa4924f);
    *q++ = UINT64_C(0x20051812e0088880) | 69u/2;
    *q++ = UINT64_C(0x08001880b0000000) | f32_dst(regs.k) | 29u/2;
    *q++ = f32_mad(regs.offset,0,19,(Reg){SA,21})&relaxed;
    *q++ = clamp_x(LIGHT_I2,62);
    *q++ = UINT64_C(0x20841810e0088880) | (regs.squares<<21) | 72u/2;
    *q++ = clamp_x(LIGHT_I2,62);
    *q++ = f32_scale(regs.squares+1,2,LIGHT_I2);
    *q++ = UINT64_C(0x0028a4f010038f) | f32_dst(regs.visibility);
    unsigned product = l.paired_square ? view_product(&l) : 0;
    *q++ = f32_mad(product,regs.visibility,nv,l.k)&relaxed;
    if (!l.paired_square) *q++ = UINT64_C(0x08a418a43004104f) | (regs.view/2<<22);
    *q++ = UINT64_C(0x08a519a410041001) | (regs.complement/2<<22) | (regs.reflectance/2<<6);
    *q++ = UINT64_C(0x08c118a810041001) | ((regs.complement/2+1)<<22) | ((regs.reflectance/2+1)<<6);

    /* Keep i1 live across the key distribution and visibility terms. */
    *q++ = dot_xyz(LIGHT_I2,(Reg){SA,47},0)&relaxed;
    *q++ = clamp_x(LIGHT_I2,62)&relaxed;
    *q++ = f32_scale(LIGHT_I2,2,LIGHT_I2)&relaxed;
    *q++ = f32_mad(LIGHT_I2,LIGHT_I2,regs.offset,l.one)&relaxed;
    *q++ = (f32_scale(0,2,LIGHT_I2)&relaxed) | (UINT64_C(2)<<32);
    *q++ = f32_mad(LIGHT_I2,regs.visibility,regs.key,l.k)&relaxed;
    *q++ = (f32_scale(LIGHT_I2,2,0)&relaxed) | (UINT64_C(2)<<30);
    *q++ = f32_mad(LIGHT_I2,LIGHT_I2,product,l.epsilon)&relaxed;
    unsigned fill_dot = l.paired_square ? 0 : 2;
    *q++ = light_rcp_dot(fill_dot,78)&relaxed;
    *q++ = UINT64_C(0x2040200a20150880) | regs.scale; /* scale || save normal Z */
    *q++ = f32_scale(regs.specular,2,regs.key);
    *q++ = clamp_x(120,fill_dot/2);
    *q++ = UINT64_C(0x08c00b84cfa88000) | (57u/2<<6) | regs.key/2;
    *q++ = UINT64_C(0x18b18b80cf012140) | 75u/2;
    for (unsigned j = 0; j < 2; ++j) {
        *q++ = broadcast(2,TEMP,regs.direction[j],1);
        *q++ = light_color(0,l.color[2+j]) & ~UINT64_C(0x00401000);
    }
    *q++ = UINT64_C(0x088418a03fa490cf);
    *q++ = UINT64_C(0x20814100cfad6380) | 19u/2; /* diffuse bias || scale base */
    /* A cubic chain can issue the F0 move with the diffuse XY
     * product. For a square, the move pairs with the square itself. */
    if (power == 3)
        *q++ = UINT64_C(0x2084351020160780) | (regs.diffuse<<20) | regs.reflectance/2;
    else *q++ = UINT64_C(0x18e181800011813d) | (regs.diffuse/2<<22);
    *q++ = UINT64_C(0x08802880000d0f7c) | ((regs.diffuse/2+1)<<22);

    if (l.paired_square) {
        /* Both products are independent of the following view subtract. */
        q[-1] &= unprotected;
        *q++ = f32_mad(fill_product(&l),regs.visibility,regs.direction[1],l.k)&unprotected;
        *q++ = f32_mad(2,regs.visibility,regs.direction[0],l.k);
        *q++ = UINT64_C(0x08a418a43f04100f) | (regs.view/2<<6);
        *q++ = UINT64_C(0x20c420000fb60080) | regs.complement/2;
    } else {
        *q++ = f32_mul(120,regs.view,regs.view);
        for (unsigned j = 2; j < l.power; ++j) *q++ = f32_scale(120,0,regs.view);
        *q++ = pack_xyz((Reg){TEMP,regs.complement},1);
    }
    if (power != 3) *q++ = pack_xyz((Reg){TEMP,regs.reflectance},2);
    *q++ = UINT64_C(0x18b189801011203c) | (regs.environment/2<<22);
    *q++ = UINT64_C(0x18b188801008a03c) | ((regs.environment/2+1)<<22);
    if (!l.paired_square) {
        *q++ = f32_mad(6,regs.visibility,regs.direction[1],l.k);
        *q++ = f32_mad(2,regs.visibility,regs.direction[0],l.k);
    }
    *q++ = UINT64_C(0x18b18b80df112000) | 50u/2;
    *q++ = UINT64_C(0x18e18180c0118140) | (regs.key_rgb/2<<22) | 57u/2;
    *q++ = UINT64_C(0x08c02088c008803c) | ((regs.key_rgb/2+1)<<22) | (59u/2<<6);
    if (q != code+tone-32) return;
    schedule_reflections(q,w+120,&l);

    /* Only the skip edge spans this block. Keep the verified tone map,
     * diagnostic selects and both return arms, updating the two moves. */
    im->literals[21-6] = im->literals[27-6] = 0xbf800000u;
    w[old_tone+13] = broadcast(1,TEMP,19,7);
    w[old_tone+17] = pack_xyz((Reg){TEMP,regs.reflectance},2);
    memmove(w+tone,w+old_tone,(im->count-old_tone)*sizeof *w);
    memcpy(w+first,code+first,(tone-first)*sizeof *w);
    w[2] -= removed;
    im->count -= removed;
    im->temps = (regs.specular > regs.offset ? regs.specular : regs.offset)+1;
    if (regs.scale >= im->temps) im->temps = regs.scale+1;
    im->exact_temps = 1;
}

/* One or two load batches fit behind the staged selector. The complete
 * direction is only needed by the two short returns. Fetch it into the
 * expired selector after the comparisons, then finish on the Z gather. */
static unsigned short_setup(Image *im, const ScalarOp *tail, unsigned lights, unsigned power) {
    int view_first = power >= 6;
    const SurfaceRows *r = surface_rows+lights-1;
    unsigned src[14] = {32,36,r->project,r->project+(lights < 3 ? 3 : 6),view_first ? r->view : r->half_row,
                        view_first ? r->half_row : r->view,
                        lights == 1 ? r->key : r->key_color,lights == 1 ? r->key_color : r->key};
    /* For the longest chain, issue the view dot between the projection
     * loads. The Z gather then reads the second coefficient from SA46. */
    if (power == 8) {
        src[4] = src[3];
        src[3] = r->view;
    }
    unsigned n = 8, offsets[14], key = 0;
    if (lights == 3) {
        src[n++] = 51;
        src[n++] = r->gloss_color;
        src[n++] = r->gloss_half;
    }
    if (lights > 1) {
        src[n++] = r->fill_color;
        src[n++] = r->fill;
    }
    src[n++] = r->ambient;
    for (unsigned i = 0; i < n; ++i) {
        unsigned j = 0;
        while (j < im->load_count && im->loads[j].dst != src[i]) ++j;
        if (j == im->load_count) return 0;
        offsets[i] = im->loads[j].offset;
        if (src[i] == r->key) key = offsets[i];
        unsigned width = i == 1 ? (lights == 3 ? 2 : 3) :
                         i == 0 || src[i] == r->half_row || src[i] == r->key ? 4 : 3;
        if (im->loads[j].width != width) return 0;
    }
    if (offsets[1]+4 > im->uniforms || (lights == 3 &&
        (im->loads[8].dst != 76 || im->loads[8].offset != offsets[1]+2))) return 0;
    if (!im->project_slots || !project_offsets(im,im->literals[(lights < 3 ? 25 : 29)-6],
        im->literals[(lights < 3 ? 29 : 27)-6],im->literals[11-6])) return 0;
    /* Pair the negative distribution bias with its other scalar inputs. */
    const unsigned key_only[] = {27,22,30,0,23,24,26,0,25,28};
    const unsigned with_gloss[] = {0,22,25,23,24,26,0,30,29,28};
    const unsigned *order = lights < 3 ? key_only : with_gloss;
    uint32_t pool[10];
    for (unsigned j = 0; j < 10; ++j)
        pool[j] = order[j] ? im->literals[order[j]-6] : 0xbf800000u;
    memcpy(im->literals+21-6,pool,sizeof pool);
    if (lights == 1 && power != 2) {
        uint32_t t = im->literals[17-6];
        im->literals[17-6] = im->literals[19-6];
        im->literals[19-6] = t;
    }
    /* Rows starting with view at index 5 have three words each.
     * Align the four-word return row after ambient RGB. */
    unsigned ambient = 48+3*(n-6), full = (ambient+4)&~1u;
    im->load_count = n;
    im->load_prefix = 2;
    im->staged_xy = 36;
    im->loaded_words = full+4-im->uniform_base;
    im->mask_words = 24;
    unsigned dst = 32;
    for (unsigned i = 0; i < n; ++i) {
        im->loads[i].offset = offsets[i];
        im->loads[i].dst = i == 1 ? ambient+1 : dst;
        im->loads[i].width = i < 2 || src[i] == r->half_row ? 4 : 3;
        dst += i == 1 ? 2 : im->loads[i].width;
    }
    uint64_t *sec = im->predicates;
    *sec++ = broadcast(0,PA,ambient+3,7);
    for (unsigned j = 0; j < 5; ++j) {
        unsigned rhs = tail[4+7*j].a.word;
        uint64_t test = j ? UINT64_C(0x78c0caa02fb3be00) | rhs/2 : UINT64_C(0x78c1caa01fb3be0c);
        sec = store_mask(sec,test,full+22-4*j,j == 4);
    }
    *sec++ = UINT64_C(0xe8833084a0000000) | (full<<21) | (key<<7);
    *sec++ = UINT64_C(0xf920000000000000);
    *sec++ = UINT64_C(0x40800d7ea0198000) | ((full+4)<<21) | (full<<7) | (full+2);
    *sec++ = UINT64_C(0x40840d8ea0021400) | (power == 8 ? 46u : 0x1002au) | ((full+26)<<21);
    im->predicate_count = (unsigned)(sec-im->predicates);
    im->end_on_projection = 1;
    return full;
}

typedef struct {
    unsigned projection, rough, encoded, f0, view, environment, diffuse, key_rgb, temps;
    unsigned power, nv, cube, key, base_xy, base_z;
    int view_first;
    unsigned incidence, scale, k, specular, fill_rgb;
} ShortRegs;

static unsigned normal_z(const ShortRegs *r) {
    if (r->incidence) return r->power >= 7 ? 14 : 0;
    return r->power == 3 && !r->base_xy ? 14 : 6;
}

/* The environment taps share their projection and a single wait. The
 * first predicate mask is fetched alongside the blue reciprocal. */
static uint64_t *short_environment(uint64_t *q, const ShortRegs *r, unsigned full, unsigned lights) {
    unsigned z = normal_z(r);
    *q++ = (z ? UINT64_C(0x0800418230000000) | (z/2<<6) : UINT64_C(0x08004182b0000000)) |
           (full+26)/2;
    *q++ = UINT64_C(0x0824418420041000) | (r->projection/2<<6);
    for (unsigned j = 0; j < 2; ++j) {
        *q++ = UINT64_C(0x00208182f00003c0) | (4-j);
        *q++ = UINT64_C(0xe001c404e0000080) | ((8+4*j)<<21);
    }
    *q++ = UINT64_C(0xf920080000000000);
    *q++ = pack_xyz((Reg){TEMP,8},0);
    *q++ = UINT64_C(0x18a18b940f5d0106);
    *q++ = UINT64_C(0x18b18b801f110000) | r->rough/2;
    unsigned ambient = full-(lights == 3 ? 4 : 3);
    *q++ = UINT64_C(0x20843110cfb60380) | ((uint64_t)(ambient&1)<<48) | ambient/2;
    *q++ = UINT64_C(0x18e18b800f118100) | r->environment/2;
    *q++ = UINT64_C(0x18b18b80cf111040) | (lights == 1 && r->power != 2 ? 9u : 8u);
    *q++ = pack_xyz((Reg){TEMP,r->diffuse},1);
    *q++ = UINT64_C(0x18b18b80df110047);
    if (lights == 3) {
        *q++ = broadcast(1,TEMP,2,1);
        *q++ = UINT64_C(0x18b18b801f010100) | r->fill_rgb/2;
    }
    *q++ = pack_xyz((Reg){TEMP,r->key_rgb},1);
    *q++ = UINT64_C(0x18b18b801f110000) | (lights == 3 ? r->specular/2 : 1u);
    *q++ = UINT64_C(0x18a18b84cf5d0040);
    *q++ = UINT64_C(0x20847400e0150780) | (full+22)/2;
    *q++ = UINT64_C(0x3080080800003e82);
    *q++ = UINT64_C(0x3080081000203e81);
    *q++ = UINT64_C(0x18e18b800f118100);
    const unsigned values[] = {3,r->encoded,7,r->rough,r->f0};
    for (unsigned j = 0; j < 5; ++j) {
        unsigned scalar = j == 0 || j == 2 || j == 3;
        if (scalar) *q++ = broadcast(1,TEMP,values[j],7);
        if (j) *q++ = pack_xyz((Reg){SA,full+22-4*j},scalar ? 2 : 1);
        if (!scalar) *q++ = pack_xyz((Reg){TEMP,values[j]},2);
        *q++ = scalar ? UINT64_C(0x38804da007f3ef7c) : UINT64_C(0x38804da007f3dfbc);
    }
    *q++ = UINT64_C(0x38800508c8f00440);
    *q++ = UINT64_C(0x40810d7e2019bc00);
    *q++ = UINT64_C(0xf80000400000000a);
    *q++ = UINT64_C(0x48a8c691f003888a);
    *q++ = UINT64_C(0xf900004000000007);
    *q++ = UINT64_C(0xe001c404e0000080);
    *q++ = UINT64_C(0xf920080000000000);
    *q++ = UINT64_C(0x40c00dbc0f998002);
    *q++ = UINT64_C(0x40800dbcffb98000) | (full<<7) | (full+2);
    *q++ = UINT64_C(0x10a4478600040f3d);
    *q++ = UINT64_C(0xf800004000000002);
    *q++ = UINT64_C(0x40810b7ee0198000) | ((full+4)<<7);
    return q;
}

/* A quadratic complement can wait until the diffuse product. With
 * eight factors the view dot has already issued beside the XY move.
 * Both cases leave i2 available for the restored normal. */
static uint64_t *short_spilled_normal(uint64_t *q, const ShortRegs *r, unsigned lights) {
    unsigned solo = lights == 1, lane = 120+2*solo;
    const uint64_t unprotected = ~(UINT64_C(1)<<43);
    *q++ = UINT64_C(0x008020a0f0145492) | f32_dst(lane);
    *q++ = UINT64_C(0x18a18804001c0045) | f32_dst(r->rough) | (solo<<12);
    *q++ = f32_mul(lane,r->rough,r->rough)&unprotected;
    *q++ = f32_scale(r->cube,solo,r->rough)&(solo ? ~UINT64_C(0) : unprotected);
    if (solo) {
        *q++ = pack_xyz((Reg){TEMP,8},1);
        *q++ = UINT64_C(0x18e18b80df518110);
    } else {
        *q++ = UINT64_C(0x08a4418430040110) | (r->base_xy/2<<22);
        *q++ = UINT64_C(0x08c00888c0040445) | (r->base_z/2<<22);
    }
    *q++ = pack_xyz((Reg){TEMP,4},2);
    if (!r->view_first) {
        if (solo) {
            *q++ = dot_xyz(0,(Reg){SA,48},2) | (UINT64_C(2)<<32);
            *q++ = clamp_x(r->nv,0) | UINT64_C(0x0000000420000000);
        } else {
            *q++ = dot_xyz(120,(Reg){SA,48},2);
            *q++ = clamp_x(r->nv,60);
        }
    }
    if (solo) *q++ = UINT64_C(0x20851110c0142499) | (r->base_xy<<20);
    else *q++ = dot_xyz(120,(Reg){SA,54},2)&unprotected;
    *q++ = clamp_x(r->key,60);
    *q++ = UINT64_C(0x008028a0ff04334c);
    if (solo) {
        *q++ = UINT64_C(0x18b18b801f100043);
        *q++ = UINT64_C(0x38800d1001000f40) | (r->base_z/2<<18);
    } else {
        *q++ = UINT64_C(0x00801180000431fc) | (r->f0/2<<22);
        *q++ = UINT64_C(0x008000800004323c) | ((r->f0/2+1)<<22) |
               (r->view_first ? 0 : UINT64_C(1)<<43);
    }
    if (r->view_first)
        *q++ = UINT64_C(0x08a418a43004100f) | (r->view/2<<22) | (r->nv/2<<6);
    *q++ = UINT64_C(0x088018803f00100f) | (solo<<22) | (r->rough/2<<6);
    *q++ = solo ? UINT64_C(0x20c420002fb61482) : UINT64_C(0x20c420001f960082);
    *q++ = UINT64_C(0x18e18880c041804e) | ((1+solo)<<28);
    *q++ = UINT64_C(0x008028a0f013038f) | ((13+solo)<<12);
    *q++ = solo ? UINT64_C(0x18a38b944f9d0041) :
                  UINT64_C(0x08a51ba41f841001) | (r->f0/2<<6);
    return q;
}

/* Allocate the live values that span the two highlight evaluations.
 * Long power chains spill the normal and reuse i0 for a half-angle dot.
 * Short chains retain the base in i1, freeing i2 for the key. */
typedef struct {
    unsigned lane, denominator, visibility, view_mask, complement;
} GlossRegs;

static GlossRegs gloss_registers(unsigned power) {
    switch (power) {
    case 2: return (GlossRegs){2,8,6,4,10};
    case 3: return (GlossRegs){2,14,12,6,8};
    case 7: return (GlossRegs){1,22,20,2,8};
    case 8: return (GlossRegs){2,32,30,2,8};
    default: return (GlossRegs){1,14,12,2,8};
    }
}

static uint64_t *short_projection(uint64_t *q, const ShortRegs *r) {
    for (unsigned j = 0; j < 2; ++j) {
        int even_y = j && r->power == 8;
        *q++ = (even_y && r->incidence == 0 ? UINT64_C(0x18018000c03e4000) : UINT64_C(0x18018800c03e4000)) |
               f32_dst(r->projection+j) | (j ? (even_y ? 0x216u : 0x454u) : 0x213u);
    }
    return q;
}

static uint64_t *short_paint(uint64_t *q) {
    *q++ = UINT64_C(0x08244186b0041005);
    *q++ = UINT64_C(0xe001c405e1000080);
    *q++ = UINT64_C(0xf920080100000000);
    return q;
}

static uint64_t *short_view(uint64_t *q, const ShortRegs *r, uint64_t mask) {
    unsigned row = r->power == 8 ? 41 : r->view_first ? 44 : 48;
    *q++ = dot_xyz(LIGHT_I1,(Reg){SA,row},0)&mask;
    *q++ = clamp_x(r->nv,61)&mask;
    return q;
}

/* Spill the normal across the paint tap if the view and projection
 * need different internal registers. Keep Z live through projection. */
static uint64_t *short_material(uint64_t *q, const ShortRegs *r, unsigned lights) {
    const uint64_t relaxed = ~(UINT64_C(1)<<55);
    unsigned fill = lights == 3;
    int spill = fill && r->power >= 7;
    if (fill && !spill) {
        *q++ = pack_xyz((Reg){TEMP,4},0)&relaxed;
        *q++ = UINT64_C(0x18218bc40f1d0100);
        *q++ = UINT64_C(0x00208180c203c480);
        *q++ = UINT64_C(0x00000080c24bc481);
        *q++ = UINT64_C(0x002221807000810d);
        *q++ = UINT64_C(0x000220807040910d);
    } else {
        *q++ = pack_xyz((Reg){TEMP,0},0)&relaxed;
        *q++ = UINT64_C(0x18218b940f5d0102);
        *q++ = UINT64_C(0x18318b80df110012);
        *q++ = spill ? UINT64_C(0x00222b807f43c10d) : UINT64_C(0x00220b807f43c10e);
        *q++ = UINT64_C(0x20045500200804fc) | (r->encoded<<20); /* save XY || sum squares */
        *q++ = UINT64_C(0x38800d1001000f00) | ((r->encoded/2+1)<<18);
        if (spill) {
            *q++ = UINT64_C(0x000008a0ff03e34b);
            *q++ = UINT64_C(0x186181800181813d);
            *q++ = UINT64_C(0x0800008001cd0f7c);
        } else {
            *q++ = UINT64_C(0x000008a0ff13e34b);
            *q++ = UINT64_C(0x18618b800f01813d);
        }
    }
    if (fill) {
        q = short_paint(q);
        if (spill) {
            *q++ = pack_xyz((Reg){TEMP,12},0)&relaxed;
            if (r->power == 8) q = short_view(q,r,~UINT64_C(0));
        } else {
            *q++ = pack_xyz((Reg){TEMP,0},0)&relaxed;
            *q++ = dot_xyz(LIGHT_I1,(Reg){TEMP,120},0)&relaxed;
            *q++ = UINT64_C(0x000008a0ff43d34b);
            *q++ = UINT64_C(0x18618b801f01813c);
        }
        q = short_projection(q,r);
        if (r->power == 7) q = short_view(q,r,~UINT64_C(0));
    } else {
        unsigned pair = normal_z(r)/2-1;
        if (r->power == 8) {
            *q++ = UINT64_C(0x20851110d0540094); /* view dot || save normal XY */
            *q++ = clamp_x(r->nv,61);
        }
        q = short_projection(q,r);
        if (r->power != 8) *q++ = UINT64_C(0x3880052003000f00) | (pair<<18);
        *q++ = UINT64_C(0x3800051001000f00) | ((pair+1)<<18);
        q = short_paint(q);
    }
    /* A longer dependent chain advances N.V and frees i1 for the
     * roughness interpolation. Assign the first result the higher pair. */
    uint64_t mask = fill && !spill ? relaxed : ~UINT64_C(0);
    unsigned lane = fill || r->view_first;
    if (!fill && (r->power == 2 || r->power == 8))
        return short_spilled_normal(q,r,lights);
    if (r->view_first && !fill) {
        *q++ = pack_xyz((Reg){TEMP,4},0);
        *q++ = dot_xyz(LIGHT_I1,(Reg){SA,44},0);
        *q++ = clamp_x(r->nv,61);
    }
    *q++ = (UINT64_C(0x008020a0f0145492) | f32_dst(lane ? LIGHT_I1 : 120) |
            ((uint64_t)lane<<43))&mask;
    *q++ = (UINT64_C(0x18a18804001c0045) | f32_dst(r->rough) | (lane<<12))&mask;
    int late_view = fill && r->power <= 3;
    if (!spill && !late_view && (!r->view_first || fill)) {
        if (!fill) *q++ = pack_xyz((Reg){TEMP,normal_z(r)-2},0);
        q = short_view(q,r,mask);
    }
    *q++ = f32_mul(LIGHT_I1,r->rough,r->rough)&mask;
    *q++ = f32_scale(r->cube,1,r->rough)&mask;
    if (late_view) q = short_view(q,r,mask);
    unsigned base = fill ? 3-gloss_registers(r->power).lane : 2;
    *q++ = pack_xyz((Reg){TEMP,8},base);
    *q++ = base == 1 ? UINT64_C(0x18e18b80df518110) : UINT64_C(0x18e18b80ef918110);
    return q;
}

static uint64_t *short_complement(uint64_t *q, unsigned dst, unsigned f0) {
    *q++ = UINT64_C(0x08a519a410041001) | (dst/2<<22) | (f0/2<<6);
    *q++ = UINT64_C(0x08c118a810041001) | ((dst/2+1)<<22) | ((f0/2+1)<<6);
    return q;
}

/* For a single highlight, preserve the normal in i2 or i0 according
 * to whether a diffuse fill dot can issue with the reciprocal. */
static uint64_t *short_key(uint64_t *q, const ShortRegs *r, unsigned lights) {
    int solo = lights == 1;
    unsigned key = r->key;
    int spilled = r->power == 2 || r->power == 8;
    unsigned lane = solo && !spilled ? 2 : 1, tmp = 120+2*lane;
    if (!spilled) {
        *q++ = solo ? UINT64_C(0x20851110c0140899) | (r->base_xy<<20) : dot_xyz(120,(Reg){SA,54},0);
        *q++ = clamp_x(key,60);
        *q++ = UINT64_C(0x008028a0ff04334c);
        if (solo) {
            *q++ = UINT64_C(0x18b18b802f500043);
            *q++ = UINT64_C(0x38800d1001000f80) | (r->base_z/2<<18);
        } else {
            *q++ = UINT64_C(0x18b1898020100043) | (r->f0/2<<22);
            *q++ = UINT64_C(0x18b1888020080043) | ((r->f0/2+1)<<22);
        }
        uint64_t complement = UINT64_C(0x08a418a43004100f) | (r->view/2<<22) | (r->nv/2<<6);
        int cubic = !solo && r->power == 3;
        if (!cubic && r->view >= 8) *q++ = complement;
        *q++ = UINT64_C(0x088018803f00100f) | (r->rough/2<<6);
        *q++ = cubic ? f32_scale(120,0,120) : solo ? UINT64_C(0x20c420000fd60082) : UINT64_C(0x20c420001f960082);
        *q++ = UINT64_C(0x18e18880c041804e) | ((unsigned)(!solo && !cubic)<<28);
        if (r->view < 8 || cubic) *q++ = complement;
        *q++ = UINT64_C(0x008028a0f010038f) | ((solo || cubic ? 60u : 61u)<<12);
        if (solo) *q++ = UINT64_C(0x18a38b944f1d1041);
        else {
            q = short_complement(q,cubic ? 8 : 16,r->f0);
            if (cubic) *q++ = pack_xyz((Reg){TEMP,12},0);
        }
    }
    *q++ = dot_xyz(tmp,(Reg){SA,r->view_first ? 47u : 44u},solo ? lane : 0);
    *q++ = clamp_x(tmp,tmp/2);
    uint64_t square = f32_scale(0,lane,tmp) | (UINT64_C(2)<<32);
    *q++ = square;
    *q++ = f32_mad(tmp,r->cube,r->rough,(Reg){SA,24});
    *q++ = f32_mad(tmp,0,tmp,(Reg){SA,31}) | (UINT64_C(1)<<34);
    *q++ = square;
    *q++ = f32_mad(tmp,0,key,(Reg){TEMP,2});
    *q++ = f32_scale(0,lane,0) | (UINT64_C(2)<<32) | (UINT64_C(2)<<30);
    *q++ = f32_mad(tmp,0,r->nv,(Reg){TEMP,2});
    *q++ = f32_mad(tmp,0,tmp,(Reg){SA,23}) | (UINT64_C(1)<<34);
    if (solo && r->power == 2) {
        /* Pair the key Fresnel blend with the distribution reciprocal. */
        *q++ = UINT64_C(0x20810012d03c2797);
        *q++ = f32_mul(0,r->cube,r->rough);
        *q++ = UINT64_C(0x08840882c0248280) | key/2;
        *q++ = UINT64_C(0x0880088280000000);
        *q++ = UINT64_C(0x08801880a0400000);
        return q;
    }
    *q++ = solo ? UINT64_C(0x3080080200002002) | (tmp/2<<7) : UINT64_C(0x20847010d005049e);
    *q++ = f32_mul(0,r->cube,r->rough) | (UINT64_C(2)<<32);
    unsigned acc = solo ? tmp : 120;
    *q++ = UINT64_C(0x08840880c0248280) | f32_dst(acc) | key/2;
    *q++ = f32_scale(acc,solo ? lane : 0,0) | (UINT64_C(2)<<30);
    *q++ = solo ? UINT64_C(0x18e1888080418040) | (lane<<28) : f32_scale(2,1,120);
    return q;
}

/* The additional glossy fill shares the masking coefficient, numerator
 * and view term. Pair its half-angle dot with the roughness square. */
static uint64_t *short_gloss_key(uint64_t *q, const ShortRegs *r) {
    GlossRegs g = gloss_registers(r->power);
    unsigned lane = g.lane, work = 120+2*lane, base = 3-lane;
    int spill = r->power >= 7;
    const uint64_t relaxed = spill ? ~UINT64_C(0) : ~(UINT64_C(1)<<55);
    for (unsigned j = 0; j < 2; ++j) {
        uint64_t mask = j ? ~UINT64_C(0) : relaxed;
        *q++ = dot_xyz(work,(Reg){SA,54+3*j},0)&mask;
        *q++ = clamp_x(j ? r->incidence : r->key,work/2)&mask;
    }
    *q++ = UINT64_C(0x008008a0f014330c) | f32_dst(work);
    uint64_t blend = ((uint64_t)base<<28) | (lane<<12);
    *q++ = UINT64_C(0x18b1898000100043) | blend | (r->f0/2<<22);
    *q++ = UINT64_C(0x18b1888000080043) | blend | ((r->f0/2+1)<<22);
    *q++ = f32_mul(work,0,r->rough)&relaxed;
    *q++ = (UINT64_C(0x18e18880c001804b) | (lane<<28) | (r->scale/2<<22))&relaxed;
    uint64_t view = UINT64_C(0x08a418a43004100f) | (r->view/2<<22) | (r->nv/2<<6);
    if (r->view_first) *q++ = view;
    *q++ = (UINT64_C(0x088018803000100f) | f32_dst(work) | (r->rough/2<<6))&relaxed;
    unsigned angle = spill ? 0 : lane;
    *q++ = (UINT64_C(0x20851812c008009f) | (angle<<28) | (lane*0x4400u))&relaxed;
    *q++ = (UINT64_C(0x08801880b000000e) | (r->k/2<<22))&relaxed;
    if (r->power == 4 || r->power == 5) *q++ = view;
    *q++ = f32_mad(0,0,r->rough,(Reg){SA,21})&relaxed;
    unsigned h = 120+2*angle;
    *q++ = clamp_x(h,h/2);
    *q++ = f32_scale(h,angle,h);
    *q++ = f32_mad(g.denominator,h,0,(Reg){SA,31});
    *q++ = (UINT64_C(0x008028a4f010038f) | (g.visibility/2<<22))&relaxed;
    *q++ = f32_mad(g.view_mask,g.visibility,r->nv,(Reg){TEMP,r->k})&relaxed;
    if (r->power == 3) *q++ = view;
    q = short_complement(q,g.complement,r->f0);
    if (spill) *q++ = pack_xyz((Reg){TEMP,12},0);
    *q++ = dot_xyz(work,(Reg){SA,r->view_first ? 47u : 44u},0)&relaxed;
    *q++ = clamp_x(work,work/2)&relaxed;
    *q++ = f32_scale(work,lane,work)&relaxed;
    *q++ = f32_mad(work,work,0,(Reg){SA,31})&relaxed;
    *q++ = (f32_scale(0,lane,work)&relaxed) | (UINT64_C(2)<<32);
    *q++ = f32_mad(work,g.visibility,r->key,(Reg){TEMP,r->k})&relaxed;
    *q++ = (f32_scale(work,lane,0)&relaxed) | (UINT64_C(2)<<30);
    *q++ = f32_mad(work,work,g.view_mask,(Reg){SA,28})&relaxed;
    *q++ = (UINT64_C(0x20857010c00500a2) | ((uint64_t)spill<<33) |
            (lane<<28) | (lane<<10))&relaxed;
    if (spill) {
        *q++ = f32_scale(120,lane,r->scale);
        *q++ = f32_scale(r->specular,0,r->key);
    } else {
        *q++ = UINT64_C(0x2040200a00150080) | (lane<<28) | (lane<<10) | r->scale;
        *q++ = f32_scale(r->specular,lane,r->key);
    }
    return q;
}

/* The early key blend leaves i1 holding the reflected key color and
 * i0 holding F0. Store both before evaluating the quadratic term. */
static uint64_t *short_quadratic(uint64_t *q, const ShortRegs *r) {
    *q++ = UINT64_C(0x38800d2003000f00) | (r->f0/2<<18);
    *q++ = UINT64_C(0x38800d1001000f00) | ((r->f0/2+1)<<18);
    *q++ = pack_xyz((Reg){SA,54},0);
    *q++ = UINT64_C(0x18e189801011813c) | (r->key_rgb/2<<22);
    *q++ = UINT64_C(0x08802880000d0f3d) | ((r->key_rgb/2+1)<<22);
    *q++ = UINT64_C(0x088418a03f6490cf);
    *q++ = UINT64_C(0x18e18b801f418100) | r->base_xy/2;
    *q++ = f32_mad(120,120,r->key,(Reg){SA,19}) | UINT64_C(0x0020030000000000);
    *q++ = UINT64_C(0x18e189800011813d) | (r->diffuse/2<<22);
    *q++ = UINT64_C(0x08802880000d0f7c) | ((r->diffuse/2+1)<<22);
    *q++ = UINT64_C(0x08a418a43f04100f) | (r->nv/2<<6);
    *q++ = f32_scale(120,0,120);
    *q++ = UINT64_C(0x008091800003cf80) | (r->environment/2<<22) | r->f0/2;
    *q++ = UINT64_C(0x008000800023cf80) | ((r->environment/2+1)<<22) | (r->f0/2+1);
    return q;
}

static uint64_t *short_accumulate(uint64_t *q, const ShortRegs *r, unsigned lights) {
    if (lights == 1 && r->power == 2) return short_quadratic(q,r);
    unsigned lane = lights == 1 ? (r->power == 8 ? 1 : 2) : 0, dst = 120+2*lane;
    if (lights > 1) {
        unsigned weight = lights == 3 ? gloss_registers(r->power).lane : 1;
        int pa_dot = lights == 3 && r->power >= 7;
        *q++ = clamp_x(120,0) | (pa_dot ? UINT64_C(0x420000000) : 0);
        *q++ = UINT64_C(0x08c00b84cf288640) | (weight<<22) | r->key/2;
        *q++ = (light_color(0,lights == 2 ? 57 : 66)&~UINT64_C(0x20403000)) | (weight<<12);
        if (lights == 3) {
            *q++ = broadcast(weight,TEMP,r->incidence,1);
            *q++ = UINT64_C(0x18b18b80cf01011e) | (weight<<28);
        }
        int base_in_temp = lights == 2 && r->base_xy;
        if (base_in_temp) *q++ = UINT64_C(0x18a18b84cf1d0049);
        *q++ = UINT64_C(0x088418a03f2490cf) | (weight<<22);
        *q++ = base_in_temp ? UINT64_C(0x18e18b801f418100) | r->base_xy/2 :
               weight == 1 ? UINT64_C(0x20814100cfad9389) : UINT64_C(0x20814100cfad6389);
        if ((lights == 3 && r->power <= 4) || (lights == 2 && r->power == 3))
            *q++ = UINT64_C(0x2084351020160780) | (r->diffuse<<20) | r->f0/2;
        else *q++ = (base_in_temp ? UINT64_C(0x18e189800011813d) : UINT64_C(0x18e181800011813d)) | (r->diffuse/2<<22);
        *q++ = UINT64_C(0x08802880000d0f7c) | ((r->diffuse/2+1)<<22);
    }
    if (r->power == 2) {
        *q++ = UINT64_C(0x08a418a43f04100f) | (r->nv/2<<6);
        if (lights == 3) {
            /* Pair the square with the fill color product. */
            *q++ = UINT64_C(0x20843c10c008209e) | (r->fill_rgb<<20);
        } else *q++ = UINT64_C(0x20c420000fb60080) | r->f0/2;
    } else *q++ = f32_mul(dst,r->view,r->view);
    for (unsigned j = 2; j < r->power; ++j) *q++ = f32_scale(dst,lane,r->view);
    unsigned env = r->environment/2;
    if (lights == 1) {
        /* The longest chain switches F0 from i1 to i0. Keep the
         * complement and power in the two remaining internal lanes. */
        unsigned f0 = lane-1, inverse = lane == 1 ? 2 : 0;
        uint64_t inputs = (inverse<<28) | (f0<<12) | (60+lane);
        *q++ = UINT64_C(0x18b1898000110000) | inputs | (env<<22);
        *q++ = UINT64_C(0x18b1888000088000) | inputs | ((env+1)<<22);
        *q++ = UINT64_C(0x088418a03f2490cf) | (lane<<22);
        *q++ = UINT64_C(0x18e1898000018100) | (lane<<28) | r->base_xy/2;
        *q++ = UINT64_C(0x18e1888200018500) | (lane<<28) | r->base_z/2;
        *q++ = pack_xyz((Reg){SA,54},lane);
        *q++ = f32_mad(dst,dst,r->key,(Reg){SA,17}) | UINT64_C(0x0020030000000000);
        *q++ = UINT64_C(0x18e1898000118100) | (lane<<28) | (r->diffuse/2<<22);
        *q++ = UINT64_C(0x18e1888080098500) | (lane<<28) | ((r->diffuse/2+1)<<22);
        unsigned key_lane = lane == 1;
        /* Key Fresnel || save F0.xy */
        *q++ = (r->view_first ? UINT64_C(0x20800110c0140399) : UINT64_C(0x20810110c0140397)) |
               (key_lane<<28) | (r->f0<<20) | (f0*0x4400u) | (inverse<<12);
        *q++ = UINT64_C(0x38800d1001000f00) | ((r->f0/2+1)<<18) | (f0<<6);
        *q++ = UINT64_C(0x18e18180c011811b) | (key_lane<<28) | (r->key_rgb/2<<22);
        *q++ = UINT64_C(0x18e18080c009851c) | (key_lane<<28) | ((r->key_rgb/2+1)<<22);
        return q;
    }
    if (lights == 2) {
        if (r->base_xy) {
            if (r->power != 2) *q++ = pack_xyz((Reg){TEMP,r->f0},1);
            *q++ = UINT64_C(0x18b189802011103c) | (env<<22);
            *q++ = UINT64_C(0x18b188802008903c) | ((env+1)<<22);
            *q++ = UINT64_C(0x18b18b80ef111000) | (r->view_first ? 25u : 87u);
        } else {
            *q++ = pack_xyz((Reg){TEMP,r->power == 3 ? 8u : 16u},1);
            if (r->power != 3) *q++ = pack_xyz((Reg){TEMP,r->f0},2);
            *q++ = UINT64_C(0x18b189801011203c) | (env<<22);
            *q++ = UINT64_C(0x18b188801008a03c) | ((env+1)<<22);
            *q++ = UINT64_C(0x18b18b80df112000) | (r->view_first ? 25u : 87u);
        }
    } else {
        GlossRegs g = gloss_registers(r->power);
        if (r->power > 4) *q++ = pack_xyz((Reg){TEMP,r->f0},2);
        *q++ = UINT64_C(0x18b1898000012100) | (env<<22) | g.complement/2;
        *q++ = UINT64_C(0x18b188800000a000) | ((env+1)<<22) | (g.complement/2+1);
        if (r->power != 2) *q++ = UINT64_C(0x18e18980e011811e) | (r->fill_rgb/2<<22);
        *q++ = UINT64_C(0x18e18880e009851f) | ((r->fill_rgb/2+1)<<22);
        *q++ = f32_mul(120,g.view_mask,g.denominator);
        *q++ = f32_scale(LIGHT_I1,0,g.denominator);
        *q++ = f32_mad(120,g.visibility,r->incidence,(Reg){TEMP,r->k});
        *q++ = f32_mad(120,LIGHT_I1,120,(Reg){SA,28});
        *q++ = UINT64_C(0x208470001f950080) | g.complement/2;
        *q++ = f32_scale(LIGHT_I1,1,r->incidence);
        *q++ = f32_scale(2,1,r->scale);
        *q++ = UINT64_C(0x18b18b80cf112000) | (r->view_first ? 25u : 87u);
    }
    *q++ = UINT64_C(0x18e18180c0118159) | (r->key_rgb/2<<22);
    *q++ = UINT64_C(0x08c02088c00886bc) | ((r->key_rgb/2+1)<<22);
    return q;
}

/* The key, base and view can share scratch pairs only after their
 * last uses. Group plans by the lifetime of the power chain. */
static ShortRegs short_registers(unsigned lights, unsigned power) {
    static const ShortRegs plans[] = {
        /* UV rough enc F0 view env diff keyRGB temps power NV cube key
         * baseXY baseZ viewFirst incidence scale k specular fillRGB */
        {38,36,28,24,8,32,20,16,40,0,12,14,18,10,16,0,0,0,0,0,0},
        {32,34,28,36,10,20,24,16,39,0,12,14,8,0,0,0,0,0,0,0,0},
        {46,26,16,34,6,28,40,4,48,0,2,0,4,0,0,0,38,32,20,44,22}
    };

    ShortRegs plan = plans[lights-1];
    plan.power = power;
    if (lights == 1 && power == 2) {
        plan = (ShortRegs){36,38,32,28,0,16,20,24,39,2,16,12,14,8,10,0,0,0,0,0,0};
    } else if (lights == 2 && power == 2) {
        plan = (ShortRegs){28,38,30,34,0,20,24,16,39,2,10,12,8,14,16,0,0,0,0,0,0};
    } else if (lights == 2 && power == 3) {
        plan = (ShortRegs){28,30,24,32,18,16,20,4,35,3,4,16,6,0,0,0,0,0,0,0,0};
    } else if (lights == 2 && power == 8) {
        plan = (ShortRegs){34,32,28,36,10,20,24,16,39,8,18,12,8,14,16,1,0,0,0,0,0};
    } else if (lights == 3 && power == 2) {
        plan = (ShortRegs){46,34,16,42,0,30,36,4,48,2,14,0,2,0,0,0,24,22,20,40,26};
    } else if (lights == 3 && power == 3) {
        plan = (ShortRegs){46,28,16,40,2,30,36,4,48,3,2,0,4,0,0,0,34,22,20,44,24};
    } else if (lights == 3 && power == 7) {
        plan = (ShortRegs){44,28,16,34,6,30,46,4,51,7,2,0,4,0,0,1,42,40,38,50,24};
    } else if (lights == 3 && power == 8) {
        plan = (ShortRegs){44,28,16,34,6,24,46,4,51,8,2,0,4,0,0,1,42,40,38,50,20};
    } else if (lights == 3 && power == 4) {
        plan.incidence = 34;
        plan.f0 = 36;
    } else if (lights == 3 && power == 6) {
        plan = (ShortRegs){44,24,16,32,6,26,40,4,47,6,2,0,4,0,0,1,38,36,30,46,20};
    } else if (power >= 6) {
        plan.view_first = 1;
        plan.nv = 14;
        plan.cube = 12;
    } else if (power == 4 && lights == 2) {
        plan.f0 = 34;
        plan.rough = 38;
    } else if (power == 3) {
        plan.view = 4;
        plan.key = 16;
        plan.base_xy = 8;
        plan.base_z = 10;
    }
    return plan;
}

static int schedule_short_lights(Image *im, const ScalarOp *tail, unsigned lights, unsigned power) {
    const ShortRegs plan = short_registers(lights,power);
    const ShortRegs *r = &plan;
    unsigned full = short_setup(im,tail,lights,power);
    if (!full) return 0;
    uint64_t *q = im->code+1;
    *q++ = UINT64_C(0x48a9c691d0038880);
    uint64_t *skip = q++;
    *q++ = UINT64_C(0xe001c404e0800080);
    *q++ = UINT64_C(0x08244184b0041006);
    *q++ = UINT64_C(0xe001c400e0000080);
    *q++ = UINT64_C(0xf920080000000000);
    q = short_material(q,r,lights);
    q = lights == 3 ? short_gloss_key(q,r) : short_key(q,r,lights);
    q = short_accumulate(q,r,lights);
    q = short_environment(q,r,full,lights);
    im->count = (unsigned)(q-im->code);
    *skip = UINT64_C(0xf900004000000000) | (im->count-11);
    im->temps = r->temps;
    im->exact_temps = 1;
    return 1;
}
