#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace gxpu {
bool lower(bool fragment, const std::vector<uint32_t> &words,
           std::vector<uint8_t> &binary, std::string &reason);
}
