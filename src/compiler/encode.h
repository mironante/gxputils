/* Named encoders for the vector instructions used by the schedulers. Field
 * positions follow docs/USSE.md. A pair is two consecutive 32-bit registers,
 * so SA6 is pair 3. Internal registers i0..i2 are pairs 60..62 of TEMP. */
enum { TEMP = 0, OUTPUT = 1, PA = 2, SA = 3 };
enum { CONSTANT = 5, IMMEDIATE = 6 }; /* Extend TEMP, OUTPUT, PA and SA. */
enum { LANES_XXXX = 0, LANES_YYYY = 1, LANES_XYZW = 4, LANES_ZWXY = 7, LANES_XYXY = 8, LANES_ZWZW = 11 };
enum { MASK_XY = 3, MASK_XYZW = 15, INTERNAL = 60 };

/* Selectors for the four free source lanes of VMUL and VADD. */
enum { SEL_X, SEL_Y, SEL_Z, SEL_W, SEL_0, SEL_1, SEL_2, SEL_HALF };
#define SELECT(x,y,z,w) ((unsigned)(x) | (unsigned)(y)<<3 | (unsigned)(z)<<6 | (unsigned)(w)<<9)
enum { SEL_XYZW = SELECT(SEL_X,SEL_Y,SEL_Z,SEL_W), SEL_XY = SELECT(SEL_X,SEL_Y,SEL_0,SEL_0) };

static const uint64_t PHASE = UINT64_C(0xfa44070000000000);
static const uint64_t EMIT_VERTEX = UINT64_C(0xfb275000a0200000);
static const uint64_t NOP_NOSCHED = UINT64_C(0xf800094000000000);
static const uint64_t PACK_RESULT = UINT64_C(0x40c40d7e00198002); /* r0..r3 to half PA0 */
static const uint64_t END_MOVE = UINT64_C(1) << 50;

typedef struct { unsigned bank, word; } Reg;

typedef struct {
    unsigned bank, pair, lanes;
    int negative;
} Source;

/* One of i0..i2. As a factor, a lane number replicates that lane. */
static Source internal(unsigned index, unsigned lanes) {
    return (Source){TEMP,INTERNAL+index,lanes,0};
}

static Source minus(Source value) {
    value.negative = !value.negative;
    return value;
}

static uint64_t first_bank(unsigned bank) {
    return ((uint64_t)(bank&3)<<30) | ((uint64_t)(bank>>2)<<49);
}

static uint64_t second_bank(unsigned bank) {
    return ((uint64_t)(bank&3)<<28) | ((uint64_t)(bank>>2)<<48);
}

/* VMUL or VADD F32. Only the first source has free lane selectors and a sign. */
static uint64_t encode_alu(char op, Source dst, unsigned mask, Source a, unsigned select, Source b) {
    return UINT64_C(0x0880000000000000) | (op == '+' ? 0x1000u : 0) |
           ((uint64_t)dst.bank<<32) | ((uint64_t)mask<<39) | (dst.pair<<22) |
           first_bank(a.bank) | (a.pair<<6) | ((uint64_t)(a.negative != 0)<<37) |
           ((select&127)<<15) | ((uint64_t)(select>>7&3)<<34) |
           ((uint64_t)(select>>9&1)<<50) | ((uint64_t)(select>>10&3)<<53) |
           second_bank(b.bank) | b.pair | ((uint64_t)b.lanes<<44);
}

/* The same fields write four half lanes to PA0. */
static uint64_t encode_half_alu(char op, Source a, unsigned select, Source b) {
    return encode_alu(op,(Source){PA,0,0,0},15,a,select,b)+(UINT64_C(1)<<59);
}

/* VMAD2 F32, a*b+c for one pair. The first source has only the PA and TEMP
 * banks. In the secondary stream, the PA code addresses SA. */
static uint64_t encode_mad(Source dst, Source a, Source b, Source c) {
    return UINT64_C(0x0080000000000000) | ((uint64_t)dst.bank<<32) |
           ((uint64_t)MASK_XY<<39) | (dst.pair<<22) |
           ((uint64_t)(a.bank == PA)<<34) | (a.pair<<12) |
           ((a.lanes&3)<<18) | ((uint64_t)(a.lanes>>2)<<53) | ((uint64_t)(a.negative != 0)<<50) |
           first_bank(b.bank) | (b.pair<<6) |
           ((b.lanes&3)<<20) | ((uint64_t)(b.lanes>>2)<<44) | ((uint64_t)(b.negative != 0)<<37) |
           second_bank(c.bank) | c.pair |
           ((uint64_t)c.lanes<<45) | ((uint64_t)(c.negative != 0)<<35);
}

/* VDP4 F32 mode 3: one output lane of dot(row, xyzw), where i0 or i1 holds the
 * row and Z and W are immediates. */
static uint64_t encode_row_dot(Reg dst, unsigned pair, unsigned select, unsigned index, int last) {
    return UINT64_C(0x1891800180100000) | ((uint64_t)(1u<<(dst.word&1))<<39) | (dst.word/2<<22) |
           (index<<28) | (select<<6) | pair | (last ? 0 : UINT64_C(1)<<43);
}

static uint64_t encode_half_mad(Source a, Source b, Source c) {
    return (encode_mad((Source){PA,0,0,0},a,b,c) & ~((uint64_t)MASK_XY<<39)) |
           UINT64_C(1)<<58 | UINT64_C(5)<<39;
}

static uint64_t encode_move(Source dst, unsigned mask, Source a, unsigned repeat) {
    return UINT64_C(0x3880050000000000) | ((uint64_t)dst.bank<<32) | (mask<<24) |
           (dst.pair<<18) | first_bank(a.bank) | (a.pair<<6) |
           ((uint64_t)a.lanes<<35) | ((uint64_t)repeat<<44);
}

/* SMLSI sets how source 1 moves in a repeated instruction: by a signed pair
 * step, or through four 2-bit pair offsets. Other operands advance by one. */
static uint64_t encode_step(unsigned source, int offsets) {
    return UINT64_C(0xfa10000001010001) | ((source&255)<<8) | ((uint64_t)(offsets != 0)<<33);
}

/* Keep a word and its successor together, as the internal registers of the
 * successor do not survive a thread switch. */
static void hold_next(uint64_t *word) {
    unsigned major = (unsigned)(*word>>59);
    *word |= UINT64_C(1)<<(*word>>52 == 0xfa1 ? 50 : major == 8 || (major >= 10 && major <= 13) ? 54 : 43);
}

/* Scale the vector at a pair into an internal register, holding the next
 * instruction, which reads it. */
static uint64_t encode_scaled_row(unsigned index, Source row, Source scale) {
    uint64_t word = encode_alu('*',internal(index,0),MASK_XYZW,row,SEL_XYZW,scale);
    hold_next(&word);
    return word;
}

/* OR U32 with zero, which copies one register without touching its pair. */
static uint64_t encode_word_move(Reg dst, Reg a) {
    return UINT64_C(0x5081000820000000) | ((uint64_t)dst.bank<<32) | (dst.word<<21) |
           first_bank(a.bank) | (a.word<<7);
}

/* VMOV F16 to all four half lanes of PA0. */
static uint64_t encode_half_move(Source a) {
    return UINT64_C(0x3880040205000000) | first_bank(a.bank) | (a.pair<<6) |
           ((uint64_t)a.lanes<<35);
}

/* VPCK F16 from the half vector in PA0..1 to PA0. */
static uint64_t encode_half_pack(unsigned select) {
    return UINT64_C(0x40810b7ea0000000) | (select&7) | ((uint64_t)(select>>3&7)<<16) |
           ((select>>6&7)<<14) | ((uint64_t)(select>>9&7)<<19);
}

/* VPCK from F32. Lanes 0 and 1 select from pair a, 2 and 3 from pair b. The
 * destination counts registers, where i0..i2 are 124..126. */
static uint64_t encode_pack(int half, Source dst, unsigned mask, Source a, Source b, const unsigned lanes[4]) {
    return UINT64_C(0x40800c0000000000) | ((uint64_t)(half ? 5 : 6)<<38) |
           ((uint64_t)mask<<34) | ((uint64_t)dst.bank<<32) |
           ((dst.bank == TEMP && dst.pair >= INTERNAL ? dst.pair+64 : 2*dst.pair)<<21) |
           first_bank(a.bank) | (a.pair<<8) | second_bank(b.bank) | (b.pair<<1) |
           (lanes[0]>>1<<7) | (lanes[0]&1) | (lanes[1]<<16) | (lanes[2]<<14) | (lanes[3]<<19);
}
