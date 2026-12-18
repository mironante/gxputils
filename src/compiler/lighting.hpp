#pragma once
#include "dual.hpp"
#include "usse/usse.hpp"

#include <stdexcept>
#include <string_view>
#include <vector>

namespace gxpu::lighting {
using namespace vsc::usse;
using Bank = RegisterBank;
using Reg = RegisterRef;

// Word addresses for the register file, vector indices for the internal bank.
inline Reg pair(Bank bank, unsigned word) {
    if (word >= 120 || word % 2) throw std::runtime_error("invalid paired register");
    return {bank, uint8_t(word / 2)};
}
inline Reg pa(unsigned word) { return pair(Bank::PrimaryAttribute, word); }
inline Reg sa(unsigned word) { return pair(Bank::SecondaryAttribute, word); }
inline Reg temp(unsigned word) { return pair(Bank::Temp, word); }
inline Reg out(unsigned word) { return pair(Bank::Output, word); }
inline constexpr Reg i0{Bank::Temp, 60}, i1{Bank::Temp, 61}, i2{Bank::Temp, 62};
inline constexpr Reg immediate{Bank::Immediate, 0}, zero{Bank::Special, 0};

inline Reg wide(Reg r) {
    if (r.bank == Bank::Temp && r.num >= 60) r.num += 64;
    return r;
}

inline unsigned lane(char c) {
    auto n = std::string_view("xyzw012h").find(c);
    if (n == std::string_view::npos) throw std::runtime_error("invalid lane");
    return unsigned(n);
}

struct Emitter {
    std::vector<uint64_t> &words;
    template<class T> void emit(const T &op) {
        uint64_t word;
        if (!encode_semantic(op, &word)) throw std::runtime_error("cannot encode lighting operation");
        words.push_back(word);
    }
    void issue(const VmadFields &op) {
        uint64_t word;
        if (!encode_vmad(op, &word)) throw std::runtime_error("cannot encode vector operation");
        words.push_back(word);
    }

    void move(Reg dst, unsigned mask, Reg src, unsigned swizzle = 4,
              bool lock = true, unsigned repeat = 0, bool end = false) {
        VmovSemantic v;
        v.dst = dst;
        v.dest_mask = uint8_t(mask);
        v.src = src;
        v.swizzle = uint8_t(swizzle);
        v.repeat_count = uint8_t(repeat);
        v.no_schedule = lock;
        v.end = end;
        emit(v);
    }

    void pack(Reg dst, unsigned mask, Reg a, Reg b, const char (&sw)[5] = "xyzw",
              unsigned repeat = 0, bool lock = true) {
        VpckSemantic v;
        v.dst = wide(dst);
        if (v.dst.num < 60) v.dst.num *= 2;
        v.src1 = a;
        v.src2 = b;
        v.dest_mask = uint8_t(mask);
        for (unsigned j = 0; j < 4; ++j) v.components[j] = uint8_t(lane(sw[j]));
        v.repeat_count = uint8_t(repeat);
        v.no_schedule = lock;
        emit(v);
    }

    void alu(Reg dst, unsigned mask, Reg a, const char (&sw)[5], Reg b,
             const char (&rhs)[5] = "xyzw", bool negate = false,
             VectorOp op = VectorOp::Mul, bool lock = true) {
        V32NmadSemantic v;
        v.dst = dst;
        v.dest_mask = uint8_t(mask);
        v.src1 = a;
        v.src2 = b;
        for (unsigned j = 0; j < 4; ++j) {
            v.src1_swizzle.c[j] = SwizzleChannel(lane(sw[j]));
            v.src2_swizzle.c[j] = SwizzleChannel(lane(rhs[j]));
        }
        v.src1_negative = negate;
        v.op = op;
        v.no_schedule = lock;
        emit(v);
    }

    void complex(ComplexOp op, Reg dst, unsigned mask, Reg src, bool lock = true) {
        VcompF32Semantic v;
        v.op = op;
        v.dst = wide(dst);
        v.dest_mask = uint8_t(mask);
        v.src = wide(src);
        v.no_schedule = lock;
        emit(v);
    }

    static VmadFields vector(Reg dst, unsigned mask, Reg banked, bool four, bool lock) {
        VmadFields v;
        v.skip_invalid = true;
        v.opcode2 = four;
        v.write_mask = uint8_t(mask);
        v.no_schedule = lock;
        v.repeat_mode = 3;
        if (!encode_dest_bank(dst.bank, &v.dest_bank, &v.dest_bank_ext) ||
            !encode_src1_bank(banked.bank, &v.src1_bank, &v.src1_bank_ext))
            throw std::runtime_error("invalid vector bank");
        v.dest_num = dst.num;
        v.src1_num = banked.num;
        return v;
    }

    void dot(Reg dst, unsigned mask, Reg a, Reg b, unsigned width = 4,
             const char (&sw)[5] = "xyzw", bool negative = false, bool lock = true,
             unsigned repeat = 0, unsigned mode = 3, bool appendOne = false) {
        auto v = vector(dst, mask, a, width == 4, lock);
        v.control_bit_53 = false;
        v.repeat_mode = uint8_t(mode);
        v.repeat_count = uint8_t(repeat);
        v.gpi0_num = b.num - 60;
        v.gpi0_swizzle = appendOne ? 15 : 4;
        v.src1_neg = negative;
        unsigned selector = 0;
        for (unsigned j = 0; j < 4; ++j) selector |= lane(sw[j]) << (3 * j);
        v.src1_swizzle = selector & 15;
        v.src1_swizzle_ext = (selector >> 4) & 1;
        v.gpi0_neg = (selector >> 5) & 1;
        v.gpi1_num = (selector >> 6) & 3;
        v.gpi1_swizzle = selector >> 8;
        issue(v);
    }

    // Standard and extended VMAD selectors. The 3- and 4-lane forms
    // use different tables for selectors above the identity.
    enum Sw { X = 0, Y = 1, Identity = 4, ZWZW = 11, ZWXY = 17,
              WYZW = 20, XY0 = 20, Zeros = 22, Ones = 23 };
    void mad(Reg dst, unsigned mask, Reg a, Sw x, Reg b, Sw y, Reg c, Sw z,
             bool negB = false, bool negC = false, bool four = true, bool lock = true) {
        auto v = vector(dst, mask, b, four, lock);
        v.gpi0_num = a.num - 60;
        v.gpi1_num = c.num - 60;
        v.gpi0_swizzle = x & 15;
        v.gpi0_swizzle_ext = x >= 16;
        v.src1_swizzle = y & 15;
        v.src1_swizzle_ext = y >= 16;
        v.gpi1_swizzle = z & 15;
        v.gpi1_swizzle_ext = z >= 16;
        v.src1_neg = negB;
        v.gpi1_neg = negC;
        issue(v);
    }

    void increments(int dst, unsigned a, unsigned b, bool lock = true) {
        SmlsiSemantic v;
        v.dest_inc = uint8_t(dst);
        v.src1_inc = uint8_t(a);
        v.src2_inc = uint8_t(b);
        v.no_schedule = lock;
        emit(v);
    }

    void copyWords(unsigned dst, unsigned src) {
        VbwSemantic v;
        v.dst = {Bank::PrimaryAttribute, uint8_t(dst)};
        v.src1 = {Bank::PrimaryAttribute, uint8_t(src)};
        v.src2_is_immediate = true;
        v.repeat_count = 1;
        emit(v);
    }
};

// SA storage is addressed as PA while executing the secondary program.
// The three signed cofactor magnitudes share holes next to the uniform
// block and literals. The inverse determinant occupies lightPosition.w.
struct Layout {
    unsigned model, view, projection, light, color, exponent, gain;
    unsigned literals, normal, position;
    unsigned rows() const { return literals + 4; }
    unsigned reciprocal() const { return light + 3; }
    unsigned minorX() const { return rows() + 12; }
    unsigned minorY() const { return literals + 3; }
    unsigned minorZ() const { return literals - 1; }
};

struct Secondary : Emitter {
    // Compute the three minors of the translation column. The other
    // components of the inverse are dead. Keep a rotated row for det(M).
    void translationMinors(const Layout &l) {
        const unsigned m = l.view, work = l.rows();
        Reg a = pa(m), b = pa(m + 4), c = pa(m + 8);
        move(pa(work), 3, pa(m + 10));
        pack(i1, 13, b, pa(m + 6), "xxzw");
        alu(i2, 13, c, "zxwx", i1);
        pack(i1, 7, i1, immediate, "wxzx");
        mad(i1, 7, i1, Identity, c, ZWXY, i2, ZWXY, true);

        pack(i2, 14, b, pa(m + 6));
        alu(i0, 14, c, "wzwy", i2);
        move(pa(work + 2), 1, c, Y);
        pack(i0, 7, i0, immediate, "zwyx");
        pack(i2, 15, b, pa(m + 6));
        mad(i0, 7, i2, WYZW, pa(work), Identity, i0, Identity, true);
        dot(pa(l.minorX()), 1, a, i0, 3, "yzw0");
        dot(pa(l.minorY() - 1), 2, a, i1, 3, "xzwx");

        alu(i1, 11, c, "ywyx", i2);
        pack(i0, 7, c, pa(m + 10), "ywxx");
        pack(i2, 15, i2, immediate, "wxyz");
        pack(i1, 7, i1, immediate, "ywxx");
        words.push_back(dual::subtractProductsAndSave(work + 4));
        move(pa(work + 6), 3, i2, ZWZW, false);
        dot(pa(l.minorZ() - 1), 2, a, i0, 3, "xywx");
    }

    // Form all four cofactors in parallel using cyclic permutations of
    // the lower rows, then dot with the alternating signs of the first.
    void determinant(const Layout &l) {
        const unsigned m = l.view, work = l.rows();
        Reg b = pa(m + 4), c = pa(m + 8);
        pack(i0, 15, pa(m + 12), pa(m + 14));
        pack(i1, 15, c, pa(m + 10));
        alu(i2, 15, i1, "zwxy", i0);
        mad(pa(work), 3, i1, Identity, i0, ZWXY, i2, Identity, true);
        mad(pa(work + 2), 3, i1, ZWZW, i0, Identity, i2, ZWZW, true);
        alu(i2, 15, i1, "wxyz", i0);
        pack(i1, 15, i1, immediate, "wxyz", 1);
        increments(2, 2, 1);
        mad(i1, 15, i1, Identity, i0, ZWXY, i2, Identity, true);
        alu(i1, 15, b, "yzwx", i1);
        pack(i2, 15, pa(work), pa(work + 2), "yzwx");
        mad(i1, 15, i2, Identity, b, ZWXY, i1, Identity);

        pack(i2, 15, c, pa(m + 10));
        alu(i2, 15, i0, "yzwx", i2);
        pack(i0, 15, i0, immediate, "yzwx", 1);
        increments(2, 8, 1);
        mad(i0, 15, i0, Identity, c, ZWXY, i2, Identity, true);
        mad(i0, 15, i0, Identity, pa(work + 4), Identity, i1, Identity);
        alu(i1, 15, pa(m), "xyzw", pa(l.literals), "xyxy");
        dot(i0, 1, i1, i0, 4, "xyzw", false, false);
        complex(ComplexOp::Reciprocal, pa(l.reciprocal() - 1), 2, i0, false);
    }

    // Reuse the dead rows of M. Store the first three columns in
    // reverse order and leave the last scattered for a late gather.
    void transpose(const Layout &l) {
        unsigned m = l.view, work = l.rows();
        copyWords(work + 8, m);
        increments(1, 4, 1, false);
        move(pa(work + 8), 2, pa(m + 4), X, false, 1);
        increments(4, 4, 1, false);
        move(pa(m + 4), 1, pa(m), Y, false, 1);
        increments(2, 4, 4, false);
        pack(pa(work + 4), 3, pa(m + 4), pa(m + 4), "xwxx", 1, false);
        increments(2, 8, 1, false);
        copyWords(work, m + 2);
        increments(1, 4, 1, false);
        move(pa(work), 2, pa(m + 6), X, false, 1);
        move(pa(m), 1, pa(m + 6), Y, false, 0, true);
    }
};

struct Primary : Emitter {
    // The clip output can hold the eye vector until the final projection.
    void eye(const Layout &l) {
        pack(i0, 7, pa(l.position), pa(l.position + 2), "xyzx", 0, false);
        dot(temp(12), 1, sa(l.model), i0, 4, "xyzw", false, false, 3, 0, true);
        Reg inverse = sa(l.reciprocal() - 1);
        // The normal has not been loaded yet. Avoid its attribute pair
        // when the frontend places it before the position.
        Reg xy = pa(l.normal < 2 ? 4 : 0);
        alu(xy, 1, sa(l.minorX()), "xxxx", inverse, "yyyy", true, VectorOp::Mul, false);
        alu(xy, 2, sa(l.minorY() - 1), "yyyy", inverse, "yyyy");
        alu(i0, 1, sa(l.minorZ() - 1), "yyyy", inverse, "yyyy", true);
        alu(out(0), 3, temp(12), "xyzw", xy, "xyzw", true, VectorOp::Add, false);
        mad(out(2), 1, i0, Ones, temp(14), XY0, i0, X, true, false, false);
    }

    // Keep the unit light vector in i2 across the matrix products.
    void directions(const Layout &l) {
        pack(i2, 7, pa(l.normal), pa(l.normal + 2), "xyzx");
        dot(i1, 1, sa(l.model), i2, 3, "xyzw", false, true, 2, 0);
        pack(i2, 15, temp(12), temp(14));
        dot(i0, 1, sa(l.model), i2, 4, "xyzw", false, true, 2, 0);
        words.push_back(dual::loadAndSquare(l.light, 0));
        complex(ComplexOp::Rsqrt, pa(0), 1, pa(0));
        words.push_back(dual::scaleAndSubtract(0, 2));
        alu(pa(4), 1, i1, "zwxx", pa(0), "xxxx");
        dot(i0, 1, i2, i2, 3);
        words.push_back(dual::rsqrtAndLoad(l.rows() + 8));
        words.push_back(dual::multiplyAndLoad(l.rows() + 4));
    }

    // Compute three columns now. The repeated loads alternate i1 and i0.
    // Interleave the first two rows to hide the initial load latency.
    void projectRows(const Layout &l) {
        const unsigned base = l.rows(), p = l.projection;
        auto load = [&](unsigned column, unsigned repeat) {
            pack(i1, 15, sa(base + column), sa(base + column + 2), "xyzw", repeat);
        };
        dot(temp(0), 1, sa(p + 4), i0, 4, "xyzw", false, true, 1, 1);
        increments(-1, 4, 4);
        load(0, 1);
        increments(-1, 2, 2);
        dot(temp(2), 1, sa(p + 4), i1);
        for (unsigned row : {0u, 2u, 3u}) {
            Reg src = sa(p + row * 4);
            Reg xy = row ? temp(4 * (row - 1)) : pa(6);
            Reg z = row ? temp(4 * (row - 1) + 2) : pa(8);
            dot(xy, 1, src, i0);
            load(4, row == 3 ? 0 : 1);
            dot(xy, 2, src, i1);
            load(0, 0);
            dot(z, 1, src, i1);
        }
    }

    void shade(const Layout &l) {
        // reflect(-L, N) = -L - 2 * dot(-L, N) * N
        pack(i1, 7, pa(2), pa(4), "xyzx");
        dot(i0, 1, i2, i1, 3, "xyzw", true);
        mad(i0, 1, i0, X, sa(l.literals + 2), X, i0, Zeros, false, false, false);
        mad(i1, 7, i0, X, i1, Identity, i2, Identity, true, true);
        pack(i0, 7, out(0), out(2), "xyzx");
        dot(i0, 1, i0, i0, 3);
        complex(ComplexOp::Rsqrt, i0, 1, i0);
        mad(i0, 7, i0, X, out(0), Identity, i0, Zeros, false, false, false);
        dot(i0, 1, i1, i0, 3);
        alu(i0, 1, i0, "xyzw", zero, "xxxx", false, VectorOp::Max);
        complex(ComplexOp::Log2, i0, 1, i0);
        mad(i0, 1, i0, X, sa(l.exponent & ~1u), l.exponent % 2 ? Y : X,
            i0, Zeros, false, false, false);
        words.push_back(dual::expAndDot(0, 2));

        Reg color = sa(l.color);
        alu(i1, 7, color, "xyzw", sa(l.gain & ~1u), l.gain % 2 ? "yyyy" : "xxxx");
        mad(out(8), 3, i0, X, i1, Identity, i0, Zeros, false, false, false, false);
        alu(out(10), 1, i1, "zwxx", i0, "xxxx");
        alu(i0, 1, pa(0), "xxxw", zero, "xxxx", false, VectorOp::Max);
        mad(out(4), 3, i0, X, color, Identity, i0, Zeros, false, false, false, false);
        alu(out(6), 1, i0, "xwxx", sa(l.color + 2), "xxxx");
    }

    void clip(const Layout &l) {
        unsigned m = l.view;
        pack(i0, 3, sa(m), sa(m + 2), "wxxx");
        pack(i0, 12, sa(m + 10), sa(m + 14), "xxyw");
        auto finishRow = [&](unsigned row, Reg dst) {
            Reg xy = row ? temp(4 * (row - 1)) : pa(6);
            Reg z = row ? temp(4 * (row - 1) + 2) : pa(8);
            pack(dst, 7, xy, z, "xyzx");
            dot(dst, 8, sa(l.projection + 4 * row), i0, 4, "xyzw", false, row != 3);
        };
        finishRow(1, i1);
        finishRow(0, i2);
        dot(out(0), 1, temp(12), i2);
        dot(out(0), 2, temp(12), i1);
        for (unsigned row : {2u, 3u}) {
            finishRow(row, i1);
            dot(out(2), row - 1, temp(12), i1, 4, "xyzw", false, row != 3);
        }
    }
};
} // namespace gxpu::lighting
