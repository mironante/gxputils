#pragma once
#include <gxp.h>

bool print_json(const GxpProgram& program);

bool print_ir(GxpBytes code, GxpStream stream);
