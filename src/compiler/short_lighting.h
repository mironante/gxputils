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

static unsigned surface_lights(const Image *im, const ScalarOp *ops, unsigned tail) {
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
    for (unsigned j = 0; j < 4; ++j) power = trace_op(&t,'*',power,x,0);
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
static void schedule_final_gloss(Image *im) {
    uint64_t *w = im->code;
    if (!im->staged_xy || im->count != 173 || im->predicate_count != 18 ||
        w[2] != (UINT64_C(0xf900004000000000) | (im->count-11)) ||
        w[7] != UINT64_C(0x08244184b3041005) || w[18] != UINT64_C(0x2000390002c6939b) ||
        w[120] != UINT64_C(0x18618180c0098137) || w[122] != UINT64_C(0x00208180f0002384) ||
        w[124] != UINT64_C(0x00208180f0002383) || w[129] != UINT64_C(0x18a18b940f5d0116) ||
        w[130] != UINT64_C(0x18b18b801f11000b) || w[131] != UINT64_C(0x18e18b800f11813c) ||
        w[142] != UINT64_C(0x18a18b84cf9d0040) || w[155] != broadcast(1,TEMP,22,7) ||
        w[159] != pack_xyz((Reg){TEMP,8},2)) return;
    const LightRegs regs = {{32,36},6,4,28,8,4,14,12,38,34,40,46,42,48,20,24};
    Lighting l = {0};
    l.regs = &regs;
    l.fills = 3;
    l.power = 5;
    l.color[2] = 63;
    l.color[3] = 66;
    l.ambient = 82;
    l.one = (Reg){SA,31};
    l.epsilon = (Reg){SA,30};
    l.k = (Reg){TEMP,regs.k};
    const uint64_t relaxed = ~(UINT64_C(1)<<55);
    const uint64_t unprotected = ~(UINT64_C(1)<<43);
    enum { first = 7, tone = 120, old_tone = 142, removed = old_tone-tone };
    uint64_t code[tone], *q = code+first;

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
    *q++ = light_mul(LIGHT_I1,19,19)&relaxed;
    *q++ = light_scale(0,1,19)&relaxed;
    *q++ = dot_xyz(LIGHT_I1,(Reg){SA,41},0)&relaxed;
    *q++ = clamp_x(2,61)&relaxed;
    for (unsigned j = 0; j < 2; ++j)
        *q++ = UINT64_C(0x18018800c03e4200) | light_dst(regs.projection+j) | (19+3*j);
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
    *q++ = light_mul(LIGHT_I2,0,19)&relaxed;
    *q++ = UINT64_C(0x18618880e0018040) | light_dst(regs.scale) | 25u/2;
    *q++ = UINT64_C(0x008028a0ff84330b);
    *q++ = UINT64_C(0x18b1898010102043) | (regs.reflectance/2<<22);
    *q++ = UINT64_C(0x18b1888010082043) | ((regs.reflectance/2+1)<<22);
    *q++ = UINT64_C(0x080418803fa4924f);
    *q++ = UINT64_C(0x20051812e0088880) | 69u/2;
    *q++ = UINT64_C(0x08001880b0000000) | light_dst(regs.k) | 29u/2;
    *q++ = light_mad(regs.offset,0,19,(Reg){SA,21})&relaxed;
    *q++ = clamp_x(LIGHT_I2,62);
    *q++ = UINT64_C(0x20841810e0088880) | (regs.squares<<21) | 72u/2;
    *q++ = clamp_x(LIGHT_I2,62);
    *q++ = light_scale(regs.squares+1,2,LIGHT_I2);
    *q++ = UINT64_C(0x0028a4f010038f) | light_dst(regs.visibility);
    *q++ = light_mad(0,regs.visibility,2,l.k)&relaxed;
    *q++ = UINT64_C(0x08a418a43004104f) | (regs.view/2<<22);
    *q++ = UINT64_C(0x08a519a410041001) | (regs.complement/2<<22) | (regs.reflectance/2<<6);
    *q++ = UINT64_C(0x08c118a810041001) | ((regs.complement/2+1)<<22) | ((regs.reflectance/2+1)<<6);

    /* Keep i1 live across the key distribution and visibility terms. */
    *q++ = dot_xyz(LIGHT_I2,(Reg){SA,47},0)&relaxed;
    *q++ = clamp_x(LIGHT_I2,62)&relaxed;
    *q++ = light_scale(LIGHT_I2,2,LIGHT_I2)&relaxed;
    *q++ = light_mad(LIGHT_I2,LIGHT_I2,regs.offset,l.one)&relaxed;
    *q++ = (light_scale(0,2,LIGHT_I2)&relaxed) | (UINT64_C(2)<<32);
    *q++ = light_mad(LIGHT_I2,regs.visibility,regs.key,l.k)&relaxed;
    *q++ = (light_scale(LIGHT_I2,2,0)&relaxed) | (UINT64_C(2)<<30);
    *q++ = light_mad(LIGHT_I2,LIGHT_I2,0,l.epsilon)&relaxed;
    *q++ = light_rcp_dot(2,78)&relaxed;
    *q++ = UINT64_C(0x2040200a20150880) | regs.scale; /* scale || save normal Z */
    *q++ = light_scale(regs.specular,2,regs.key);
    *q++ = clamp_x(120,1);
    *q++ = UINT64_C(0x08c00b84cfa88000) | (57u/2<<6) | regs.key/2;
    *q++ = UINT64_C(0x18b18b80cf012140) | 75u/2;
    for (unsigned j = 0; j < 2; ++j) {
        *q++ = broadcast(2,TEMP,regs.direction[j],1);
        *q++ = light_color(0,l.color[2+j]) & ~UINT64_C(0x00401000);
    }
    *q++ = UINT64_C(0x088418a03fa490cf);
    *q++ = UINT64_C(0x20814100cfad6380) | 19u/2; /* diffuse bias || scale base */
    *q++ = UINT64_C(0x18e181800011813d) | (regs.diffuse/2<<22);
    *q++ = UINT64_C(0x08802880000d0f7c) | ((regs.diffuse/2+1)<<22);

    *q++ = light_mul(120,regs.view,regs.view);
    for (unsigned j = 2; j < l.power; ++j) *q++ = light_scale(120,0,regs.view);
    *q++ = pack_xyz((Reg){TEMP,regs.complement},1);
    *q++ = pack_xyz((Reg){TEMP,regs.reflectance},2);
    *q++ = UINT64_C(0x18b189801011203c) | (regs.environment/2<<22);
    *q++ = UINT64_C(0x18b188801008a03c) | ((regs.environment/2+1)<<22);
    *q++ = light_mad(6,regs.visibility,regs.direction[1],l.k);
    *q++ = light_mad(2,regs.visibility,regs.direction[0],l.k);
    *q++ = UINT64_C(0x18b18b80df112000) | 50u/2;
    *q++ = UINT64_C(0x18e18180c0118140) | (regs.key_rgb/2<<22) | 57u/2;
    *q++ = UINT64_C(0x08c02088c008803c) | ((regs.key_rgb/2+1)<<22) | (59u/2<<6);
    if (q != code+tone-32) return;
    schedule_reflections(q,w+120,&l);

    /* Only the skip edge spans this block. Keep the verified tone map,
     * diagnostic selects and both return arms, updating the two moves. */
    im->literals[21-6] = im->literals[27-6] = 0xbf800000u;
    w[155] = broadcast(1,TEMP,19,7);
    w[159] = pack_xyz((Reg){TEMP,regs.reflectance},2);
    memmove(w+tone,w+old_tone,(im->count-old_tone)*sizeof *w);
    memcpy(w+first,code+first,(tone-first)*sizeof *w);
    w[2] -= removed;
    im->count -= removed;
    im->temps = regs.specular+1;
    im->exact_temps = 1;
}

/* One or two load batches fit behind the staged selector. The complete
 * direction is only needed by the two short returns. Fetch it into the
 * expired selector after the comparisons, then finish on the Z gather. */
static unsigned short_setup(Image *im, const ScalarOp *tail, unsigned lights) {
    const SurfaceRows *r = surface_rows+lights-1;
    unsigned src[14] = {32,36,r->project,r->project+(lights < 3 ? 3 : 6),r->half_row,r->view,
                        lights == 1 ? r->key : r->key_color,lights == 1 ? r->key_color : r->key};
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
                         i == 0 || i == 4 || src[i] == r->key ? 4 : 3;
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
    if (lights == 1) {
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
        im->loads[i].width = i < 2 || i == 4 ? 4 : 3;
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
    *sec++ = UINT64_C(0x40840d8ea003142a) | ((full+26)<<21);
    im->predicate_count = (unsigned)(sec-im->predicates);
    im->end_on_projection = 1;
    return full;
}

typedef struct {
    unsigned projection, rough, encoded, f0, view, environment, diffuse, key_rgb, temps;
} ShortRegs;

/* The environment taps share their projection and a single wait. The
 * first predicate mask is fetched alongside the blue reciprocal. */
static uint64_t *short_environment(uint64_t *q, const ShortRegs *r, unsigned full, unsigned lights) {
    *q++ = (lights == 3 ? UINT64_C(0x08004182b0000000) : UINT64_C(0x08004182300000c0)) |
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
    *q++ = UINT64_C(0x18b18b80cf111040) | (lights == 1 ? 9u : 8u);
    *q++ = pack_xyz((Reg){TEMP,r->diffuse},1);
    *q++ = UINT64_C(0x18b18b80df110047);
    if (lights == 3) {
        *q++ = broadcast(1,TEMP,2,1);
        *q++ = UINT64_C(0x18b18b801f01010b);
    }
    *q++ = pack_xyz((Reg){TEMP,r->key_rgb},1);
    *q++ = UINT64_C(0x18b18b801f110000) | (lights == 3 ? 22u : 1u);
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

/* With no glossy fill, spill the normal across the paint tap. Its Z
 * lane remains in r6 until the projection consumes it. */
static uint64_t *short_material(uint64_t *q, const ShortRegs *r, unsigned lights) {
    const uint64_t relaxed = ~(UINT64_C(1)<<55);
    unsigned fill = lights == 3;
    if (fill) {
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
        *q++ = UINT64_C(0x00220b807f43c10e);
        *q++ = UINT64_C(0x2004550021c804fc); /* save XY || sum squares */
        *q++ = UINT64_C(0x38800d10013c0f00);
        *q++ = UINT64_C(0x000008a0ff13e34b);
        *q++ = UINT64_C(0x18618b800f01813d);
    }
    /* The glossy fill needs the paint sample before the XY dots.
     * Without it, project first to free the internal normal register. */
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (pass == fill) {
            for (unsigned j = 0; j < 2; ++j)
                *q++ = UINT64_C(0x18018800c03e4000) | light_dst(r->projection+j) |
                       (j ? 0x454u : 0x213u);
            if (!fill) {
                *q++ = UINT64_C(0x3880052003080f00);
                *q++ = UINT64_C(0x38000510010c0f00);
            }
        } else {
            *q++ = UINT64_C(0x08244186b0041005);
            *q++ = UINT64_C(0xe001c405e1000080);
            *q++ = UINT64_C(0xf920080100000000);
            if (fill) {
                *q++ = pack_xyz((Reg){TEMP,0},0)&relaxed;
                *q++ = dot_xyz(LIGHT_I1,(Reg){TEMP,120},0)&relaxed;
                *q++ = UINT64_C(0x000008a0ff43d34b);
                *q++ = UINT64_C(0x18618b801f01813c);
            }
        }
    }
    *q++ = UINT64_C(0x000020a0f0145492) | light_dst(fill ? LIGHT_I1 : 120) |
           (UINT64_C(1)<<(fill ? 43 : 55));
    *q++ = UINT64_C(0x18218804001c0045) | light_dst(r->rough) |
           (fill ? 0x1000u : UINT64_C(1)<<55);
    if (!fill) *q++ = pack_xyz((Reg){TEMP,4},0);
    uint64_t mask = fill ? relaxed : ~UINT64_C(0);
    *q++ = dot_xyz(LIGHT_I1,(Reg){SA,48},0)&mask;
    *q++ = clamp_x(fill ? 2 : 12,61)&mask;
    *q++ = light_mul(LIGHT_I1,r->rough,r->rough)&mask;
    *q++ = light_scale(fill ? 0 : 14,1,r->rough)&mask;
    *q++ = pack_xyz((Reg){TEMP,8},2);
    *q++ = UINT64_C(0x18e18b80ef918110);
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
    unsigned key = solo ? 18 : 8, lane = solo ? 2 : 1, tmp = 120+2*lane;
    *q++ = solo ? UINT64_C(0x20851110c0b40899) : dot_xyz(120,(Reg){SA,54},0);
    *q++ = clamp_x(key,60);
    *q++ = UINT64_C(0x008028a0ff04334c);
    if (solo) {
        *q++ = UINT64_C(0x18b18b802f500043);
        *q++ = UINT64_C(0x38800d1001200f80);
    } else {
        *q++ = UINT64_C(0x18b1898024900043);
        *q++ = UINT64_C(0x18b1888024c80043);
    }
    *q++ = UINT64_C(0x08a418a43004118f) | (r->view/2<<22);
    *q++ = UINT64_C(0x088018803f00100f) | (r->rough/2<<6);
    *q++ = solo ? UINT64_C(0x20c420000fd60082) : UINT64_C(0x20c420001f960082);
    *q++ = UINT64_C(0x18e18880c041804e) | ((unsigned)!solo<<28);
    *q++ = UINT64_C(0x008028a0f010038f) | ((solo ? 60u : 61u)<<12);
    if (solo) *q++ = UINT64_C(0x18a38b944f1d1041);
    else q = short_complement(q,16,r->f0);
    *q++ = dot_xyz(tmp,(Reg){SA,44},solo ? 2 : 0);
    *q++ = clamp_x(tmp,tmp/2);
    uint64_t square = light_scale(0,lane,tmp) | (UINT64_C(2)<<32);
    *q++ = square;
    *q++ = light_mad(tmp,14,r->rough,(Reg){SA,24});
    *q++ = light_mad(tmp,0,tmp,(Reg){SA,31}) | (UINT64_C(1)<<34);
    *q++ = square;
    *q++ = light_mad(tmp,0,key,(Reg){TEMP,2});
    *q++ = light_scale(0,lane,0) | (UINT64_C(2)<<32) | (UINT64_C(2)<<30);
    *q++ = light_mad(tmp,0,12,(Reg){TEMP,2});
    *q++ = light_mad(tmp,0,tmp,(Reg){SA,23}) | (UINT64_C(1)<<34);
    *q++ = solo ? UINT64_C(0x3080080200003f02) : UINT64_C(0x20847010d005049e);
    *q++ = light_mul(0,14,r->rough) | (UINT64_C(2)<<32);
    unsigned acc = solo ? LIGHT_I2 : 120;
    *q++ = UINT64_C(0x08840880c0248280) | light_dst(acc) | key/2;
    *q++ = light_scale(acc,solo ? 2 : 0,0) | (UINT64_C(2)<<30);
    *q++ = solo ? UINT64_C(0x18e18880a0418040) : light_scale(2,1,120);
    return q;
}

/* The additional glossy fill shares the masking coefficient, numerator
 * and view term. Pair its half-angle dot with the roughness square. */
static uint64_t *short_gloss_key(uint64_t *q, const ShortRegs *r) {
    const uint64_t relaxed = ~(UINT64_C(1)<<55);
    for (unsigned j = 0; j < 2; ++j) {
        uint64_t mask = j ? ~UINT64_C(0) : relaxed;
        *q++ = dot_xyz(LIGHT_I1,(Reg){SA,54+3*j},0)&mask;
        *q++ = clamp_x(j ? 38 : 4,61)&mask;
    }
    *q++ = UINT64_C(0x008008a0ff54330c);
    *q++ = UINT64_C(0x18b1898024501043);
    *q++ = UINT64_C(0x18b1888024881043);
    *q++ = light_mul(LIGHT_I1,0,r->rough)&relaxed;
    *q++ = UINT64_C(0x18618880d401804b);
    *q++ = UINT64_C(0x080018803f40134f);
    *q++ = UINT64_C(0x20051812d008449f);
    *q++ = UINT64_C(0x08001880b280000e);
    *q++ = UINT64_C(0x08a418a430c4104f);
    *q++ = light_mad(0,0,r->rough,(Reg){SA,21})&relaxed;
    *q++ = clamp_x(LIGHT_I1,61);
    *q++ = light_scale(LIGHT_I1,1,LIGHT_I1);
    *q++ = light_mad(14,LIGHT_I1,0,(Reg){SA,31});
    *q++ = UINT64_C(0x000028a4f190038f);
    *q++ = light_mad(2,12,2,(Reg){TEMP,20})&relaxed;
    q = short_complement(q,8,r->f0);
    *q++ = dot_xyz(LIGHT_I1,(Reg){SA,44},0)&relaxed;
    *q++ = clamp_x(LIGHT_I1,61)&relaxed;
    *q++ = light_scale(LIGHT_I1,1,LIGHT_I1)&relaxed;
    *q++ = light_mad(LIGHT_I1,LIGHT_I1,0,(Reg){SA,31})&relaxed;
    *q++ = (light_scale(0,1,LIGHT_I1)&relaxed) | (UINT64_C(2)<<32);
    *q++ = light_mad(LIGHT_I1,12,4,(Reg){TEMP,20})&relaxed;
    *q++ = (light_scale(LIGHT_I1,1,0)&relaxed) | (UINT64_C(2)<<30);
    *q++ = light_mad(LIGHT_I1,LIGHT_I1,2,(Reg){SA,28})&relaxed;
    *q++ = UINT64_C(0x20057010d00504a2);
    *q++ = UINT64_C(0x2040200a101504a0);
    *q++ = light_scale(44,1,4);
    return q;
}

static uint64_t *short_accumulate(uint64_t *q, const ShortRegs *r, unsigned lights) {
    unsigned lane = lights == 1 ? 2 : 0, dst = 120+2*lane;
    if (lights > 1) {
        *q++ = clamp_x(120,0);
        *q++ = UINT64_C(0x08c00b84cf688640) | (lights == 2 ? 4u : 2u);
        *q++ = light_color(0,lights == 2 ? 57 : 66)&~UINT64_C(0x20400000);
        if (lights == 3) {
            *q++ = broadcast(1,TEMP,38,1);
            *q++ = UINT64_C(0x18b18b80df01011e);
        }
        *q++ = UINT64_C(0x088418a03f6490cf);
        *q++ = UINT64_C(0x20814100cfad9389);
        *q++ = UINT64_C(0x18e181800011813d) | (r->diffuse/2<<22);
        *q++ = UINT64_C(0x08802880000d0f7c) | ((r->diffuse/2+1)<<22);
    }
    *q++ = light_mul(dst,r->view,r->view);
    for (unsigned j = 0; j < 3; ++j) *q++ = light_scale(dst,lane,r->view);
    unsigned env = r->environment/2;
    if (lights == 1) {
        *q++ = UINT64_C(0x18b189800011103e) | (env<<22);
        *q++ = UINT64_C(0x18b188800008903e) | ((env+1)<<22);
        *q++ = UINT64_C(0x088418a03fa490cf);
        *q++ = UINT64_C(0x18e1898020018105);
        *q++ = UINT64_C(0x18e1888220018508);
        *q++ = pack_xyz((Reg){SA,54},2);
        *q++ = light_mad(LIGHT_I2,LIGHT_I2,18,(Reg){SA,17}) | UINT64_C(0x0020030000000000);
        *q++ = UINT64_C(0x18e1898022918100);
        *q++ = UINT64_C(0x18e18880a2c98500);
        *q++ = UINT64_C(0x20810110c1944797); /* key Fresnel || save F0 */
        *q++ = UINT64_C(0x38800d1001340f40);
        *q++ = UINT64_C(0x18e18180c211811b);
        *q++ = UINT64_C(0x18e18080c249851c);
        return q;
    }
    if (lights == 2) {
        *q++ = pack_xyz((Reg){TEMP,16},1);
        *q++ = pack_xyz((Reg){TEMP,r->f0},2);
        *q++ = UINT64_C(0x18b189801011203c) | (env<<22);
        *q++ = UINT64_C(0x18b188801008a03c) | ((env+1)<<22);
        *q++ = UINT64_C(0x18b18b80df112057);
    } else {
        *q++ = pack_xyz((Reg){TEMP,r->f0},2);
        *q++ = UINT64_C(0x18b1898000012104) | (env<<22);
        *q++ = UINT64_C(0x18b188800000a005) | ((env+1)<<22);
        *q++ = UINT64_C(0x18e18980e2d1811e);
        *q++ = UINT64_C(0x18e18880e309851f);
        *q++ = light_mul(120,2,14);
        *q++ = light_scale(LIGHT_I1,0,14);
        *q++ = light_mad(120,12,38,(Reg){TEMP,20});
        *q++ = light_mad(120,LIGHT_I1,120,(Reg){SA,28});
        *q++ = UINT64_C(0x208470001f950084);
        *q++ = light_scale(LIGHT_I1,1,38);
        *q++ = light_scale(2,1,32);
        *q++ = UINT64_C(0x18b18b80cf112057);
    }
    *q++ = UINT64_C(0x18e18180c0118159) | (r->key_rgb/2<<22);
    *q++ = UINT64_C(0x08c02088c00886bc) | ((r->key_rgb/2+1)<<22);
    return q;
}

static int schedule_short_lights(Image *im, const ScalarOp *tail, unsigned lights) {
    static const ShortRegs plans[] = {
        /* UV rough enc F0 view env diff key temps */
        {38,36,28,24,8,32,20,16,40},
        {32,34,28,36,10,20,24,16,39},
        {46,26,16,34,6,28,40,4,48}
    };
    const ShortRegs *r = plans+lights-1;
    unsigned full = short_setup(im,tail,lights);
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
