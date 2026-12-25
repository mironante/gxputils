/* Compute two distinct uniform matrices' product once in the secondary
 * stream. Rows 1 and 0 use scratch while both inputs are live. Rows 2
 * and 3 can then reuse the low registers. Keep two source rows resident
 * in internal registers, alternating I1/I2 as each row is consumed. */
static void matrix_pair(Image *im, unsigned inner, unsigned outer) {
    unsigned scratch = inner ? 16 : 8;
    uint64_t *s = im->predicates;
    *s++ = NOP_NOSCHED;
    for (unsigned i = 0; i < 4; ++i) {
        unsigned row = i < 2 ? 1-i : i;
        unsigned factor = outer/2+2*row;
        unsigned dst = i < 2 ? scratch+2*row : 6-2*i;
        *s++ = encode_scaled_row(0,(Source){PA,inner/2,0,0},(Source){PA,factor,LANES_XXXX,0});
        if (i == 0 || i == 2) *s++ = load_vector(i ? 2 : 1,0,inner+4) | (UINT64_C(1)<<54);
        *s++ = (i < 2 ? UINT64_C(0x18b18f809f110040) : UINT64_C(0x18b18f80af110040)) | factor;
        if (i != 2) *s++ = load_vector(i == 1 ? 1 : 2,0,inner+8) | (UINT64_C(1)<<54);
        *s++ = (i == 0 || i == 3 ? UINT64_C(0x18b18f80af110000) : UINT64_C(0x18b18f809f110000)) | (factor+1);
        if (i == 0 || i == 2) *s++ = load_vector(i ? 1 : 2,0,inner+12) | (UINT64_C(1)<<54);
        uint64_t store = (i < 2 ? UINT64_C(0x18b18982a0110000) :
                          i == 2 ? UINT64_C(0x18b1898290110000) : UINT64_C(0x18b1818290110000)) |
                         (dst<<22) | (factor+1);
        *s++ = store | 0x40;
        *s++ = (store + UINT64_C(0x5dc040)) | (i == 3 ? UINT64_C(1)<<50 : 0);
    }
    im->predicate_count = (unsigned)(s-im->predicates);
    im->secondary_has_end = 1;
    im->mask_words = inner ? 8 : 0;
    im->code[3] = UINT64_C(0x18918881c011a200) | scratch;
    im->code[4] = UINT64_C(0x18918901c011a200) | (scratch+2);
    im->code[5] = UINT64_C(0x18918081c051a202);
    im->code[6] = UINT64_C(0x18918101c051a200);
    im->count = 7;
}

/* A square has one live input block, so the two-matrix schedule would
 * clobber source rows. Compute rows 1,0,2,3, saving row 3 in I2 during
 * the first MAD. I0 holds row 1 until its last read, then holds row 2.
 * Only the first result row needs space beyond the uniform block. */
static void matrix_square(Image *im) {
    const unsigned order[] = {1,0,2,3}, dst[] = {6,8,4,0};
    uint64_t *s = im->predicates;
    *s++ = NOP_NOSCHED;
    *s++ = load_vector(0,0,4) | (UINT64_C(1)<<54);
    for (unsigned i = 0; i < 4; ++i) {
        unsigned row = order[i];
        unsigned input = row == 3 ? 2 : 0;
        uint64_t store;
        if (!row) {
            *s++ = encode_scaled_row(1,(Source){PA,0,0,0},(Source){PA,0,LANES_XXXX,0});
            *s++ = UINT64_C(0x18b18f808f511040);
            *s++ = load_vector(0,0,8) | (UINT64_C(1)<<54);
            *s++ = UINT64_C(0x18b18f808f511001);
            store = UINT64_C(0x18b18982a0111041) | (dst[row]<<22);
            *s++ = store;
            *s++ = store + UINT64_C(0x5dc000);
        } else {
            *s++ = encode_scaled_row(1,(Source){PA,0,0,0},internal(input,LANES_XXXX));
            if (row == 1) {
                *s++ = UINT64_C(0x28c401049fd74386); /* MAD || MOV SA12 -> I2 */
                *s++ = UINT64_C(0x18b18f808f491104);
            } else {
                *s++ = UINT64_C(0x18b18f808f451102) | ((uint64_t)input<<28);
                *s++ = row == 2 ? UINT64_C(0x18b18f800f49113c) : UINT64_C(0x18b18f802f09113c);
            }
            store = (row == 3 ? UINT64_C(0x18b18182200d013e) : UINT64_C(0x18b18982000d113e)) |
                    (dst[row]<<22);
            *s++ = store;
            *s++ = (store + UINT64_C(0x41c1c0)) | (row == 3 ? UINT64_C(1)<<50 : 0);
        }
    }
    im->predicate_count = (unsigned)(s-im->predicates);
    im->secondary_has_end = 1;
    im->mask_words = 4;
    for (unsigned row = 0; row < 4; ++row)
        im->code[3+row] = (row < 2 ? UINT64_C(0x18918881c011a200) : UINT64_C(0x18918081c051a200)) +
                          ((uint64_t)(row&1)<<39) + dst[row];
    im->count = 7;
}

/* Position-only products. Preserve the scalar fallback if
 * anything swizzles or changes the final value before the return. */
static void schedule_matrix_chain(Compiler *c) {
    Image *im = c->image;
    unsigned n = c->matrix_count;
    if (!n || im->position != 4 || im->uv || c->output_count || im->input_count != 1 || im->count != 5+28*n) return;
    for (unsigned j = 0; j < 4; ++j)
        if (im->code[1+28*n+j] != move_word((Reg){OUTPUT,j},c->transformed.lane[j])) return;
    int square = n == 2 && im->uniforms == 16 && !c->matrices[0] && !c->matrices[1];
    if (!c->row_vector && !square && (n != 2 || im->uniforms != 32 ||
        !((c->matrices[0] == 16 && !c->matrices[1]) || (!c->matrices[0] && c->matrices[1] == 16)))) return;
    im->temps = 0;
    im->extended = 1;
    uint64_t *q = im->code+1;
    *q++ = NOP_NOSCHED;
    *q++ = load_vector(0,0,0) | (UINT64_C(1)<<54);
    if (!c->row_vector) {
        if (square) matrix_square(im);
        else matrix_pair(im,c->matrices[0],c->matrices[1]);
        return;
    }
    for (unsigned i = 0; i < n; ++i) {
        unsigned row = c->matrices[i]/2;
        *q++ = encode_scaled_row(1,(Source){SA,row,0,0},internal(0,LANES_XXXX));
        *q++ = UINT64_C(0x18b18f80cf451100) | (row+2);
        *q++ = UINT64_C(0x18b18f80cf491100) | (row+4);
        if (i+1 < n) *q++ = UINT64_C(0x18b18f80cf0d1100) | (row+6);
        else {
            *q++ = UINT64_C(0x18b18181c00d1100) | (row+6);
            *q++ = UINT64_C(0x18b18181c04ed100) | (row+7);
        }
    }
    im->count = (unsigned)(q-im->code);
}
