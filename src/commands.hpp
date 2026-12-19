#pragma once
#include <gxp.h>
#include <string>
#include <string_view>

// The parsed views borrow data until this object is destroyed or read again.
struct ShaderFile {
    std::string data;
    GxpProgram program{};
    bool read(const char* path);
    bool parse(const char* path);
};

int usage_error();
int compare_command(int argc, char** argv);
int batch_command(int argc, char** argv);
bool decompile_file(const GxpProgram& program, std::string_view target, const char* output);
