#include <gxp.h>
#include <cstdint>
#include <span>
#include <string_view>
#include <algorithm>
#include <fstream>
#include <iostream>
#include <iterator>
#include <vector>

#define CHECK(expr) do { if (!(expr)) { std::cerr << __LINE__ << ": " #expr "\n"; return 1; } } while (false)

// Minimal metadata for parser tests. Instruction slots contain zeroes.
std::vector<std::uint8_t> synthetic(bool fragment) {
    constexpr std::string_view name = "testTint";
    std::vector<std::uint8_t> bytes(0xc0 + name.size() + 1);
    bytes[0] = 'G';
    bytes[1] = 'X';
    bytes[2] = 'P';
    bytes[4] = 1;
    bytes[5] = 5;
    bytes[8] = static_cast<std::uint8_t>(bytes.size());
    bytes[0x14] = fragment;
    bytes[0x24] = 1;
    bytes[0x28] = 0xb0 - 0x28;
    bytes[0x3c] = 1;
    bytes[0x40] = 0xa0 - 0x40;
    if (!fragment) {
        bytes[0x44] = 1;
        bytes[0x48] = 0xa8 - 0x48;
        bytes[0x4c] = 0xb0 - 0x4c;
    }
    bytes[0xb0] = 16;
    bytes[0xb4] = fragment ? 1 : 0;
    bytes[0xb5] = 4;
    bytes[0xb8] = 1;
    std::copy(name.begin(), name.end(), bytes.begin() + 0xc0);
    return bytes;
}

int main(int argc, char** argv) {
    struct Sample {
        const char* file;
        GxpStage stage;
        unsigned count, primary, secondary;
        GxpCategory first;
        const char* name;
    };
    constexpr Sample generated[] = {
        {nullptr, GXP_STAGE_VERTEX, 1, 1, 1, GXP_CATEGORY_ATTRIBUTE, "testTint"},
        {nullptr, GXP_STAGE_FRAGMENT, 1, 1, 0, GXP_CATEGORY_UNIFORM, "testTint"}
    };
    constexpr Sample local[] = {
        {"clear_f.gxp", GXP_STAGE_FRAGMENT, 1, 2, 0, GXP_CATEGORY_UNIFORM, "u_clear_color"},
        {"clear_v.gxp", GXP_STAGE_VERTEX, 1, 4, 0, GXP_CATEGORY_ATTRIBUTE, "position"},
        {"fragmentShader.gxp", GXP_STAGE_FRAGMENT, 1, 6, 0, GXP_CATEGORY_SAMPLER, "textureSampler"},
        {"vertexShader.gxp", GXP_STAGE_VERTEX, 10, 74, 53, GXP_CATEGORY_ATTRIBUTE, "IN.position"}
    };
    const bool use_local = argc == 2 && std::string_view(argv[1]) == "--local";
    const auto cases = use_local ? std::span<const Sample>(local) : std::span<const Sample>(generated);
    for (auto s : cases) {
        std::vector<std::uint8_t> data;
        if (s.file) {
            std::ifstream file(s.file, std::ios::binary);
            CHECK(file);
            data.assign(std::istreambuf_iterator<char>(file), {});
        } else {
            data = synthetic(s.stage == GXP_STAGE_FRAGMENT);
            if (s.stage == GXP_STAGE_FRAGMENT) {
                std::ofstream out("synthetic.gxp", std::ios::binary);
                out.write(reinterpret_cast<const char*>(data.data()), data.size());
                out.close();
                CHECK(out);
                auto bindings = data;
                bindings[0x90] = 1;
                bindings[0x94] = static_cast<std::uint8_t>(bindings.size() - 0x94);
                bindings.insert(bindings.end(), {0, 0, 0, 0, 8, 0, 4, 0});
                bindings[8] += 8;
                std::ofstream resources("bindings.gxp", std::ios::binary);
                resources.write(reinterpret_cast<const char*>(bindings.data()), bindings.size());
                resources.close();
                CHECK(resources);
                // Four F32 uniforms in sa8..sa11, converted into two packed PA words.
                auto values = bindings;
                values[0x2c] = static_cast<std::uint8_t>(values.size() - 0x2c);
                values.resize(values.size() + 20);
                values[8] += 20;
                values[values.size() - 10] = 1;
                values[values.size() - 9] = 4;
                const std::uint64_t pack = (8ULL << 59) | (6ULL << 41) | (5ULL << 38) |
                    (15ULL << 34) | (2ULL << 32) | (3ULL << 30) | (3ULL << 28) |
                    (3ULL << 19) | (1ULL << 16) | (2ULL << 14) | (4ULL << 8) | (5ULL << 1);
                for (unsigned i = 0; i < 8; ++i) values[0xa0 + i] = static_cast<std::uint8_t>(pack >> (8 * i));
                std::ofstream graph_values("values.gxp", std::ios::binary);
                graph_values.write(reinterpret_cast<const char*>(values.data()), values.size());
                graph_values.close();
                CHECK(graph_values);
                auto repeated = data;
                // VDP3 r0.x with one external repeat.
                repeated[0xa4] = 0x80;
                repeated[0xa5] = 0x10;
                repeated[0xa7] = 0x18;
                std::ofstream trace("repeated.gxp", std::ios::binary);
                trace.write(reinterpret_cast<const char*>(repeated.data()), repeated.size());
                trace.close();
                CHECK(trace);
                // Two VMAD2 instructions and a relative branch back two words.
                auto flow = data;
                flow[0x3c] = 3;
                flow[0x28] += 8;
                flow.insert(flow.begin() + 0xb0, 8, 0);
                flow[8] += 8;
                flow[0xa4] = 0x80;
                flow[0xac] = 0x80;
                flow[0xb0] = 0xfe;
                flow[0xb1] = 0xff;
                flow[0xb2] = 0x0f;
                flow[0xb4] = 0x40;
                flow[0xb7] = 0xf8;
                std::ofstream graph("flow.gxp", std::ios::binary);
                graph.write(reinterpret_cast<const char*>(flow.data()), flow.size());
                graph.close();
                CHECK(graph);
                // Jump from the first VMAD2 to the second, skipping one word.
                std::fill(flow.begin() + 0xa8, flow.begin() + 0xb8, 0);
                flow[0x3c] = 4;
                flow[0x28] += 8;
                flow.insert(flow.begin() + 0xb8, 8, 0);
                flow[8] += 8;
                flow[0xa8] = 3;
                flow[0xaf] = 0xf8;
                flow[0xbc] = 0x80;
                std::ofstream deps("dependencies.gxp", std::ios::binary);
                deps.write(reinterpret_cast<const char*>(flow.data()), flow.size());
                deps.close();
                CHECK(deps);
            } else {
                auto vertex = data;
                vertex[0x44] = 0;
                vertex[0xb6] = 11; // POSITION
                vertex[0x2c] = static_cast<std::uint8_t>(vertex.size() - 0x2c);
                vertex.resize(vertex.size() + 28);
                vertex[8] += 28;
                // VMOV F32 o0.xyzw, pa0.xyzw
                const auto mov = (7ULL << 59) | (5ULL << 40) | (4ULL << 35) |
                                 (1ULL << 32) | (2ULL << 30) | (15ULL << 24);
                for (unsigned i = 0; i < 8; ++i) vertex[0xa0+i] = static_cast<std::uint8_t>(mov >> (8*i));
                std::ofstream shader("passthrough.gxp", std::ios::binary);
                shader.write(reinterpret_cast<const char*>(vertex.data()), vertex.size());
                shader.close();
                CHECK(shader);
            }
        }
        GxpProgram p{};
        GxpParameter param{};
        CHECK(gxp_parse(&p, data.data(), data.size()) == GXP_SUCCESS);
        CHECK(p.stage == s.stage);
        CHECK(p.parameter_count == s.count);
        CHECK(p.primary.size == s.primary * 8);
        CHECK(p.secondary.size == s.secondary * 8);
        std::vector<GxpBinding> resources;
        CHECK(gxp_visit_bindings(&p, [](const GxpBinding* b, void* ctx) {
            static_cast<std::vector<GxpBinding>*>(ctx)->push_back(*b);
        }, &resources) == GXP_SUCCESS);
        CHECK(resources.size() >= s.count);
        std::size_t node_count = 0;
        CHECK(gxp_reconstruct(&p, nullptr, 0, &node_count) == GXP_SUCCESS);
        std::vector<GxpValue> nodes(node_count);
        CHECK(gxp_reconstruct(&p, nodes.data(), nodes.size(), &node_count) == GXP_SUCCESS);
        CHECK(node_count == nodes.size());
        unsigned outputs = 0, unknown = 0;
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            const auto& v = nodes[i];
            CHECK(v.argument_count <= 8);
            for (unsigned j = 0; j < v.argument_count; ++j) CHECK(v.arguments[j] <= i);
            if (v.kind == GXP_VALUE_INPUT || v.kind == GXP_VALUE_OUTPUT) CHECK(v.binding < resources.size());
            if (v.kind != GXP_VALUE_OUTPUT) continue;
            ++outputs;
            if (!v.arguments[0]) { ++unknown; continue; }
            const auto& expr = nodes[v.arguments[0] - 1];
            if (s.first == GXP_CATEGORY_UNIFORM) {
                CHECK(expr.opcode == GXP_OP_VPCK && expr.format == GXP_FMT_F16 && expr.arguments[0]);
                const auto& input = nodes[expr.arguments[0] - 1];
                CHECK(input.kind == GXP_VALUE_INPUT && input.component == v.component);
            } else if (s.first == GXP_CATEGORY_ATTRIBUTE && s.count == 1) {
                CHECK(expr.opcode == GXP_OP_VMUL && expr.arguments[0] && expr.arguments[1]);
                const auto& lhs = nodes[expr.arguments[0] - 1];
                const auto& rhs = nodes[expr.arguments[1] - 1];
                CHECK(rhs.kind == GXP_VALUE_CONSTANT && rhs.constant == 1);
                if (v.component < 2) CHECK(lhs.kind == GXP_VALUE_INPUT && lhs.component == v.component);
                else CHECK(lhs.kind == GXP_VALUE_CONSTANT && lhs.constant == 1);
            } else if (s.first == GXP_CATEGORY_SAMPLER) {
                CHECK(expr.opcode == GXP_OP_VMAD2 && expr.arguments[0]);
                const auto& texel = nodes[expr.arguments[0] - 1];
                CHECK(texel.kind == GXP_VALUE_INPUT && texel.component == v.component);
                CHECK(resources[texel.binding].kind == GXP_BIND_TEXTURE_QUERY);
            }
        }
        if (use_local) {
            CHECK(outputs == (s.count == 10 ? 12u : 4u));
            CHECK(unknown == 0);
            CHECK(resources.back().kind == GXP_BIND_OUTPUT);
            if (s.first == GXP_CATEGORY_SAMPLER) {
                CHECK(resources.size() == 5 && resources[2].kind == GXP_BIND_TEXTURE_QUERY);
                CHECK(resources[2].resource == resources[0].resource && resources[2].first == 4);
            }
            if (s.count == 10) {
                CHECK(resources[3].words == 16 && resources[5].first == 32);
                CHECK(resources.back().varying == GXP_VARYING_TEXCOORD && resources.back().first == 12);
            }
        }
        for (auto stream : {GXP_PRIMARY, GXP_SECONDARY}) {
            auto code = stream == GXP_PRIMARY ? p.primary : p.secondary;
            std::vector<GxpBasicBlock> blocks(code.size / 8);
            std::size_t count = 0;
            CHECK(gxp_control_flow(code, stream, blocks.data(), blocks.size(), &count) == GXP_SUCCESS);
            CHECK(count == (code.size ? 1u : 0u));
            if (count) {
                CHECK(blocks[0].first == 0 && blocks[0].last + 1 == code.size / 8);
                CHECK(blocks[0].reachable && !blocks[0].incomplete);
            }
            for (std::size_t i = 0; i < code.size / 8; ++i) {
                GxpInstruction inst{};
                CHECK(gxp_disasm(code, stream, i, &inst) == GXP_SUCCESS);
                CHECK(inst.status == GXP_USSE_DECODED);
                CHECK(inst.operation_count == (std::string_view(inst.mnemonic) == "VDUAL" ? 2 : 1));
                for (unsigned j = 0; j < inst.operation_count; ++j)
                    CHECK(inst.operations[j].opcode != GXP_OP_UNKNOWN);
            }
        }
        CHECK(gxp_get_parameter(&p, 0, &param) == GXP_SUCCESS);
        CHECK(param.category == s.first);
        CHECK(std::string_view(param.name) == s.name);
        CHECK(gxp_get_parameter(&p, s.count, &param) == GXP_OUT_OF_RANGE);
        if (s.count == 10) {
            CHECK(gxp_get_parameter(&p, 3, &param) == GXP_SUCCESS);
            CHECK(param.array_size == 4);
            CHECK(gxp_get_parameter(&p, 9, &param) == GXP_SUCCESS);
            CHECK(std::string_view(param.name) == "reflectivity");
            CHECK(param.resource_index == 56);
        }
        const auto length = p.bytes.size;
        CHECK(gxp_parse(&p, data.data(), length) == GXP_SUCCESS);
        for (std::size_t i = 0; i < length; ++i) {
            CHECK(gxp_parse(&p, data.data(), i) != GXP_SUCCESS);
            CHECK(!p.bytes.size && !p.parameter_count);
        }
        for (int field : {0, 4, 8, 0x24, 0x28, 0x3c, 0x40, 0x44}) {
            auto bad = data;
            bad[field == 4 ? 4 : field + 3] = 0xff;
            CHECK(gxp_parse(&p, bad.data(), bad.size()) != GXP_SUCCESS);
        }
        auto invalid_name = data;
        const auto table = 0x28 + data[0x28] + (data[0x29] << 8);
        invalid_name[table + 3] = 0xff;
        CHECK(gxp_parse(&p, invalid_name.data(), invalid_name.size()) != GXP_SUCCESS);
        if (s.secondary) {
            auto bad = data;
            bad[0x4c]++;
            CHECK(gxp_parse(&p, bad.data(), bad.size()) != GXP_SUCCESS);
        }
        data[length - 1] = 'X';
        CHECK(gxp_parse(&p, data.data(), data.size()) != GXP_SUCCESS);
    }
}
