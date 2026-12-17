#pragma once
#include <gxp.h>
#include <string_view>

bool compile_cg(std::string_view source, const char* input, GxpStage stage, const char* output);
