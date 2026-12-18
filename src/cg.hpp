#pragma once
#include <gxp.h>
#include <set>
#include <string>
#include <vector>

namespace cg {
// Own rewritten identifiers for the duration of a single render. The
// original reflection records and their borrowed strings stay untouched.
struct Interface {
    std::vector<GxpBinding> bindings;
    std::set<uint32_t> matrices;
    std::set<unsigned> inverses;
    std::string error;

    bool prepare(const GxpProgram& program, const std::vector<GxpValue>& nodes,
                 const std::vector<GxpBinding>& resources);
    std::string source(const std::string& body) const;
    std::string input_name(const std::string& semantic) const {
        return inputs.empty() ? semantic : "IN." + semantic;
    }
private:
    bool vertex = false;
    std::vector<std::string> names;
    std::vector<unsigned> widths;
    std::string inputs, parameters, outputs, result;
};
} // namespace cg
