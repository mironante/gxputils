#include "listing.hpp"
#include <iostream>
#include <sstream>

#define CHECK(expr) do { if (!(expr)) { std::cerr << __LINE__ << ": " #expr "\n"; return 1; } } while (0)

namespace {
struct Graph {
    std::vector<GxpValue> nodes;
    std::vector<GxpBinding> bindings;

    uint32_t append(GxpValue v) {
        v.format = GXP_FMT_F32;
        nodes.push_back(v);
        return static_cast<uint32_t>(nodes.size());
    }

    uint32_t input(const char* name, unsigned rows, unsigned n) {
        GxpBinding b{};
        b.kind = GXP_BIND_PARAMETER;
        b.parameter.category = GXP_CATEGORY_UNIFORM;
        b.parameter.name = name;
        b.parameter.array_size = rows;
        b.components = static_cast<uint8_t>(n);
        GxpValue v{};
        v.kind = GXP_VALUE_INPUT;
        v.binding = static_cast<uint32_t>(bindings.size());
        bindings.push_back(b);
        auto first = static_cast<uint32_t>(nodes.size() + 1);
        for (v.element = 0; v.element < rows; ++v.element)
            for (v.component = 0; v.component < n; ++v.component) append(v);
        return first;
    }

    void output(const uint32_t* ids, unsigned n) {
        GxpBinding b{};
        b.varying = GXP_VARYING_POSITION;
        b.components = static_cast<uint8_t>(n);
        GxpValue v{};
        v.kind = GXP_VALUE_OUTPUT;
        v.binding = static_cast<uint32_t>(bindings.size());
        bindings.push_back(b);
        v.argument_count = 1;
        for (v.component = 0; v.component < n; ++v.component) {
            v.arguments[0] = ids[v.component];
            append(v);
        }
    }

    std::string render() const {
        auto copy = nodes;
        std::ostringstream out;
        auto previous = std::cout.rdbuf(out.rdbuf());
        bool ok = print_pseudocode({}, copy, bindings);
        std::cout.rdbuf(previous);
        return ok ? out.str() : "";
    }
};

int matrix(unsigned n) {
    Graph g;
    auto a = g.input("left", n, n);
    auto b = g.input("right", n, n);
    auto x = g.input("point", 1, n);
    uint32_t cells[4][4]{}, result[4]{};
    GxpValue d{};
    d.kind = GXP_VALUE_OPERATION;
    d.opcode = n == 4 ? GXP_OP_VDP4 : GXP_OP_VDP3;
    d.argument_count = static_cast<uint8_t>(2 * n);
    for (unsigned c = 0; c < n; ++c) {
        for (unsigned r = n; r-- > 0;) {
            for (unsigned k = 0; k < n; ++k) {
                d.arguments[k] = a + r * n + k;
                d.arguments[n + k] = b + k * n + c;
            }
            cells[r][c] = g.append(d);
        }
    }
    for (unsigned r = 0; r < n; ++r) {
        for (unsigned k = 0; k < n; ++k) {
            d.arguments[k] = x + k;
            d.arguments[n + k] = cells[r][k];
        }
        result[r] = g.append(d);
    }
    g.output(result, n);
    auto text = g.render();
    CHECK(text.find("m1 = mul(left, right)") != std::string::npos);
    CHECK(text.find("out.POSITION = mul(m1, point)") != std::string::npos);
    CHECK(text.find("dot(") == std::string::npos);
    auto broken = g;
    broken.nodes[cells[1][1] - 1].arguments[n] = b;
    CHECK(broken.render().find("mul(left, right)") == std::string::npos);
    g.nodes.back().arguments[0] = 0;
    text = g.render();
    CHECK(text.find("mul(left, right)") == std::string::npos);
    CHECK(text.find("dot(") != std::string::npos && text.find("?") != std::string::npos);
    return 0;
}
} // namespace

int main() {
    CHECK(matrix(3) == 0 && matrix(4) == 0);
    Graph g;
    auto x = g.input("point", 1, 3);
    GxpValue v{};
    v.kind = GXP_VALUE_OPERATION;
    v.opcode = GXP_OP_VADD;
    v.argument_count = 2;
    v.arguments[0] = x;
    v.arguments[1] = x + 1;
    auto a = g.append(v);
    auto b = g.append(v);
    v.opcode = GXP_OP_VMUL;
    v.arguments[0] = a;
    v.arguments[1] = b;
    auto y = g.append(v);
    g.output(&y, 1);
    auto text = g.render();
    CHECK(text.find("float v1 = point.x + point.y;") != std::string::npos);
    CHECK(text.find("out.POSITION = (v1 * v1);") != std::string::npos);
    return 0;
}
