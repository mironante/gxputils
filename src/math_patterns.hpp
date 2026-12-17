#pragma once
#include <gxp.h>
#include <array>
#include <map>
#include <vector>

namespace listing {
using Lanes = std::array<uint32_t, 4>;
enum class Function { Normalize, Reflect, Power, InverseElement };

struct Call {
    Function function;
    unsigned width = 1;
    Lanes left{}, right{}, results{};
    uint32_t binding = 0;
    unsigned row = 0, column = 0;
    bool negateLeft = false;
};

std::map<uint32_t, Call> recognize(const std::vector<GxpValue>& nodes,
                                  const std::vector<GxpBinding>& resources);
} // namespace listing
