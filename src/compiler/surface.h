/* Late scheduling for a split projection with a resident normal.
 * Included by vector.h after branch layout. The block has no internal
 * targets. Only the final pass may shrink it after checking the skip edge. */

/* Rename whole register pairs only within their live regions. The two
 * pairs of the reflectance vector move together so XYZ swizzles remain
 * contiguous. The scalar light weights expire before diffuse RGB. */
static uint64_t rename_pair(uint64_t v, unsigned shift, int material, int light) {
    unsigned p = (unsigned)(v>>shift)&63, next = p;
    if (material) {
        if (p == 4 || p == 5) next += 9;
        if (p == 13 || p == 14) next -= 9;
    }
    if (light) {
        if (p == 16) next = 7;
        if (p == 7) next = 18;
        if (p == 18) next = 16;
    }
    return v ^ ((uint64_t)(p^next)<<shift);
}

static void place_material(uint64_t *w, unsigned end, unsigned last) {
    for (unsigned i = 23; i <= last; ++i) {
        uint64_t v = w[i];
        unsigned group = (unsigned)(v>>59);
        int material = i >= 30, light = i < end;
        unsigned a = (v>>30)&3, b = (v>>28)&3;
        if (group == 0 || group == 1 || group == 3) {
            v = rename_pair(v,22,material,light);
            if (group == 0 && !((v>>34)&1)) v = rename_pair(v,12,material,light);
            if (a == TEMP) v = rename_pair(v,group == 3 ? 0 : 6,material,light);
            if (group != 3 && b == TEMP) v = rename_pair(v,0,material,light);
        } else if (group == 8) {
            if (a == TEMP) v = rename_pair(v,8,material,light);
            if (b == TEMP) v = rename_pair(v,1,material,light);
        } else if (group == 7) {
            /* Clamps read i1 or r2, later moves read the diagnostic lanes. */
            v = rename_pair(v,18,material,light);
            /* A repeated clamp reads its own result. */
            unsigned x = (unsigned)v&63;
            if (x < 60 && ((v>>12)&63) == x && (v&~(UINT64_C(0x20000303ffffff))) == UINT64_C(0x38c24d0040000000)) {
                v = rename_pair(v,12,material,light);
                v = rename_pair(v,0,material,light);
            }
        }
        w[i] = v;
    }
}

#include "lighting.h"

/* Move a later independent incidence dot beside the view and projection
 * dots. Keep the view in r0 until the complement, and put the base color
 * in the old sample lanes. The three reciprocal pairs use r2.x for dots,
 * leaving r6.x available for blue while r6.y retains the metal mask. */
static void order_lighting(Image *im, uint64_t *w, unsigned end, unsigned select) {
    unsigned dot = 0, color = 0, factor = 0, products = 0, clamps = 0, weights = 0;
    if (end < 55 || select <= end+5 || w[17] != clamp_x(40,61) ||
        w[24] != UINT64_C(0x08a44984c0040404) || w[25] != UINT64_C(0x08800880c0400445) ||
        w[30] != UINT64_C(0x0884188001e48410) || w[31] != UINT64_C(0x08840920c42493fd) ||
        w[34] != UINT64_C(0x20c02c00d4a9a499) || w[35] != UINT64_C(0x18e18880d481804e) ||
        (w[end-2] != UINT64_C(0x18618980c009813b) && w[end-2] != UINT64_C(0x18618980c0098138)) ||
        w[end+5] != UINT64_C(0x088018a031c0150f)) return;
    for (unsigned i = 36; i+2 < end; ++i) {
        uint64_t v = w[i];
        if (v == UINT64_C(0x0080088002814452)) factor = i;
        if (v == UINT64_C(0x18e18b802f818100)) color = i;
        if ((v&~UINT64_C(63)) == UINT64_C(0x18818880cf523440) && w[i+1] == clamp_x(43,61))
            dot = i;
        if ((v&~UINT64_C(63)) == UINT64_C(0x20847010e0c50880)) ++products;
        if (v == clamp_x(42,3) || v == clamp_x(44,3) || v == clamp_x(45,3)) ++clamps;
        if (v == UINT64_C(0x0884088001e484be)) ++weights;
    }
    if (!factor || color <= dot+1 || dot <= factor || products != 3 || clamps != 3 || weights != 3)
        return;
    w[17] = clamp_x(0,61);
    w[factor] &= ~UINT64_C(0x3f000);
    w[color] |= 2;
    for (unsigned i = 36; i+2 < end; ++i) {
        uint64_t v = w[i];
        if ((v&~UINT64_C(63)) == UINT64_C(0x20847010e0c50880)) w[i] -= 4u<<21;
        if (v == clamp_x(42,3) || v == clamp_x(44,3) || v == clamp_x(45,3))
            w[i] -= (2u<<12)+2;
        if (v == UINT64_C(0x0884088001e484be)) w[i] -= 8u<<6;
    }
    /* The complement must precede the projected UV write to r0. */
    memmove(w+end-1,w+end-2,7*sizeof *w);
    w[end-2] = UINT64_C(0x088018a031c0100f);

    /* Keep the cube in PA0. Use its product directly for a^4 - 1
     * after the independent scale/square pair has consumed i1. */
    im->literals[21-6] = 0xbf800000u;
    uint64_t dielectric = w[26], fourth = w[29], square = w[30], denominator = w[32];
    w[24] = UINT64_C(0x08a4498430840110);
    w[25] = UINT64_C(0x08c00888c0c40445);
    w[26] = fourth;
    w[27] = dielectric;
    w[28] = UINT64_C(0x00801980010430be);
    w[29] = UINT64_C(0x00800880014430fe);
    w[30] = w[33];
    w[31] = w[34] - (16u<<21);
    w[32] = w[35];
    w[33] = square;
    w[34] = UINT64_C(0x008029043410024a);
    w[35] = denominator;
    uint64_t incidence = w[dot], clamp = w[dot+1];
    memmove(w+22,w+20,(dot-20)*sizeof *w);
    w[20] = incidence;
    w[21] = clamp;
    place_material(w,color,select+4);
    schedule_highlights(im,w+21,select-21);
}

/* A view-dependent visibility MAD is common to several light products.
 * Keep it in the released Y component of the normal. Check scheduled
 * destinations as well as scalar liveness: vectorization introduces
 * scratch writes that are absent from the scalar input. */
static int shared_visibility(uint64_t *w, unsigned n, unsigned spare) {
    const uint64_t dst = (UINT64_C(63)<<22) | (UINT64_C(3)<<39);
    for (unsigned i = 0; i+4 < n; ++i) {
        uint64_t mad = w[i];
        if ((mad & ~UINT64_C(0xfc3ffff)) != UINT64_C(0x0080090000000000)) continue;
        unsigned d = (unsigned)(mad>>22)&63;
        if (w[i+1] != (UINT64_C(0x0880188000000000) | (d<<22) | (d<<6) | d)) continue;
        unsigned a = (mad>>12)&63, b = (mad>>6)&63, c = mad&63;
        if (d == a || d == b || d == c || spare/2 == d) continue;
        uint64_t dual = UINT64_C(0x20c02c001009a480) | (d<<22) | (d*2);
        unsigned matches[2], found = 0;
        for (unsigned j = i+2; j+1 < n && found < 2; ++j) {
            uint64_t v = w[j];
            if ((v&~dst) == (mad&~dst) && (v&dst) == ((UINT64_C(1)<<39)|(d<<22)) &&
                w[j+1] == dual) {
                matches[found++] = j;
                continue;
            }
            unsigned base, mask;
            switch (v>>59) {
            case 0: case 1: case 3:
                base = ((v>>22)&63)*2;
                mask = (v>>39)&15;
                break;
            case 7: base = ((v>>18)&63)*2; mask = (v>>24)&15; break;
            case 8: base = (v>>21)&127; mask = 15; break;
            case 4: base = (v>>21)&127; mask = 1; break;
            default: return 0;
            }
            unsigned watch[] = {2*a,2*b,2*c,spare};
            for (unsigned k = 0; k < 4; ++k)
                if (watch[k] >= base && watch[k]-base < 4 && (mask & (1u<<(watch[k]-base))))
                    return 0;
        }
        if (found != 2) return 0;
        w[i] = (mad&~dst) | (UINT64_C(1)<<39) | (spare/2<<22);
        w[i+1] = (w[i+1]&~UINT64_C(0x10000000003f)) | spare/2;
        for (unsigned k = 2; k-- > 0;) {
            unsigned j = matches[k];
            w[j+1] = (dual&~UINT64_C(127)) | spare;
            memmove(w+j,w+j+1,(n-j-1)*sizeof *w);
            --n;
        }
        return 1;
    }
    return 0;
}

/* With the normal resident in i0, its old X lane can hold roughness.
 * The third texture read can use the last PA coordinates in place.
 * The two extra words for the signed remap are paid for by sharing
 * the view factor. Commit only if the entire straight-line span fits. */
static void schedule_surface(Image *im, const ScalarOp *ops, unsigned count,
                             unsigned start, unsigned normal, unsigned projection) {
    if (!im->staged_xy || normal < 11 || projection <= 40 ||
        normal >= im->count || projection >= im->count-normal || im->literal_count < 22 ||
        im->literals[21-6] != 0x40000000u || im->one_word != 31) return;
    uint64_t *w = im->code+normal-11;
    unsigned n = im->count-(normal-11);
    /* Require the paired samples, XYZ interpolation, signed remap,
     * roughness lerp and base/metal blend in their original lanes. */
    if (n < 50 || (w[0]&~UINT64_C(63)) != UINT64_C(0x08244184b3041000) ||
        w[1] != UINT64_C(0xe001c400e3030080) || w[2] != UINT64_C(0xf920080000000000) ||
        w[3] != pack_xyz((Reg){TEMP,4},0) || w[4] != UINT64_C(0x18218bc40f1d0100) ||
        (w[5]&~UINT64_C(0x100fc0)) != UINT64_C(0x00208980c203c000) ||
        (w[6]&~UINT64_C(0x100fc0)) != UINT64_C(0x00000880c24bc001) ||
        w[7] != UINT64_C(0x00202b88ff10828f) ||
        (w[10]&~UINT64_C(0x200000100fff)) != UINT64_C(0x000008a0ff84d000) ||
        w[11] != UINT64_C(0x2000390002c6939b) ||
        (w[12]&~UINT64_C(0xfc0)) != UINT64_C(0x08a44984c004000c) ||
        (w[13]&~UINT64_C(0xfc0)) != UINT64_C(0x08800880c040000d) ||
        w[15] != UINT64_C(0x008019800104303e) || w[16] != UINT64_C(0x008008800144307e))
        return;
    /* Only independent dots and clamps may pass the base color. */
    for (unsigned j = 17; j < 25; ++j) {
        uint64_t v = w[j];
        unsigned dest;
        if (v>>59 == 3 && ((v>>30)&3) == SA) dest = ((v>>22)&63)*2;
        else if (v>>59 == 7 && ((v>>12)&63) == 61) dest = ((v>>18)&63)*2;
        else return;
        if (dest < 28) return;
    }
    if (w[25] != UINT64_C(0x08800880030002cb) || w[26] != UINT64_C(0x088009000300030b) ||
        w[27] != UINT64_C(0x088408800f64830b) || w[31] != UINT64_C(0x088018803f8012cf))
        return;
    unsigned mix = 0, select = 0, uses = 0, offset = 0, scales = 0, view = 0;
    /* Roughness feeds the square twice, cube, fourth power, offset,
     * three environment lanes and three diagnostic lanes. The view
     * appears in three visibility factors and the Fresnel complement. */
    for (unsigned j = 32; j < n; ++j) {
        if (w[j] == UINT64_C(0x18b18b801f11000b)) mix = j;
        if (w[j] == broadcast(1,TEMP,22,7)) select = j;
    }
    if (mix < projection+11 || select <= mix) return;
    for (unsigned j = 0; j < count; ++j) {
        const ScalarOp *q = ops+j;
        if (q->kind == 'x') continue;
        Reg inputs[] = {q->a,q->b,q->addend};
        for (unsigned k = 0; k < 3; ++k) {
            Reg r = inputs[k];
            if (r.bank == SA && r.word == 21) ++scales;
            if (r.bank == SA && r.word == 27) ++offset;
            if (j < start) continue;
            if (r.bank == PA) return;
            if (r.bank == TEMP && r.word == 22) ++uses;
            if (r.bank == TEMP && r.word == 40) ++view;
        }
        if (j >= start && (q->dst == 22 || (q->dst <= 19 && q->width > 19-q->dst))) return;
    }
    unsigned end = projection+11;
    if (scales != 3 || uses != 11 || view != 4 || offset != 1 ||
        !shared_visibility(w+32,end-32,20)) return;

    /* Save the old prefix before filling its two extra slots. The
     * shifted tap already carries the only reader of the old V literal. */
    uint64_t old[32];
    memcpy(old,w,sizeof old);
    memmove(w+34,w+32,(end-34)*sizeof *w);
    im->literals[27-6] = 0xbf800000u;
    w[0] = old[3] & ~(UINT64_C(1)<<55);
    w[1] = old[4];
    w[2] = old[5] & ~(UINT64_C(1)<<43);
    w[3] = old[6] & ~(UINT64_C(1)<<43);
    w[4] = UINT64_C(0x002221807000810d); /* encoded.xy * 2 - 1 */
    w[5] = UINT64_C(0x000220807040910d);
    w[6] = UINT64_C(0x08244186b0041000) | (old[0]&63);
    w[7] = UINT64_C(0xe001c405e1000080); /* r8..11, DRC1 */
    w[8] = UINT64_C(0xf920080100000000);
    w[9] = pack_xyz((Reg){TEMP,0},0) & ~(UINT64_C(1)<<55);
    w[10] = old[8];
    w[11] = old[9];
    w[12] = old[10] - (8u<<12);
    w[13] = UINT64_C(0x200039000266938b);
    w[14] = UINT64_C(0x088418800f648249); /* square in i1 */
    w[15] = UINT64_C(0x18e1888210018049); /* cube in dead PA0 */
    memcpy(w+16,old+17,8*sizeof *w);
    w[24] = old[12]-8;
    w[25] = old[13]-8;
    memcpy(w+26,old+14,3*sizeof *w);
    w[29] = UINT64_C(0x088018808f400009); /* fourth power */
    memcpy(w+30,old+28,3*sizeof *w);
    w[33] = UINT64_C(0x088418803fa4924f);
    w[mix] = UINT64_C(0x18b18b801f110049);
    w[select] = broadcast(1,TEMP,19,7);
    if (end+5 < n && select+4 < n && w[select+4] == pack_xyz((Reg){TEMP,8},2))
        order_lighting(im,w,end,select);
}
