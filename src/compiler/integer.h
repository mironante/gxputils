/* Internal scalar USSE emission, included once by compile.c. Integer
 * registers and literals always contain the original 32 bits. */
static Reg bits_op(Compiler *c, char op, Reg a, Reg b) {
    Reg d = alloc_word(c);
    unsigned major = op == '^' ? 11 : op == '<' ? 12 : op == '>' || op == 's' ? 13 : 10;
    instruction(c,((uint64_t)major << 59) | UINT64_C(0x00c0000000000000) |
                ((uint64_t)(op == '|' || op == 's') << 35) |
                ((uint64_t)a.bank << 30) | (b.bank << 28) |
                (d.word << 21) | (a.word << 7) | b.word);
    return d;
}

/* I32MAD2 stage one feeds back the low stage's destination. Arithmetic
 * is modulo 2^32, so the low product is independent of signedness. */
static Reg mad32(Compiler *c, Reg a, Reg b, Reg add) {
    Reg d = alloc_word(c);
    uint64_t base = UINT64_C(0xd0c0000000000000) |
        ((uint64_t)(a.bank & 1) << 47) | ((uint64_t)(a.bank >> 1) << 34) |
        ((uint64_t)b.bank << 30) | (d.word << 21) | (a.word << 14) | (b.word << 7);
    instruction(c,base | (add.bank << 28) | add.word);
    instruction(c,base | (UINT64_C(1) << 52) | d.word);
    return d;
}

static Reg subtract32(Compiler *c, Reg a, Reg b) {
    return mad32(c,raw(c,UINT32_MAX),b,a);
}

/* Integer comparison via the borrow out of a-b. Bias signed operands
 * before subtracting to keep comparisons exact across the sign boundary. */
static Reg less_bit(Compiler *c, Reg a, Reg b, int sign) {
    if (sign) {
        Reg bias = raw(c,0x80000000u);
        a = bits_op(c,'^',a,bias);
        b = bits_op(c,'^',b,bias);
    }
    Reg difference = subtract32(c,a,b);
    Reg generate = bits_op(c,'&',bits_op(c,'^',a,raw(c,UINT32_MAX)),b);
    Reg propagate = bits_op(c,'^',bits_op(c,'^',a,b),raw(c,UINT32_MAX));
    Reg borrow = bits_op(c,'|',generate,bits_op(c,'&',propagate,difference));
    return bits_op(c,'>',borrow,raw(c,31));
}

static Reg unpack_halfword(Compiler *c, Reg a, int high, int sign) {
    Reg d = alloc_word(c);
    instruction(c,UINT64_C(0x4081018420000000) | ((uint64_t)(sign ? 4 : 3) << 41) |
                ((uint64_t)a.bank << 30) | (d.word << 21) | (a.word << 7) | high);
    return d;
}

static void to_float(Compiler *c, Value *v) {
    if (!v->integral) return;
    Reg a = v->lane[0];
    const Image *im = c->image;
    unsigned base = im->uniforms+4*im->dependent;
    if (a.bank == SA && a.word >= base && a.word < base+im->literal_count) {
        /* Convert an integer literal now, as in 2*x. */
        uint32_t bits = im->literals[a.word-base];
        v->lane[0] = float_constant(c,v->integral == SIGNED_INT && bits > INT32_MAX ?
                                      -(float)(0u-bits) : (float)bits);
        v->integral = 0;
        return;
    }
    Reg lo = unpack_halfword(c,a,0,0);
    Reg hi = unpack_halfword(c,a,1,v->integral == SIGNED_INT);
    v->lane[0] = arithmetic(c,'+',lo,arithmetic(c,'*',hi,literal(c,65536)));
    v->integral = 0;
}

static Reg from_float(Compiler *c, Reg source) {
    /* Split the magnitude before packing, avoiding intermediate overflow
     * when the original number is larger than a 16-bit value. */
    Reg scaled = arithmetic(c,'a',source,literal(c,1.0f/65536));
    Reg fraction = arithmetic(c,'f',scaled,scaled);
    Reg high = arithmetic(c,'-',scaled,fraction);
    Reg low = arithmetic(c,'*',fraction,literal(c,65536));
    low = arithmetic(c,'-',low,arithmetic(c,'f',low,low));
    Reg result = alloc_word(c);
    for (unsigned i = 0; i < 2; ++i) {
        Reg a = i ? high : low;
        instruction(c,UINT64_C(0x40810cc020000000) | (UINT64_C(1) << (34+i)) |
                    (result.word << 21) | (a.word/2 << 8) | (a.word & 1));
    }
    unsigned skip = skip_unless_less(c,source,literal(c,0));
    move(c,result,subtract32(c,raw(c,0),result));
    patch(c,skip,c->image->count);
    return result;
}

static Reg signed_magnitude(Compiler *c, Reg a, Reg mask) {
    return subtract32(c,bits_op(c,'^',a,mask),mask);
}

/* Restoring division. Only the fixed loop counter uses float. Each
 * intermediate remainder is bounded by the dividend prefix seen so far. */
static Reg divide32(Compiler *c, Reg a, Reg b, int sign, int remainder) {
    Reg one = raw(c,1), zero = raw(c,0), top = raw(c,31);
    Reg mask = zero;
    if (sign) {
        mask = bits_op(c,'s',a,top);
        Reg other = bits_op(c,'s',b,top);
        a = signed_magnitude(c,a,mask);
        b = signed_magnitude(c,b,other);
        if (!remainder) mask = bits_op(c,'^',mask,other);
    }
    Reg rest = alloc_word(c), quotient = alloc_word(c), counter = alloc_word(c);
    move(c,rest,zero);
    move(c,quotient,a);
    move(c,counter,literal(c,32));
    unsigned header = c->image->count;
    unsigned done = skip_unless_less(c,literal(c,0),counter);
    Reg next = bits_op(c,'>',quotient,top);
    Reg shifted = bits_op(c,'<',rest,one);
    move(c,rest,bits_op(c,'|',shifted,next));
    move(c,quotient,bits_op(c,'<',quotient,one));
    Reg borrow = less_bit(c,rest,b,0);
    unsigned skip = skip_unless_less(c,unpack_halfword(c,borrow,0,0),literal(c,1));
    move(c,rest,subtract32(c,rest,b));
    move(c,quotient,bits_op(c,'|',quotient,one));
    patch(c,skip,c->image->count);
    move(c,counter,arithmetic(c,'-',counter,literal(c,1)));
    unsigned repeat = jump(c,0);
    patch(c,repeat,header);
    patch(c,done,c->image->count);
    Reg result = remainder ? rest : quotient;
    return sign ? signed_magnitude(c,result,mask) : result;
}

static Reg int_op(Compiler *c, char op, Reg a, Reg b, int type) {
    switch (op) {
    case '+': return mad32(c,raw(c,1),a,b);
    case '-': return subtract32(c,a,b);
    case '*': return mad32(c,a,b,raw(c,0));
    case '/': case '%': return divide32(c,a,b,type == SIGNED_INT,op == '%');
    case '>': if (type == SIGNED_INT) op = 's'; break;
    }
    return bits_op(c,op,a,b);
}
