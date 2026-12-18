#pragma once

#include <cstdint>
#include <stdexcept>

namespace gxpu::dual {
// F32 vec3 VDUAL has one banked source U, one banked destination
// and an internal destination. Only expose verified slot configurations.
enum class Op : uint64_t { SumSquares = 2, Multiply = 3, Add = 4, Move = 5 };

inline uint64_t pair(Op first, Op second, unsigned config, unsigned srcBank,
                     unsigned src, unsigned dst, bool secondInternal) {
    if (src >= 64 || dst >= 128 || config > 3 || srcBank > 3)
        throw std::runtime_error("invalid VDUAL operands");
    return (2ull << 60) | (1ull << 55) | (uint64_t(first) << 44) |
           (uint64_t(secondInternal) << 42) | (2ull << 32) | // banked destination PA
           (uint64_t(srcBank) << 30) | (2ull << 28) | // internal destination i2
           (uint64_t(dst) << 21) | (uint64_t(second) << 18) |
           (uint64_t(config) << 16) | (7ull << 7) | src;
}

// VMOV i2.xyz, sa.xyz || VSSQ pa.x, i1.xyz. Scalar destination is unpaired.
inline uint64_t loadAndSquare(unsigned sa, unsigned pa) {
    if (sa & 1) throw std::runtime_error("unaligned dual load");
    return pair(Op::Move, Op::SumSquares, 0, 3, sa / 2, pa, false) |
           (4ull << 48) | (4ull << 38) | (1ull << 10);
}

// VMUL pa.xy, i1.xyz, pa.xxx || VADD i2.xyz, -i0.xyz, i2.xyz.
// The add reads the old i2 before replacing it.
inline uint64_t scaleAndSubtract(unsigned scale, unsigned dst) {
    if ((scale | dst) & 1) throw std::runtime_error("unaligned dual multiply");
    return pair(Op::Multiply, Op::Add, 1, 2, scale / 2, dst / 2, true) |
           (1ull << 58) | (4ull << 38) | (4ull << 34) | (2ull << 14) | (1ull << 10);
}

// Vec4 dual issue can address a second internal destination via
// the high temporary aliases. The U slot reads a complete SA row.
inline uint64_t loadRow(unsigned sa, unsigned internal) {
    if (sa >= 120 || (sa & 1) || internal > 2) throw std::runtime_error("invalid dual row");
    return (2ull << 60) | (1ull << 59) | (1ull << 55) | (4ull << 48) |
           (3ull << 30) | (uint64_t(124 + internal) << 21) |
           (uint64_t(Op::Move) << 18) | (sa / 2);
}

// FRSQ i1.x, i0.x || VMOV i0.xyzw, sa.xyzw
inline uint64_t rsqrtAndLoad(unsigned sa) {
    return loadRow(sa, 0) | (6ull << 44) | (1ull << 28) | (1ull << 16) | (1ull << 7);
}

// VMUL i2.xyz, i2.xyzw, i1.xxxx || VMOV i1.xyzw, sa.xyzw
inline uint64_t multiplyAndLoad(unsigned sa) {
    return loadRow(sa, 1) | (uint64_t(Op::Multiply) << 44) | (4ull << 38) |
           (2ull << 28) | (2ull << 16) | (1ull << 12) | (2ull << 10) | (7ull << 7);
}

// FEXP i0.x, i0.x || VDP pa.x, pa.xyz, i2.xyz
inline uint64_t expAndDot(unsigned dst, unsigned src) {
    if (dst >= 128 || src >= 120 || (src & 1)) throw std::runtime_error("invalid dual dot");
    return (2ull << 60) | (1ull << 55) | (1ull << 54) | (4ull << 48) |
           (4ull << 44) | (4ull << 34) | (2ull << 32) | (2ull << 30) |
           (uint64_t(dst) << 21) | (1ull << 18) | (1ull << 16) |
           (2ull << 12) | (1ull << 7) | (src / 2);
}

// VMAD i0.xyz, -i0.xyz, i2.xyz, i1.xyz || VMOV pa.xy, i2.xyz.
// Slot U reads the old i0 through its paired temporary alias.
inline uint64_t subtractProductsAndSave(unsigned dst) {
    if (dst >= 120 || dst % 2) throw std::runtime_error("invalid dual save");
    return (2ull << 60) | (1ull << 55) | (4ull << 48) | (1ull << 47) |
           (4ull << 38) | (4ull << 34) | (2ull << 32) | (uint64_t(dst / 2) << 21) |
           (uint64_t(Op::Move) << 18) | (1ull << 14) | (2ull << 12) |
           (2ull << 10) | (7ull << 7) | 124;
}
} // namespace gxpu::dual
