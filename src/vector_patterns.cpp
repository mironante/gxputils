#include "math_patterns.hpp"
#include "listing.hpp"
#include <algorithm>
#include <string_view>

namespace listing {
namespace {
// A compiler may reverse the factors of a single lane. Align a common
// operand before testing for scalar broadcasts or following vector inputs.
void align_broadcast(VectorOp& op) {
    auto& a = op.operands[0];
    auto& b = op.operands[1];
    for (auto shared : {a[0], b[0]}) {
        bool common = true;
        for (unsigned i = 1; i < op.width; ++i)
            if (a[i] != shared && b[i] != shared) common = false;
        if (!common) continue;
        auto& broadcast = a[0] == shared ? a : b;
        for (unsigned i = 1; i < op.width; ++i)
            if (broadcast[i] != shared) std::swap(a[i], b[i]);
        return;
    }
}
} // namespace

// Recover vector order from the consumer, independently of instruction
// boundaries. Schedule at the last definition, before any use of a lane.
std::map<uint32_t, VectorOp> vector_operations(const std::vector<GxpValue>& nodes,
    const std::map<uint32_t, Call>& calls, const std::vector<bool>& live,
    const std::vector<uint32_t>& consumer, std::vector<uint32_t>& owner) {
    std::map<uint32_t, VectorOp> plan;
    std::vector<Lanes> pending;
    for (uint32_t id = 1; id <= nodes.size(); ++id) {
        if (!live[id]) continue;
        const auto& v = nodes[id - 1];
        if (v.kind == GXP_VALUE_OUTPUT && !v.component) {
            Lanes args{};
            for (unsigned k = 0; k < 4 && id - 1 + k < nodes.size(); ++k) {
                const auto& lane = nodes[id - 1 + k];
                if (lane.kind != v.kind || lane.binding != v.binding || lane.component != k) break;
                args[k] = lane.arguments[0];
            }
            pending.push_back(args);
        } else if (v.argument_count == 6 || v.argument_count == 8) {
            unsigned n = v.argument_count / 2;
            for (unsigned offset : {0u, n}) {
                Lanes args{};
                std::copy_n(v.arguments + offset, n, args.begin());
                pending.push_back(args);
            }
        } else if (owner[id] == id) {
            const auto& call = calls.at(id);
            if (call.width > 1) {
                pending.push_back(call.left);
                if (call.right[0]) pending.push_back(call.right);
            }
        }
    }

    while (!pending.empty()) {
        auto ids = pending.back();
        pending.pop_back();
        unsigned width = 4;
        while (width && !ids[width - 1]) --width;
        if (width < 2 || !ids[0]) continue;
        auto last = *std::max_element(ids.begin(), ids.end());
        const auto& first = nodes[ids[0] - 1];
        std::string_view fn = expression(first);
        if (fn != "add" && fn != "mul" && fn != "mad" && fn != "min" && fn != "max") continue;
        VectorOp op{width, ids};
        bool valid = true;
        for (unsigned k = 0; k < width; ++k) {
            auto id = ids[k];
            if (!id || !live[id] || owner[id] || consumer[id] == UINT32_MAX ||
                consumer[id] <= last || std::find(ids.begin(), ids.begin() + k, id) != ids.begin() + k) {
                valid = false;
                break;
            }
            const auto& v = nodes[id - 1];
            if (v.kind != GXP_VALUE_OPERATION || v.format != GXP_FMT_F32 ||
                v.stream != first.stream || v.argument_count != (fn == "mad" ? 3 : 2) ||
                expression(v) != fn) {
                valid = false;
                break;
            }
            for (unsigned j = 0; j < v.argument_count; ++j) {
                auto arg = v.arguments[j];
                if (!arg || nodes[arg - 1].format != v.format) valid = false;
                op.operands[j][k] = arg;
            }
        }
        if (!valid) continue;
        if (fn == "mul" || fn == "add" || fn == "mad") align_broadcast(op);
        for (unsigned k = 0; k < width; ++k) owner[ids[k]] = last;
        plan.emplace(last, op);
        for (unsigned j = 0; j < first.argument_count; ++j)
            pending.push_back(op.operands[j]);
    }
    return plan;
}
} // namespace listing
