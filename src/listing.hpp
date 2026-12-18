#pragma once
#include <gxp.h>
#include <string>
#include <vector>

std::string varying_name(const GxpBinding& b);
const char* expression(const GxpValue& v);
bool print_pseudocode(const GxpProgram& program, std::vector<GxpValue>& nodes,
                      const std::vector<GxpBinding>& resources);
bool structured_cg(const GxpProgram& program, const std::vector<GxpValue>& nodes,
                   const std::vector<GxpBinding>& resources, std::string& source, std::string& error);
bool decompile_cg(const GxpProgram& program, std::vector<GxpValue>& nodes,
                  const std::vector<GxpBinding>& resources, std::string& source, std::string& error);
