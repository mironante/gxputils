#include "cg.hpp"
#include "listing.hpp"
#include <algorithm>
#include <map>
#include <sstream>
#include <stdexcept>
#include <tuple>

namespace {
using std::string;
using std::to_string;
constexpr uint32_t none = UINT32_MAX;

void require(bool ok, const string& message) {
    if (!ok) throw std::runtime_error(message);
}

struct Block {
    std::vector<uint32_t> phis;
    std::vector<string> statements;
    string condition;
    bool emitted = false;
};

// Scalar SSA references stay distinct until the edge copies have been
// placed. This preserves simultaneous writes and loop-carried permutations.
struct Shader {
    const GxpProgram& program;
    cg::Interface iface;
    std::vector<GxpBasicBlock> blocks;
    std::vector<GxpRegion> regions;
    std::vector<GxpDependencyScratch> scratch;
    std::vector<Block> body;
    std::vector<GxpSsaNode> nodes;
    std::vector<GxpSsaEdge> edges;
    std::vector<GxpSsaRead> roots;
    std::vector<string> names;
    std::vector<bool> live;
    std::map<std::tuple<GxpBank,uint32_t,unsigned>, string> inputs;
    std::ostringstream out;
    unsigned depth = 1;

    explicit Shader(const GxpProgram& p) : program(p) {}
    void line(const string& s) { out << string(depth * 4, ' ') << s << '\n'; }
    const GxpSsaNode& node(uint32_t id) const { return nodes.at(id-1); }
    const GxpSsaEdge& edge(const GxpSsaNode& n, unsigned j) const {
        require(j < n.count, "missing SSA operand");
        return edges.at(n.first+j);
    }
    string type(const GxpSsaNode& n) const {
        if (n.bank == GXP_BANK_PREDICATE) return "bool";
        require(n.format == GXP_FMT_F16 || n.format == GXP_FMT_F32, "unsupported SSA scalar type");
        return n.format == GXP_FMT_F16 ? "half" : "float";
    }
    string arg(const GxpSsaNode& n, unsigned i) const { return names.at(edge(n,i).value); }
    string guard(const GxpSsaNode& n) const {
        require(n.condition != GXP_PRED_PN && n.count && node(edge(n,0).value).bank == GXP_BANK_PREDICATE,
                "unresolved predicate");
        return (n.condition >= GXP_PRED_NOT_P0 ? "!" : "") + arg(n,0);
    }

    void analyze(const std::vector<GxpValue>& values, const std::vector<GxpBinding>& bindings) {
        const auto code = program.primary;
        size_t words = code.size / 8, count = 0;
        require(words && words <= 65536 && !program.secondary.size, "unsupported structured stream layout");
        blocks.resize(words);
        require(gxp_control_flow(code,GXP_PRIMARY,blocks.data(),words,&count) == GXP_SUCCESS, "invalid CFG");
        blocks.resize(count);
        body.resize(count);
        regions.resize(count);
        std::vector<GxpRegionScratch> work(count);
        require(gxp_regions(blocks.data(),count,regions.data(),work.data(),count) == GXP_SUCCESS, "invalid regions");
        std::vector<GxpValue> fields;
        for (auto v : values) {
            if (v.kind == GXP_VALUE_INPUT || v.kind == GXP_VALUE_OUTPUT) {
                v.argument_count = 0; // Only the interface is shared with the linear pass.
                fields.push_back(v);
            }
        }
        for (uint32_t i = 0; i < count; ++i) {
            const auto& b = blocks[i];
            if (!b.reachable) continue;
            const auto& r = regions[i];
            require(!b.incomplete && r.can_exit && !r.irreducible && !r.multiple_exits &&
                    (b.exit_kind == GXP_FLOW_NEXT || b.exit_kind == GXP_FLOW_BRANCH ||
                     (b.exit_kind == GXP_FLOW_END && !b.fallthrough)),
                    "unsupported region B" + to_string(i));
            if (b.target != none || b.fallthrough) continue;
            for (const auto& v : fields) if (v.kind == GXP_VALUE_OUTPUT) {
                const auto& binding = bindings.at(v.binding);
                GxpSsaRead read{};
                read.block = i;
                read.reg.bank = binding.bank;
                read.reg.value = binding.first;
                read.reg.format = v.format;
                read.lane = v.component;
                roots.push_back(read);
                require(roots.size() <= 65536, "too many shader outputs");
            }
        }
        require(!roots.empty(), "no reachable output");
        require(iface.prepare(program,fields,bindings), iface.error);
        for (const auto& v : fields) if (v.kind == GXP_VALUE_INPUT) {
            const auto& b = iface.bindings.at(v.binding);
            bool half = v.format == GXP_FMT_F16;
            unsigned stride = half ? (b.components + 1) / 2 : b.components;
            if (v.element && b.components > 1) stride = (stride + 1) & ~1u;
            string name;
            if (b.kind == GXP_BIND_INPUT) name = iface.input_name(varying_name(b));
            else if (b.kind == GXP_BIND_PARAMETER) {
                name = b.parameter.name;
                if (b.parameter.array_size > 1) name += "[" + to_string(v.element) + "]";
            } else continue;
            if (b.components > 1) name += string(".") + "xyzw"[v.component];
            auto key = std::make_tuple(b.bank,b.first + stride*v.element + (v.component >> unsigned(half)),
                                       half ? 1u + v.component%2 : 0u);
            require(inputs.emplace(key,name).second, "ambiguous input register");
        }

        scratch.resize(words);
        constexpr size_t limit = 1u << 19;
        for (size_t size = words * 4 + 16; ; size = std::min(size * 2,limit)) {
            nodes.resize(size);
            edges.resize(3*size);
            GxpSsaGraph graph{nodes.data(),edges.data(),size,edges.size(),0,0};
            auto status = gxp_ssa_reads(code,GXP_PRIMARY,blocks.data(),count,scratch.data(),words,
                                        &graph,roots.data(),roots.size());
            if (status == GXP_INSUFFICIENT_STORAGE && size < limit) continue;
            require(status == GXP_SUCCESS,gxp_result_string(status));
            nodes.resize(graph.node_count);
            edges.resize(graph.edge_count);
            break;
        }
        std::vector<uint32_t> todo;
        for (const auto& r : roots) {
            require(node(r.value).format == r.reg.format, "output storage mismatch");
            todo.push_back(r.value);
        }
        for (uint32_t id = 1; id <= nodes.size(); ++id)
            if (node(id).kind == GXP_SSA_EFFECT) todo.push_back(id);
        live.resize(nodes.size()+1);
        while (!todo.empty()) {
            auto id = todo.back();
            todo.pop_back();
            if (live[id]) continue;
            live[id] = true;
            const auto& n = node(id);
            for (unsigned j = 0; j < n.count; ++j) todo.push_back(edge(n,j).value);
        }
        names.resize(nodes.size()+1);
        for (uint32_t id = 1; id <= nodes.size(); ++id) {
            if (!live[id]) continue;
            const auto& n = node(id);
            if (n.kind == GXP_SSA_INPUT) {
                auto it = inputs.find({n.bank,n.number,n.component});
                require(it != inputs.end(),"unbound SSA input " + to_string(id));
                names[id] = it->second;
            } else if (n.kind != GXP_SSA_EFFECT) {
                require(n.kind != GXP_SSA_UNKNOWN,"unknown SSA value");
                names[id] = "gxpSSA" + to_string(id);
                line(type(n) + " " + names[id] + ";");
                if (n.kind == GXP_SSA_PHI) body[n.block].phis.push_back(id);
            }
        }
    }

    string expression(const GxpSsaNode& n, const GxpIrOperation& op) const {
        if (n.kind == GXP_SSA_SELECT)
            return guard(n) + " ? " + arg(n,1) + " : " + arg(n,2);
        require(!op.scale && !op.saturate, "unsupported scaled or saturated operation");
        unsigned used = 0;
        auto src = [&](unsigned j, unsigned lane) {
            const auto& s = op.sources[j];
            require(s.format == GXP_FMT_F32 || s.format == GXP_FMT_F16, "unsupported operand format");
            string value;
            char c = s.swizzle[s.swizzle[1] ? lane : 0];
            if (c == '0' || c == '1' || c == '2') value = string(1,c) + ".0";
            else if (c == 'h') value = "0.5";
            else {
                const auto& input = edge(n,used++);
                require(node(input.value).format == s.format, "register reinterpretation");
                value = names[input.value];
            }
            if (s.absolute) value = "abs(" + value + ")";
            if (s.negate) value = "(-" + value + ")";
            return value;
        };
        if (op.kind == GXP_IR_DOT) {
            string factors[2];
            for (unsigned j = 0; j < 2; ++j) {
                factors[j] = (op.sources[j].format == GXP_FMT_F16 ? "half" : "float") +
                             to_string(op.reduction_width) + "(";
                for (unsigned k = 0; k < op.reduction_width; ++k)
                    factors[j] += (k ? ", " : "") + src(j,k);
                factors[j] += ")";
            }
            return "dot(" + factors[0] + ", " + factors[1] + ")";
        }
        unsigned lane = op.kind == GXP_IR_TEST ? op.details.test.channel : n.lane;
        string a = src(0,lane);
        if (op.kind == GXP_IR_MOVE || op.kind == GXP_IR_CONVERT) return type(n) + "(" + a + ")";
        if (op.kind == GXP_IR_RCP) return "1.0 / " + a;
        if (op.kind == GXP_IR_RSQ) return "rsqrt(" + a + ")";
        string b = src(1,lane);
        switch (op.kind) {
        case GXP_IR_ADD: return a + " + " + b;
        case GXP_IR_MUL: return a + " * " + b;
        case GXP_IR_MAD: return a + " * " + b + " + " + src(2,lane);
        case GXP_IR_MIN: return "min(" + a + ", " + b + ")";
        case GXP_IR_MAX: return "max(" + a + ", " + b + ")";
        case GXP_IR_TEST: {
            const auto& t = op.details.test;
            require(!t.group && !t.write_back && (t.alu == 2 || t.alu == 13 || t.alu == 14) &&
                    t.sign < 3 && t.zero < 3 && (t.sign || t.zero), "unsupported predicate test");
            static constexpr const char* compare[3][3] = {{"","==","!="},{"<","<=","<"},{">",">=",">"}};
            return "(" + a + (t.alu == 2 ? " + " : t.alu == 13 ? " * " : " - ") + b + ") " +
                   compare[t.sign][t.zero] + " 0.0";
        }
        default: throw std::runtime_error("unsupported SSA expression");
        }
    }

    size_t cursor = 0;
    string diagnostic;
    static void packet(uint32_t index, uint32_t pc, const GxpIrPacket* ir, void* context) {
        auto& s = *static_cast<Shader*>(context);
        if (!s.diagnostic.empty() || !s.blocks[index].reachable) return;
        try {
            for (unsigned k = 0; k < ir->operation_count; ++k) {
                const auto& op = ir->operations[k];
                require(op.kind != GXP_IR_OPAQUE && op.kind < GXP_IR_SAMPLE, "unresolved operation");
                if (op.kind == GXP_IR_BRANCH) {
                    const auto& b = op.details.branch;
                    require(!b.any && !b.all && !b.exception && !b.monitor &&
                            (ir->condition == GXP_PRED_ALWAYS || s.blocks[index].fallthrough),
                            "unsupported branch condition");
                }
            }
            while (s.cursor < s.nodes.size()) {
                const auto& n = s.nodes[s.cursor];
                if (n.kind == GXP_SSA_PHI || n.kind == GXP_SSA_INPUT || n.kind == GXP_SSA_UNKNOWN) {
                    ++s.cursor;
                    continue;
                }
                if (n.pc != pc || n.iteration != ir->iteration) break;
                auto id = ++s.cursor;
                if (!s.live[id]) continue;
                auto& b = s.body[index];
                if (n.kind == GXP_SSA_EFFECT) {
                    if (n.operation == GXP_IR_BRANCH && n.condition) b.condition = s.guard(n);
                    else require(n.operation == GXP_IR_BRANCH || n.operation == GXP_IR_PHASE ||
                                 n.operation == GXP_IR_NOP || n.operation == GXP_IR_REPEAT_CONTROL ||
                                 n.operation == GXP_IR_EMIT, "unsupported side effect");
                } else b.statements.push_back(s.names[id] + " = " + s.expression(n,ir->operations[n.slot]) + ";");
            }
        } catch (const std::exception& e) {
            s.diagnostic = "primary[" + to_string(pc) + "] " + e.what();
        }
    }

    void copies(uint32_t from, uint32_t to) {
        const auto& phis = body[to].phis;
        if (phis.empty()) return;
        line("{");
        ++depth;
        for (auto id : phis) {
            const auto& n = node(id);
            unsigned j = 0;
            while (j < n.count && edge(n,j).predecessor != from) ++j;
            require(j < n.count && type(node(edge(n,j).value)) == type(n), "invalid phi input");
            line(type(n) + " gxpSSACopy" + to_string(id) + " = " + arg(n,j) + ";");
        }
        for (auto id : phis) line(names[id] + " = gxpSSACopy" + to_string(id) + ";");
        --depth;
        line("}");
    }

    void finish(uint32_t block) {
        auto it = std::lower_bound(roots.begin(), roots.end(), block,
            [](const auto& r, uint32_t v) { return r.block < v; });
        for (const auto& b : iface.bindings) {
            if (b.kind != GXP_BIND_OUTPUT) continue;
            string value = b.type ? "half" : "float";
            if (b.components > 1) value += to_string(b.components);
            value += "(";
            for (unsigned i = 0; i < b.components; ++i) {
                require(it != roots.end() && it->block == block, "missing exit value");
                if (i) value += ", ";
                value += names[it++->value];
            }
            value += ");";
            line(program.stage == GXP_STAGE_VERTEX ? "OUT." + varying_name(b) + " = " + value : "return " + value);
        }
    }

    bool boundary(uint32_t to, uint32_t stop, uint32_t loop) {
        if (loop != none) {
            if (to == loop) { line("continue;"); return true; }
            if (to == regions[loop].loop_exit) { line("break;"); return true; }
        }
        return to == stop;
    }

    // Walk linear runs iteratively. Recurse only for structured nesting.
    void path(uint32_t i, uint32_t stop, uint32_t loop) {
        require(depth < 64,"control-flow nesting limit");
        for (;;) {
            auto& b = body[i];
            const auto& cfg = blocks[i];
            const auto& r = regions[i];
            require(!b.emitted,"overlapping control regions");
            if (r.latch_count && i != loop) {
                require(r.loop_parent == loop && r.loop_exit != none,"unsupported loop boundary");
                line("while (true) {");
                ++depth;
                path(i,r.loop_exit,i);
                --depth;
                line("}");
                i = r.loop_exit;
            } else {
                require(r.loop == loop,"nonlocal loop transfer");
                b.emitted = true;
                for (const auto& stmt : b.statements) line(stmt);
                if (r.conditional) {
                    require(!b.condition.empty(),"missing branch predicate");
                    auto arm = [&](uint32_t to) {
                        ++depth;
                        copies(i,to);
                        if (!boundary(to,r.merge,loop)) path(to,r.merge,loop);
                        --depth;
                    };
                    line("if (" + b.condition + ") {");
                    arm(cfg.target);
                    line("} else {");
                    arm(i+1);
                    line("}");
                    if (r.merge == none || (loop != none && (r.merge == loop || r.merge == regions[loop].loop_exit)))
                        return;
                    i = r.merge;
                } else {
                    if (!cfg.fallthrough && cfg.target == none) {
                        require(loop == none && stop == none,"unexpected terminal block");
                        finish(i);
                        return;
                    }
                    uint32_t to = cfg.target != none ? cfg.target : i+1;
                    copies(i,to);
                    i = to;
                }
            }
            if (boundary(i,stop,loop)) return;
        }
    }

    string render() {
        require(gxp_visit_ir(program.primary,GXP_PRIMARY,blocks.data(),blocks.size(),scratch.data(),
                            scratch.size(),packet,this) == GXP_SUCCESS, "cannot read typed IR");
        require(diagnostic.empty(),diagnostic);
        copies(none,0);
        path(0,none,none);
        for (size_t i = 0; i < body.size(); ++i)
            require(!blocks[i].reachable || body[i].emitted,"unvisited region");
        return iface.source(out.str());
    }
};
} // namespace

bool structured_cg(const GxpProgram& program, const std::vector<GxpValue>& nodes,
                   const std::vector<GxpBinding>& resources, string& source, string& error) {
    // Keep the vector and matrix formatter for complete linear expressions.
    auto gap = std::find_if(nodes.begin(),nodes.end(),[](const auto& v) { return v.kind == GXP_VALUE_GAP; });
    if (gap == nodes.end() || gap->stream != GXP_PRIMARY) return false;
    GxpInstruction inst{};
    if (gxp_disasm(program.primary,GXP_PRIMARY,gap->instruction,&inst) != GXP_SUCCESS) return false;
    auto op = inst.operations[0].opcode;
    if (!inst.condition && op != GXP_OP_VTST && op != GXP_OP_BR && op != GXP_OP_BA) return false;
    try {
        Shader shader(program);
        shader.analyze(nodes,resources);
        source = shader.render();
        return true;
    } catch (const std::exception& e) {
        error = "unresolved instruction at primary[" + to_string(gap->instruction) + "] or its region: " + e.what();
        return false;
    }
}
