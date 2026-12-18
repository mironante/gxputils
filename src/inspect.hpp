#pragma once
#include <gxp.h>

bool print_json(const GxpProgram& program);

bool print_ssa(GxpBytes code, GxpStream stream);

bool print_ir(GxpBytes code, GxpStream stream);
