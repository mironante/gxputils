#pragma once
#include <gxp.h>
#include <string>
#include <string_view>

bool compile_shader(std::string_view source, const char* input, GxpStage stage, const char* output, bool sdk_header = false);

bool export_shader(const std::string& cg, GxpStage stage, std::string_view target, const char* output);
