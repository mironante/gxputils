#include "math_patterns.hpp"
#include "listing.hpp"
#include <algorithm>
#include <string_view>
#include <tuple>

namespace listing {
namespace {
using Values = std::vector<GxpValue>;

bool op(const GxpValue& v, std::string_view name, unsigned count) {
    return v.kind == GXP_VALUE_OPERATION && v.format == GXP_FMT_F32 &&
           v.argument_count == count && expression(v) == name &&
           std::all_of(v.arguments, v.arguments + count, [](auto id) { return id != 0; });
}

bool constant(const GxpValue& v, float f) {
    return v.kind == GXP_VALUE_CONSTANT && v.format == GXP_FMT_F32 && v.constant == f;
}

bool multiply(const Values& nodes, const GxpValue& v) {
    return op(v, "mul", 2) || (op(v, "mad", 3) && constant(nodes[v.arguments[2] - 1], 0));
}

// Represent each determinant term by a signed set of matrix entries. Bit
// r*4+c denotes M[r][c]. Reject repeated factors instead of losing powers.
using Terms = std::vector<int>;

Terms determinant(unsigned n, unsigned omitRow, unsigned omitColumn) {
    Terms result;
    unsigned columns[4] = {0, 1, 2, 3};
    do {
        if (omitRow < n && columns[omitRow] != omitColumn) continue;
        int mask = 0, sign = 1;
        for (unsigned i = 0; i < n; ++i) {
            if (i != omitRow) mask |= 1 << (4 * i + columns[i]);
            for (unsigned j = 0; j < i; ++j)
                if (columns[j] > columns[i]) sign = -sign;
        }
        result.push_back(mask * sign);
    } while (std::next_permutation(columns, columns + n));
    std::sort(result.begin(), result.end());
    return result;
}

struct Expansion {
    const Values& nodes;
    uint32_t binding = UINT32_MAX;
    unsigned budget = 256;

    bool expand(uint32_t id, Terms& out, int sign = 1, unsigned depth = 0) {
        if (!id || !budget || depth > 24 || out.size() >= 24) return false;
        --budget;
        const auto& v = nodes[id - 1];
        if (v.format != GXP_FMT_F32) return false;
        auto a = v.arguments;
        if (v.kind == GXP_VALUE_INPUT) {
            if (binding == UINT32_MAX) binding = v.binding;
            if (binding != v.binding || v.element >= 4 || v.component >= 4) return false;
            out.push_back(sign * (1 << (4 * v.element + v.component)));
            return true;
        }
        if (v.kind == GXP_VALUE_NEGATE && v.argument_count == 1)
            return expand(a[0], out, -sign, depth + 1);
        if (op(v, "add", 2))
            return expand(a[0], out, sign, depth + 1) && expand(a[1], out, sign, depth + 1);
        if (op(v, "mul", 2) || op(v, "mad", 3)) {
            if (v.argument_count == 3 && !constant(nodes[a[2] - 1], 0) &&
                !expand(a[2], out, sign, depth + 1)) return false;
            for (unsigned k : {0u, 1u}) {
                const auto& factor = nodes[a[k] - 1];
                if (constant(factor, -1) || constant(factor, 1))
                    return expand(a[1-k], out, factor.constant < 0 ? -sign : sign, depth + 1);
            }
        } else if (!op(v, "dot3", 6) && !op(v, "dot4", 8)) return false;
        unsigned n = v.argument_count / 2;
        for (unsigned i = 0; i < n; ++i) {
            Terms left, right;
            if (!expand(a[i], left, sign, depth + 1) || !expand(a[i+n], right, 1, depth + 1))
                return false;
            for (int x : left) for (int y : right) {
                int u = x < 0 ? -x : x, w = y < 0 ? -y : y;
                if ((u & w) || out.size() >= 24) return false;
                out.push_back((x < 0) == (y < 0) ? (u | w) : -(u | w));
            }
        }
        return true;
    }
};

bool inverse(const Values& nodes, const std::vector<GxpBinding>& resources,
             uint32_t numerator, uint32_t denominator, Call& result) {
    Expansion expansion{nodes};
    Terms det, cofactor;
    if (!expansion.expand(denominator, det) || expansion.binding == UINT32_MAX) return false;
    const auto& b = resources[expansion.binding];
    unsigned n = b.components;
    if (b.kind != GXP_BIND_PARAMETER || b.parameter.category != GXP_CATEGORY_UNIFORM ||
        (n != 3 && n != 4) || b.parameter.array_size != n || det.size() != (n == 3 ? 6u : 24u))
        return false;
    std::sort(det.begin(), det.end());
    if (det != determinant(n, n, n) || !expansion.expand(numerator, cofactor)) return false;
    std::sort(cofactor.begin(), cofactor.end());
    for (unsigned r = 0; r < n; ++r) for (unsigned c = 0; c < n; ++c) {
        if (cofactor != determinant(n, c, r)) continue; // adjugate transposes cofactors
        result.binding = expansion.binding;
        result.row = r;
        result.column = c;
        return true;
    }
    return false;
}

using Groups = std::map<std::tuple<Function, Lanes, Lanes>, Lanes>;

void vector_lane(const Values& nodes, Groups& groups, uint32_t id,
                 uint32_t scale, uint32_t lane, uint32_t incident) {
    const auto& factor = nodes[scale - 1];
    uint32_t dotId = 0;
    if (!incident) {
        if (!op(factor, "rsqrt", 1)) return;
        dotId = factor.arguments[0];
    } else {
        if (!multiply(nodes, factor)) return;
        const auto& normal = nodes[lane - 1];
        bool neg = normal.kind == GXP_VALUE_NEGATE && normal.format == GXP_FMT_F32;
        if (neg) lane = normal.arguments[0];
        for (unsigned k : {0u, 1u})
            if (constant(nodes[factor.arguments[k] - 1], neg ? 2 : -2))
                dotId = factor.arguments[1-k];
    }
    if (!dotId) return;
    const auto& d = nodes[dotId - 1];
    if (!op(d, "dot3", 6) && !op(d, "dot4", 8)) return;
    unsigned n = d.argument_count / 2;
    for (unsigned side : {0u, n}) {
        Lanes left{}, right{};
        std::copy_n(d.arguments + side, n, left.begin());
        std::copy_n(d.arguments + n - side, n, right.begin());
        if (!incident && left != right) return;
        for (unsigned i = 0; i < n; ++i) {
            if (right[i] != lane || (incident && left[i] != incident)) continue;
            auto fn = incident ? Function::Reflect : Function::Normalize;
            groups[{fn, left, right}][i] = id;
            return;
        }
    }
}
// Recover vector differences and negations only when every lane agrees.
void simplify_argument(const Values& nodes, Call& call) {
    Lanes left{}, right{};
    for (unsigned i = 0; i < call.width; ++i) {
        const auto& v = nodes[call.left[i] - 1];
        auto a = v.arguments;
        if (call.function == Function::Reflect) {
            if (v.kind != GXP_VALUE_NEGATE || v.format != GXP_FMT_F32 || !a[0]) return;
            left[i] = a[0];
            continue;
        }
        uint32_t x, y;
        if (op(v, "add", 2)) {
            x = a[0];
            y = a[1];
        } else if (op(v, "mad", 3) && (constant(nodes[a[0]-1], 1) || constant(nodes[a[1]-1], 1))) {
            x = constant(nodes[a[0]-1], 1) ? a[1] : a[0];
            y = a[2];
        } else return;
        if (nodes[x - 1].kind != GXP_VALUE_NEGATE) std::swap(x, y);
        const auto& minus = nodes[x - 1];
        if (minus.kind != GXP_VALUE_NEGATE || minus.format != GXP_FMT_F32 || !minus.arguments[0]) return;
        left[i] = y;
        right[i] = minus.arguments[0];
    }
    call.left = left;
    if (call.function == Function::Normalize) call.right = right;
    else call.negateLeft = true;
}
} // namespace

std::map<uint32_t, Call> recognize(const Values& nodes, const std::vector<GxpBinding>& resources) {
    std::map<uint32_t, Call> calls;
    Groups groups;
    for (uint32_t id = 1; id <= nodes.size(); ++id) {
        const auto& v = nodes[id - 1];
        auto a = v.arguments;
        if (op(v, "exp2", 1)) {
            const auto& product = nodes[a[0] - 1];
            if (!multiply(nodes, product)) continue;
            for (unsigned k : {0u, 1u}) {
                const auto& log = nodes[product.arguments[k] - 1];
                if (!op(log, "log2", 1)) continue;
                calls[id] = {Function::Power, 1, {log.arguments[0]}, {product.arguments[1-k]}, {id}};
                break;
            }
        } else if (multiply(nodes, v)) {
            for (unsigned k : {0u, 1u}) {
                const auto& factor = nodes[a[k] - 1];
                if (op(factor, "rcp", 1)) {
                    Call cell{Function::InverseElement, 1, {}, {}, {id}};
                    if (inverse(nodes, resources, a[1-k], factor.arguments[0], cell))
                        calls[id] = cell;
                } else vector_lane(nodes, groups, id, a[k], a[1-k], 0);
            }
        } else if (op(v, "mad", 3)) {
            for (unsigned k : {0u, 1u}) vector_lane(nodes, groups, id, a[k], a[1-k], a[2]);
        } else if (op(v, "add", 2)) {
            for (unsigned k : {0u, 1u}) {
                const auto& term = nodes[a[k] - 1];
                if (!multiply(nodes, term)) continue;
                auto p = term.arguments;
                for (unsigned j : {0u, 1u}) vector_lane(nodes, groups, id, p[j], p[1-j], a[1-k]);
            }
        }
    }
    for (const auto& [key, ids] : groups) {
        const auto& [fn, left, right] = key;
        unsigned n = left[3] ? 4 : 3;
        auto first = *std::min_element(ids.begin(), ids.begin() + n);
        if (!first) continue;
        calls[first] = {fn, n, left, fn == Function::Reflect ? right : Lanes{}, ids};
        simplify_argument(nodes, calls[first]);
    }
    return calls;
}
} // namespace listing
