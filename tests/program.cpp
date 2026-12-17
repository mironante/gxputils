#include <gxp/program.hpp>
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
    using gxp::Category;
    using gxp::Stage;
    struct Sample {
        const char* file;
        Stage stage;
        unsigned count, primary, secondary;
        Category first;
        const char* name;
    };
    constexpr Sample generated[] = {
        {nullptr, Stage::vertex, 1, 1, 1, Category::attribute, "testTint"},
        {nullptr, Stage::fragment, 1, 1, 0, Category::uniform, "testTint"}
    };
    constexpr Sample local[] = {
        {"clear_f.gxp", Stage::fragment, 1, 2, 0, Category::uniform, "u_clear_color"},
        {"clear_v.gxp", Stage::vertex, 1, 4, 0, Category::attribute, "position"},
        {"fragmentShader.gxp", Stage::fragment, 1, 6, 0, Category::sampler, "textureSampler"},
        {"vertexShader.gxp", Stage::vertex, 10, 74, 53, Category::attribute, "IN.position"}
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
            data = synthetic(s.stage == Stage::fragment);
            if (s.stage == Stage::fragment) {
                std::ofstream out("synthetic.gxp", std::ios::binary);
                out.write(reinterpret_cast<const char*>(data.data()), data.size());
                out.close();
                CHECK(out);
            }
        }
        gxp::Program p;
        CHECK(p.parse(data).empty());
        CHECK(p.stage() == s.stage);
        CHECK(p.parameter_count() == s.count);
        CHECK(p.primary().size() == s.primary * 8);
        CHECK(p.secondary().size() == s.secondary * 8);
        CHECK(p.parameter(0)->category == s.first);
        CHECK(p.parameter(0)->name == s.name);
        CHECK(!p.parameter(s.count));
        if (s.count == 10) {
            CHECK(p.parameter(3)->array_size == 4);
            CHECK(p.parameter(9)->name == "reflectivity");
            CHECK(p.parameter(9)->resource_index == 56);
        }
        const auto length = p.bytes().size();
        CHECK(p.parse(gxp::Bytes(data).first(length)).empty());
        for (std::size_t i = 0; i < length; ++i) {
            CHECK(!p.parse(gxp::Bytes(data).first(i)).empty());
            CHECK(p.bytes().empty() && !p.parameter(0));
        }
        for (int field : {0, 4, 8, 0x24, 0x28, 0x3c, 0x40, 0x44}) {
            auto bad = data;
            bad[field == 4 ? 4 : field + 3] = 0xff;
            CHECK(!p.parse(bad).empty());
        }
        auto invalid_name = data;
        const auto table = 0x28 + data[0x28] + (data[0x29] << 8);
        invalid_name[table + 3] = 0xff;
        CHECK(!p.parse(invalid_name).empty());
        if (s.secondary) {
            auto bad = data;
            bad[0x4c]++;
            CHECK(!p.parse(bad).empty());
        }
        data[length - 1] = 'X';
        CHECK(!p.parse(data).empty());
    }
}
