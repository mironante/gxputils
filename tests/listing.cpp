#include "listing.hpp"
#include <algorithm>
#include <initializer_list>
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

    uint32_t op(GxpOpcode opcode, std::initializer_list<uint32_t> args) {
        GxpValue v{};
        v.kind = GXP_VALUE_OPERATION;
        v.opcode = opcode;
        v.argument_count = static_cast<uint8_t>(args.size());
        std::copy(args.begin(), args.end(), v.arguments);
        return append(v);
    }

    uint32_t literal(float value) {
        GxpValue v{};
        v.kind = GXP_VALUE_CONSTANT;
        v.constant = value;
        return append(v);
    }

    uint32_t negative(uint32_t id) {
        GxpValue v{};
        v.kind = GXP_VALUE_NEGATE;
        v.argument_count = 1;
        v.arguments[0] = id;
        return append(v);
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
        b.kind = GXP_BIND_OUTPUT;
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

    bool fragment(std::string& source, std::string& error) const {
        auto copy = nodes;
        auto resources = bindings;
        resources.back().varying = GXP_VARYING_COLOR;
        GxpProgram program{};
        program.stage = GXP_STAGE_FRAGMENT;
        return decompile_cg(program, copy, resources, source, error);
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
    CHECK(text.find("matrixProduct = mul(left, right)") != std::string::npos);
    CHECK(text.find("out.POSITION = mul(matrixProduct, point)") != std::string::npos);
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
int split_vectors() {
    Graph g;
    auto x = g.input("color", 1, 3);
    auto s = g.input("scale", 1, 1);
    auto y = g.input("bias", 1, 3);
    auto zero = g.literal(0);
    auto one = g.literal(1);
    uint32_t mul[3], sum[3];
    mul[2] = g.op(GXP_OP_FMUL, {x+2, s});
    mul[0] = g.op(GXP_OP_VMAD3, {s, x, zero});
    mul[1] = g.op(GXP_OP_VMAD3, {s, x+1, zero});
    sum[1] = g.op(GXP_OP_VADD, {mul[1], y+1});
    sum[0] = g.op(GXP_OP_FMAD, {one, mul[0], y});
    sum[2] = g.op(GXP_OP_FADD, {mul[2], y+2});
    for (auto id : mul) g.nodes[id-1].instruction = id;
    for (auto id : sum) g.nodes[id-1].instruction = id;
    g.output(sum, 3);
    g.bindings.back().varying = GXP_VARYING_COLOR;
    g.bindings.back().components = 4;
    auto text = g.render();
    CHECK(text.find("float3 product = scale * color;") != std::string::npos);
    CHECK(text.find("out.COLOR0.xyz = product + bias;") != std::string::npos);
    CHECK(text.find("Partial") == std::string::npos);
    auto mixed = g;
    mixed.nodes[sum[1]-1].opcode = GXP_OP_VMIN;
    text = mixed.render();
    CHECK(text.find("min(") != std::string::npos && text.find("product + bias") == std::string::npos);
    auto hole = g;
    hole.nodes[hole.nodes.size()-2].arguments[0] = 0;
    text = hole.render();
    CHECK(text.find("?") != std::string::npos && text.find("Partial") != std::string::npos);
    // A shared result must stay available to its other consumer.
    g.output(&mul[0], 1);
    text = g.render();
    CHECK(text.find("out.POSITION = product;") != std::string::npos);
    CHECK(text.find("float3 product = scale * color;") == std::string::npos);
    return 0;
}

int functions() {
    Graph g;
    auto x = g.input("normal", 1, 3);
    auto y = g.input("incident", 1, 3);
    auto zero = g.literal(0);
    auto square = g.op(GXP_OP_VDP3, {x,x+1,x+2,x,x+1,x+2});
    auto scale = g.op(GXP_OP_VRSQ, {square});
    uint32_t unit[3], reflected[3];
    for (unsigned i = 0; i < 3; ++i) unit[i] = g.op(GXP_OP_VMAD, {scale, x+i, zero});
    auto dot = g.op(GXP_OP_VDP3, {y,y+1,y+2,unit[0],unit[1],unit[2]});
    auto two = g.literal(2);
    auto factor = g.op(GXP_OP_VMUL, {two, dot});
    for (unsigned i = 0; i < 3; ++i)
        reflected[i] = g.op(GXP_OP_VMAD, {factor, g.negative(unit[i]), y+i});
    g.output(reflected, 3);
    auto text = g.render();
    CHECK(text.find("unitNormal = normalize(normal)") != std::string::npos);
    CHECK(text.find("reflect(incident, unitNormal)") != std::string::npos);
    CHECK(text.find("rsqrt(") == std::string::npos);
    auto broken = g;
    broken.nodes[square-1].arguments[5] = y;
    CHECK(broken.render().find("normalize(") == std::string::npos);
    broken = g;
    broken.nodes[reflected[1]-1].arguments[2] = y;
    CHECK(broken.render().find("reflect(") == std::string::npos);
    g.nodes[two-1].constant = -2;
    CHECK(g.render().find("reflect(") == std::string::npos);

    Graph p;
    auto base = p.input("power", 1, 1);
    auto exponent = p.input("exponent", 1, 1);
    auto bias = p.literal(0);
    auto log = p.op(GXP_OP_FLOG, {base});
    auto product = p.op(GXP_OP_FMAD, {exponent, log, bias});
    auto power = p.op(GXP_OP_FEXP, {product});
    uint32_t outputs[] = {power, log};
    p.output(outputs, 2);
    text = p.render();
    CHECK(text.find("power2 = pow(power, exponent)") != std::string::npos);
    CHECK(text.find("log2(power)") != std::string::npos);
    p.nodes[bias-1].constant = 1;
    CHECK(p.render().find("pow(") == std::string::npos);
    return 0;
}

int inverse_element() {
    Graph g;
    auto m = g.input("basis", 3, 3);
    auto minor = [&](unsigned i, unsigned j) {
        auto a = g.op(GXP_OP_VMUL, {m+3+i,m+6+j});
        return g.op(GXP_OP_VMAD, {g.negative(m+3+j),m+6+i,a});
    };
    auto a = minor(1,2);
    auto b = minor(2,0);
    auto c = minor(0,1);
    auto det = g.op(GXP_OP_VDP3, {m,m+1,m+2,a,b,c});
    auto reciprocal = g.op(GXP_OP_VRCP, {det});
    auto cell = g.op(GXP_OP_VMUL, {reciprocal,b});
    g.output(&cell, 1);
    auto text = g.render();
    CHECK(text.find("inverse(basis)") != std::string::npos);
    CHECK(text.find("inverseMatrix[1].x") != std::string::npos);
    std::string source, error;
    CHECK(g.fragment(source, error));
    CHECK(source.find("uniform float3x3 basis;") != std::string::npos);
    CHECK(source.find("float3x3 gxpInverse3(float3x3 m)") != std::string::npos);
    CHECK(source.find("float3x3 cofactors = float3x3(") != std::string::npos);
    CHECK(source.find("-determinant(float2x2(m[1].xz, m[2].xz))") != std::string::npos);
    CHECK(source.find("return transpose(cofactors) * (1.0 / determinant(m));") != std::string::npos);
    CHECK(source.find("return inverseMatrix[1].x;") != std::string::npos);
    auto broken = g;
    broken.nodes[det-1].arguments[4] = a;
    CHECK(broken.render().find("inverse(") == std::string::npos);
    // Keep the determinant intact and reverse only the numerator sign.
    g.nodes.pop_back();
    auto wrong = g.op(GXP_OP_VMUL, {reciprocal, g.negative(b)});
    g.output(&wrong, 1);
    CHECK(g.render().find("inverse(") == std::string::npos);
    return 0;
}
int cg_vertex_products() {
    Graph g;
    auto position = g.input("clip", 1, 4);
    auto direction = g.input("inputVec", 1, 4);
    auto basis = g.input("basis", 4, 4);
    auto color = g.input("tint", 1, 3);
    auto scale = g.input("gain", 1, 1);
    auto exponent = g.input("exponent", 1, 1);
    auto log = g.op(GXP_OP_FLOG, {scale});
    auto power = g.op(GXP_OP_FEXP, {g.op(GXP_OP_FMUL, {log, exponent})});
    uint32_t scaled[3], lit[3], transformed[3];
    for (unsigned i = 0; i < 3; ++i) scaled[i] = g.op(GXP_OP_VMUL, {color+i, scale});
    for (unsigned i = 0; i < 3; ++i) lit[i] = g.op(GXP_OP_VMUL, {power, scaled[i]});
    for (unsigned i = 0; i < 3; ++i) {
        auto row = basis + 4*i;
        transformed[i] = g.op(GXP_OP_VDP4, {row,row+1,row+2,row+3,
                                            direction,direction+1,direction+2,direction+3});
    }
    uint32_t pos[] = {position, position+1, position+2, position+3};
    g.output(pos, 4);
    g.output(transformed, 3);
    g.bindings.back().varying = GXP_VARYING_COLOR;
    g.output(lit, 3);
    g.bindings.back().varying = GXP_VARYING_COLOR;
    g.bindings.back().varying_index = 1;
    std::string source, error;
    auto nodes = g.nodes;
    CHECK(decompile_cg({}, nodes, g.bindings, source, error));
    CHECK(source.find("float3(mul(basis, inputVec))") != std::string::npos);
    CHECK(source.find("OUT.COLOR1 = power * gain * tint;") != std::string::npos);
    CHECK(source.find("OUT.POSITION = ") < source.find("OUT.COLOR1 = "));
    CHECK(source.find("OUT.COLOR1 = ") < source.find("OUT.COLOR0 = "));

    // A shared intermediate must still be defined for the second use.
    g.output(scaled, 3);
    g.bindings.back().varying = GXP_VARYING_TEXCOORD;
    CHECK(decompile_cg({}, g.nodes, g.bindings, source, error));
    CHECK(source.find("power * gain * tint") == std::string::npos);
    CHECK(source.find("OUT.TEXCOORD0 = ") != std::string::npos);
    return 0;
}

int cg_interfaces() {
    Graph g;
    auto x = g.input("return", 1, 1);
    auto y = g.input("return", 1, 1);
    auto z = g.input("a;\n#error", 1, 1);
    uint32_t ids[]{x,y,z};
    g.output(ids, 3);
    std::string source, error;
    CHECK(g.fragment(source, error));
    CHECK(source.find("float3(return_2, return_3, a___error)") != std::string::npos);
    CHECK(source.find('#') == std::string::npos);
    g.nodes.back().arguments[0] = 0;
    CHECK(!g.fragment(source, error) && source.empty());
    CHECK(error.find("COLOR0.z") != std::string::npos);

    Graph vertex;
    auto pos = vertex.input("coord", 1, 4);
    vertex.bindings.front().parameter.category = GXP_CATEGORY_ATTRIBUTE;
    uint32_t position[] = {pos, pos+1, pos+2, pos+3};
    vertex.output(position, 4);
    auto copy = vertex.nodes;
    CHECK(decompile_cg({}, copy, vertex.bindings, source, error));
    CHECK(source.find("main(float4 coord)") != std::string::npos);
    vertex.bindings.front().parameter.semantic = 1;
    CHECK(decompile_cg({}, vertex.nodes, vertex.bindings, source, error));
    CHECK(source.find("main(float4 coord : ATTR0)") != std::string::npos);

    Graph flat;
    auto gain = flat.input("gain", 1, 1);
    auto varying = flat.input("varying", 1, 1);
    flat.bindings.back().kind = GXP_BIND_INPUT;
    flat.bindings.back().varying = GXP_VARYING_COLOR;
    auto product = flat.op(GXP_OP_VMUL, {gain, varying});
    flat.output(&product, 1);
    CHECK(flat.fragment(source, error));
    CHECK(source.find("main(float COLOR0 : COLOR0)") != std::string::npos);
    CHECK(source.find("gain * COLOR0") != std::string::npos);
    flat.bindings.front().parameter.name = "COLOR0";
    CHECK(flat.fragment(source, error));
    CHECK(source.find("COLOR0 * IN.COLOR0") != std::string::npos);

    Graph texture;
    GxpBinding sampler{};
    sampler.kind = GXP_BIND_PARAMETER;
    sampler.parameter.category = GXP_CATEGORY_SAMPLER;
    sampler.parameter.name = "diffuseMap";
    sampler.parameter.array_size = 1;
    sampler.resource = 2;
    texture.bindings.push_back(sampler);
    auto texel = texture.input("query", 1, 4);
    auto& query = texture.bindings.back();
    query.kind = GXP_BIND_TEXTURE_QUERY;
    query.resource = 2;
    query.varying = GXP_VARYING_TEXCOORD;
    query.varying_index = 1;
    uint32_t color[]{texel,texel+1,texel+2,texel+3};
    texture.output(color, 4);
    CHECK(texture.fragment(source, error));
    CHECK(source.find("uniform sampler2D diffuseMap : TEXUNIT2;") != std::string::npos);
    CHECK(source.find("float2 TEXCOORD1 : TEXCOORD1;") != std::string::npos);
    CHECK(source.find("return tex2D(diffuseMap, IN.TEXCOORD1.xy);") != std::string::npos);
    texture.bindings[0].cube = 1;
    CHECK(!texture.fragment(source, error) && source.empty());
    texture.bindings[0].resource = 1;
    CHECK(!texture.fragment(source, error) && source.empty());
    return 0;
}
} // namespace

int main() {
    CHECK(cg_interfaces() == 0);
    CHECK(cg_vertex_products() == 0);
    CHECK(split_vectors() == 0);
    CHECK(matrix(3) == 0 && matrix(4) == 0);
    CHECK(functions() == 0 && inverse_element() == 0);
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
    CHECK(text.find("float sum = point.x + point.y;") != std::string::npos);
    CHECK(text.find("out.POSITION = (sum * sum);") != std::string::npos);
    return 0;
}
