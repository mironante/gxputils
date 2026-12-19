#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace gxpu {
using Module = std::vector<std::uint32_t>;
Module glsl_module(std::string_view source, bool fragment);
std::string extended_module_source(const Module& words, bool fragment);
Module read_module(std::string_view bytes, bool fragment);
std::string export_glsl(const std::string& cg, bool fragment);
}
