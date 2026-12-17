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

struct VectorOp {
    unsigned width;
    Lanes results;
    std::array<Lanes, 3> operands{};
};

std::map<uint32_t, VectorOp> vector_operations(const std::vector<GxpValue>& nodes,
    const std::map<uint32_t, Call>& calls, const std::vector<bool>& live,
    const std::vector<uint32_t>& consumer, std::vector<uint32_t>& owner);
} // namespace listing
