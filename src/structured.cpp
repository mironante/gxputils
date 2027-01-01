#include "cg.hpp"
#include "listing.hpp"
#include <algorithm>
#include <map>
#include <iomanip>
#include <limits>
#include <bit>
#include <cmath>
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
    std::vector<unsigned> uses;
    std::vector<uint32_t> defs;
    std::map<uint32_t, GxpIrOperation> ops;
    std::map<uint32_t, std::vector<uint32_t>> groups;
    struct Product { string name; unsigned start, width; };
    std::map<uint32_t, Product> products;
    std::map<uint32_t, string> vectors;
    std::map<uint32_t, string> tests;
    std::map<uint32_t, uint32_t> guards;
    std::map<uint32_t, std::pair<string,string>> counters;

    std::map<std::tuple<GxpBank,uint32_t,unsigned>, string> inputs;
    std::ostringstream out;
    unsigned depth = 1;
    std::set<string> identifiers;
    std::map<string,unsigned> suffix;
    string local(const string& stem) {
        auto& next = suffix[stem];
        for (;;) {
            ++next;
            string name = next == 1 ? stem : stem + to_string(next);
            if (identifiers.insert(name).second) return name;
        }
    }

    GxpStream stream;
    GxpBytes code;
    explicit Shader(const GxpProgram& p, GxpStream stage = GXP_PRIMARY)
        : program(p), stream(stage), code(stage == GXP_PRIMARY ? p.primary : p.secondary) {}
    void line(const string& s) { out << string(depth * 4, ' ') << s << '\n'; }
    const GxpSsaNode& node(uint32_t id) const { return nodes.at(id-1); }
    const GxpSsaEdge& edge(const GxpSsaNode& n, unsigned j) const {
        require(j < n.count, "missing SSA operand");
        return edges.at(n.first+j);
    }
    // Registers with an integer, or with a condition as a word that is one or zero.
    enum class Word : uint8_t { none, flag, integer };
    std::vector<Word> words;
    Word word(const GxpSsaNode& n) const {
        size_t id = size_t(&n - nodes.data()) + 1;
        return id < words.size() ? words[id] : Word::none;
    }
    // Tests of a stream that compare integers or bytes: group 1 or 2.
    static unsigned test_group(const GxpInstruction& in) {
        if (in.status != GXP_USSE_DECODED || in.operation_count != 1 || in.operations[0].opcode != GXP_OP_VTST) return 0;
        const auto& op = in.operations[0];
        for (unsigned j = 0; j < op.source_count; ++j) if (op.sources[j].bank == GXP_BANK_IMMEDIATE) return 0;
        const auto& t = op.details.test;
        return (t.group == 1 && t.alu == 14) || (t.group == 2 && t.alu == 8) ? t.group : 0;
    }
    static bool compares_words(GxpBytes bytes, GxpStream which) {
        for (uint32_t pc = 0; pc < bytes.size / 8; ++pc) {
            GxpInstruction in;
            if (gxp_decode(bytes,which,pc,&in) == GXP_SUCCESS && test_group(in)) return true;
        }
        return false;
    }
    void mark_words() {
        words.assign(nodes.size()+1,Word::none);
        bool changed = false;
        auto mark = [&](uint32_t id, Word w) {
            const auto& n = node(id);
            if (n.bank == GXP_BANK_PREDICATE || n.format == GXP_FMT_F16 || words[id] == w) return;
            require(words[id] == Word::none, "a word with two types");
            words[id] = w;
            changed = true;
        };
        for (uint32_t id = 1; id <= nodes.size(); ++id) {
            const auto& n = node(id);
            if (!n.live || n.kind != GXP_SSA_DEF) continue;
            if (n.operation == GXP_IR_TEST) {
                GxpInstruction in;
                if (gxp_decode(code,stream,n.pc,&in) != GXP_SUCCESS) continue;
                if (unsigned group = test_group(in))
                    for (unsigned j = 0; j < n.count; ++j) mark(edge(n,j).value,group == 1 ? Word::integer : Word::flag);
            } else if ((n.operation == GXP_IR_AND || n.operation == GXP_IR_OR) && n.count == 2) {
                mark(id,Word::flag);
                for (unsigned j = 0; j < 2; ++j) mark(edge(n,j).value,Word::flag);
            }
        }
        while (changed) {
            changed = false;
            for (uint32_t id = 1; id <= nodes.size(); ++id) {
                const auto& n = node(id);
                const bool copy = n.kind == GXP_SSA_DEF && n.operation == GXP_IR_OR && n.count == 1;
                if (!n.live || !(copy || n.kind == GXP_SSA_PHI || n.kind == GXP_SSA_SELECT)) continue;
                for (unsigned j = n.kind == GXP_SSA_SELECT; j < n.count; ++j) {
                    const uint32_t from = edge(n,j).value;
                    if (words[id] != Word::none) mark(from,words[id]);
                    else if (words[from] != Word::none) mark(id,words[from]);
                }
            }
        }
    }
    // The uniform or literal that a word starts with.
    string word_name(const GxpSsaNode& n, Word w) const {
        for (const auto& b : iface.bindings) {
            if (b.bank != n.bank || b.first != n.number) continue;
            if (b.kind == GXP_BIND_LITERAL) {
                if (w == Word::integer) return to_string(int32_t(b.literal_bits));
                require(b.literal_bits < 2, "unsupported condition word");
                return b.literal_bits ? "true" : "false";
            }
            if (b.kind == GXP_BIND_PARAMETER && b.type == (w == Word::flag ? 7 : 4)) return b.parameter.name;
        }
        throw std::runtime_error("unbound word");
    }
    string type(const GxpSsaNode& n) const {
        if (n.bank == GXP_BANK_PREDICATE || (n.operation == GXP_IR_TEST_MASK && n.format == GXP_FMT_U8)) return "bool";
        if (word(n) != Word::none) return word(n) == Word::flag ? "bool" : "int";
        require(n.format == GXP_FMT_F16 || n.format == GXP_FMT_F32, "unsupported SSA scalar type");
        return n.format == GXP_FMT_F16 ? "half" : "float";
    }
    string arg(const GxpSsaNode& n, unsigned i) const { return names.at(edge(n,i).value); }
    string guard(const GxpSsaNode& n) const {
        require(n.condition != GXP_PRED_PN && n.count && node(edge(n,0).value).bank == GXP_BANK_PREDICATE,
                "unresolved predicate");
        return (n.condition >= GXP_PRED_NOT_P0 ? "!" : "") + arg(n,0);
    }

    // Whether the word gives a predicate a constant value: a bit operation on zeros that is compared with zero.
    static bool constant_test(const GxpInstruction& in, bool& value) {
        if (in.status != GXP_USSE_DECODED || in.operation_count != 1 || in.condition != GXP_PRED_ALWAYS) return false;
        const auto& op = in.operations[0];
        const auto& t = op.details.test;
        if (op.opcode != GXP_OP_VTST || !t.group || t.write_back || t.sign || (t.zero != 1 && t.zero != 2) || op.source_count != 2) return false;
        for (unsigned j = 0; j < 2; ++j) if (op.sources[j].bank != GXP_BANK_IMMEDIATE || op.sources[j].value) return false;
        value = t.zero == 1;
        return true;
    }

    // The SDK leaves the first one of two blocks with a predicate that it has just set, and tests that where both ways meet.
    // Every way goes on where its predicate leads.
    void thread_constants() {
        for (const auto& b : blocks) if (b.loop_header || b.incomplete) return;
        bool changed = false;
        for (auto& b : blocks) {
            if (!b.reachable || b.exit_kind != GXP_FLOW_BRANCH || b.fallthrough || b.leaves || b.target == none) continue;
            bool value = false, known = false;
            unsigned number = 0;
            for (uint32_t pc = b.last; !known; --pc) {
                GxpInstruction in;
                if (gxp_decode(code,stream,pc,&in) != GXP_SUCCESS) break;
                if (constant_test(in,value)) { known = true; number = in.operations[0].predicate_destination.value; }
                else {
                    bool writes = false;
                    for (unsigned k = 0; k < in.operation_count; ++k) writes |= in.operations[k].predicate_destination.bank != GXP_BANK_NONE;
                    if (writes) break;
                }
                if (pc == b.first) break;
            }
            if (!known) continue;
            for (size_t steps = 0; steps < blocks.size(); ++steps) {
                const auto& to = blocks[b.target];
                GxpInstruction in;
                if (to.first != to.last || !to.fallthrough || to.leaves ||
                    (to.exit_kind != GXP_FLOW_END && (to.exit_kind != GXP_FLOW_BRANCH || to.target == none)) ||
                    gxp_decode(code,stream,to.first,&in) != GXP_SUCCESS) break;
                bool taken;
                if (number < 2 && in.condition == GXP_PRED_NOT_P0+number) taken = !value;
                else if (number < 4 && in.condition == GXP_PRED_P0+number) taken = value;
                else break;
                changed = true;
                if (taken && to.exit_kind == GXP_FLOW_END) { // it leaves the program
                    b.exit_kind = GXP_FLOW_END;
                    b.target = none;
                    break;
                }
                b.target = taken ? to.target : b.target+1;
            }
        }
        if (!changed) return;
        for (auto& b : blocks) { b.reachable = 0; b.parent = none; }
        std::vector<uint32_t> open{0};
        blocks[0].reachable = 1;
        while (!open.empty()) {
            uint32_t at = open.back(), next = none;
            for (uint32_t to : {blocks[at].target, blocks[at].fallthrough ? at+1 : none})
                if (next == none && to != none && to < blocks.size() && !blocks[to].reachable) next = to;
            if (next == none) { open.pop_back(); continue; }
            blocks[next].reachable = 1;
            blocks[next].parent = at;
            open.push_back(next);
        }
    }

    void control() {
        size_t words = code.size / 8, count = 0;
        require(words && words <= 65536, "unsupported structured stream layout");
        blocks.resize(words);
        require(gxp_control_flow(code,stream,blocks.data(),words,&count) == GXP_SUCCESS, "invalid CFG");
        blocks.resize(count);
        thread_constants();
        body.resize(count);
        regions.resize(count);
        std::vector<GxpRegionScratch> work(count);
        require(gxp_regions(blocks.data(),count,regions.data(),work.data(),count) == GXP_SUCCESS, "invalid regions");
        scratch.resize(words);
    }

    std::vector<uint32_t> terminals() const {
        std::vector<uint32_t> result;
        for (uint32_t i = 0; i < blocks.size(); ++i) {
            const auto& b = blocks[i];
            if (!b.reachable) continue;
            const auto& r = regions[i];
            require(!b.incomplete && r.can_exit && !r.irreducible &&
                    (b.exit_kind == GXP_FLOW_NEXT || b.exit_kind == GXP_FLOW_BRANCH ||
                     (b.exit_kind == GXP_FLOW_KILL && b.fallthrough) ||
                     b.exit_kind == GXP_FLOW_END),
                    "unsupported region B" + to_string(i));
            if (b.exit_kind != GXP_FLOW_END && !b.leaves && (b.target != none || b.fallthrough)) continue;
            require((!b.fallthrough && !b.leaves) || (stream == GXP_PRIMARY && program.stage == GXP_STAGE_FRAGMENT), "unsupported early exit");
            result.push_back(i);
        }
        require(!result.empty(), "no reachable exit");
        return result;
    }

    void analyze(const std::vector<GxpValue>& values, const std::vector<GxpBinding>& bindings) {
        control();
        std::vector<GxpValue> fields;
        for (auto v : values) {
            if (v.kind == GXP_VALUE_INPUT || v.kind == GXP_VALUE_OUTPUT) {
                v.argument_count = 0; // Only the interface is shared with the linear pass.
                fields.push_back(v);
            }
        }
        if (compares_words(program.primary,GXP_PRIMARY)) // uniforms that are no real numbers
            for (size_t i = 0; i < bindings.size(); ++i) {
                const auto& b = bindings[i];
                if (b.kind != GXP_BIND_PARAMETER || b.parameter.category != GXP_CATEGORY_UNIFORM || (b.type != 4 && b.type != 7) ||
                    b.components != 1 || b.parameter.array_size != 1) continue;
                GxpValue v{};
                v.kind = GXP_VALUE_INPUT;
                v.binding = uint32_t(i);
                v.format = GXP_FMT_U32;
                fields.push_back(v);
            }
        for (auto i : terminals()) {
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
        std::map<unsigned,string> queries;
        for (const auto& b : iface.bindings)
            if (b.kind == GXP_BIND_PARAMETER) identifiers.insert(b.parameter.name);
        for (const auto& v : fields) if (v.kind == GXP_VALUE_INPUT && v.format != GXP_FMT_U32) {
            const auto& b = iface.bindings.at(v.binding);
            bool half = v.format == GXP_FMT_F16;
            unsigned stride = half ? (b.components + 1) / 2 : b.components;
            if (v.element && b.components > 1) stride = (stride + 1) & ~1u;
            string name;
            if (b.kind == GXP_BIND_INPUT) name = iface.input_name(varying_name(b));
            else if (b.kind == GXP_BIND_TEXTURE_QUERY) {
                // Descriptor queries are evaluated before any divergent control flow.
                auto& result = queries[v.binding];
                if (result.empty()) {
                    auto sampler = std::find_if(iface.bindings.begin(),iface.bindings.end(),[&](const auto& p) {
                        return p.kind == GXP_BIND_PARAMETER && p.parameter.category == GXP_CATEGORY_SAMPLER &&
                               p.resource == b.resource;
                    });
                    require(sampler != iface.bindings.end(), "unbound texture unit");
                    result = local("texel");
                    line(string(half ? "half4 " : "float4 ") + result + " = tex2D(" + sampler->parameter.name +
                         ", " + iface.input_name(varying_name(b)) + ".xy);");
                }
                name = result;
            } else if (b.kind == GXP_BIND_PARAMETER) {
                name = b.parameter.name;
                if (b.parameter.array_size > 1) name += "[" + to_string(v.element) + "]";
            } else continue;
            if (b.components > 1) name += string(".") + "xyzw"[v.component];
            auto key = std::make_tuple(b.bank,b.first + stride*v.element + (v.component >> unsigned(half)),
                                       half ? 1u + v.component%2 : 0u);
            require(inputs.emplace(key,name).second, "ambiguous input register");
        }

        build_graph(bindings);
    }

    // The word of a literal that is only copied holds a float.
    void bind_copied_literal(const std::vector<GxpBinding>& bindings, GxpSsaNode& n) {
        uint32_t id = uint32_t(&n - nodes.data()) + 1;
        for (const auto& user : nodes) {
            if (!user.live) continue;
            for (unsigned j = 0; j < user.count; ++j)
                if (edge(user,j).value == id && user.format != GXP_FMT_F32) return;
        }
        for (const auto& binding : bindings) {
            if (binding.kind != GXP_BIND_LITERAL || binding.bank != n.bank || binding.first != n.number) continue;
            GxpOperand bits{};
            bits.bank = GXP_BANK_IMMEDIATE;
            bits.value = binding.literal_bits;
            bits.format = GXP_FMT_F32;
            float value;
            if (!gxp_constant(&bits,0,&value) || !std::isfinite(value)) return;
            n.format = GXP_FMT_F32;
            n.known = 1;
            n.constant = value;
            return;
        }
    }

    void build_graph(const std::vector<GxpBinding>& bindings) {
        size_t words = scratch.size();
        constexpr size_t limit = 1u << 19;
        for (size_t size = words * 4 + 16; ; size = std::min(size * 2,limit)) {
            nodes.resize(size);
            edges.resize(3*size);
            GxpSsaGraph graph{nodes.data(),edges.data(),size,edges.size(),0,0};
            auto status = gxp_ssa_reads(code,stream,blocks.data(),blocks.size(),scratch.data(),words,
                                        &graph,roots.data(),roots.size());
            if (status == GXP_INSUFFICIENT_STORAGE && size < limit) continue;
            require(status == GXP_SUCCESS,gxp_result_string(status));
            // Literal bits are available only when the program is in scope.
            for (const auto& binding : bindings) {
                if (stream == GXP_PRIMARY && program.secondary.size) break;
                if (binding.kind != GXP_BIND_LITERAL || binding.bank == GXP_BANK_NONE) continue;
                GxpOperand bits{};
                bits.bank = GXP_BANK_IMMEDIATE;
                bits.value = binding.literal_bits;
                for (size_t i = 0; i < graph.node_count; ++i) {
                    // One literal word may hold a float or two half values.
                    auto& n = nodes[i];
                    if (n.kind != GXP_SSA_INPUT || n.bank != binding.bank || n.number != binding.first ||
                        n.component > 2) continue;
                    float value;
                    bits.format = n.format;
                    if (!gxp_constant(&bits,n.component ? n.component-1u : 0u,&value) ||
                        !std::isfinite(value)) continue;
                    n.known = 1;
                    n.constant = value;
                }
            }
            require(gxp_optimize_ssa(&graph,roots.data(),roots.size()) == GXP_SUCCESS, "invalid SSA");
            nodes.resize(graph.node_count);
            edges.resize(graph.edge_count);
            break;
        }
        for (const auto& b : iface.bindings) {
            if (b.kind == GXP_BIND_PARAMETER) identifiers.insert(b.parameter.name);
            else if (b.kind == GXP_BIND_INPUT) identifiers.insert(varying_name(b));
        }
        mark_words();
        if (stream == GXP_PRIMARY && program.secondary.size) link_setup(bindings);
        uses.resize(nodes.size()+1);
        names.resize(nodes.size()+1);
        for (auto& n : nodes) {
            // The SDK uses OR with an immediate zero to copy a float word.
            // Resolve the storage type from the reflected input.
            if (n.kind != GXP_SSA_INPUT || n.format != GXP_FMT_U32 || word(n) != Word::none) continue;
            if (inputs.contains({n.bank,n.number,0})) n.format = GXP_FMT_F32;
            else if (stream == GXP_SECONDARY || !program.secondary.size) bind_copied_literal(bindings,n);
        }
        for (bool changed = true; changed;) { // a predicated copy of a word holds a float when its operands do
            changed = false;
            for (auto& n : nodes) {
                const bool copy = n.kind == GXP_SSA_DEF && n.operation == GXP_IR_OR && n.count == 1;
                if (!n.live || n.format != GXP_FMT_U32 || word(n) != Word::none || !(copy || n.kind == GXP_SSA_SELECT)) continue;
                bool real = true;
                for (unsigned j = n.kind == GXP_SSA_SELECT; j < n.count; ++j) real = real && node(edge(n,j).value).format == GXP_FMT_F32;
                if (real) { n.format = GXP_FMT_F32; changed = true; }
            }
        }
        for (const auto& r : roots) {
            require(node(r.value).format == r.reg.format, "output storage mismatch");
            ++uses[r.value];
        }
        for (uint32_t id = 1; id <= nodes.size(); ++id) {
            const auto& n = node(id);
            if (!n.live) continue;
            if (n.kind == GXP_SSA_INPUT && word(n) != Word::none) {
                names[id] = word_name(n,word(n));
                continue;
            }
            if (n.known) {
                std::ostringstream literal;
                literal << std::setprecision(std::numeric_limits<float>::max_digits10) << n.constant;
                names[id] = literal.str();
                if (names[id].find_first_of(".eE") == string::npos) names[id] += ".0";
                continue;
            }
            for (unsigned j = 0; j < n.count; ++j) ++uses[edge(n,j).value];
            if (n.kind == GXP_SSA_INPUT) {
                auto it = inputs.find({n.bank,n.number,n.component});
                if (it == inputs.end() && is_replaced(id)) { names[id] = "0.0"; continue; }
                require(it != inputs.end(),"unbound SSA input " + to_string(id));
                names[id] = it->second;
            } else if (n.kind != GXP_SSA_EFFECT) {
                require(n.kind != GXP_SSA_UNKNOWN,"unknown SSA value");
                auto role = n.kind == GXP_SSA_PHI ? (regions[n.block].latch_count ? "loopValue" : "merged") :
                            n.kind == GXP_SSA_SELECT ? "selected" : (n.operation == GXP_IR_TEST || n.operation == GXP_IR_TEST_MASK) ? "condition" :
                            n.operation == GXP_IR_DOT ? "product" : n.operation == GXP_IR_CONVERT ? "converted" :
                            n.operation == GXP_IR_ADD ? "sumValue" : "value";
                names[id] = local(role);
                if (n.kind == GXP_SSA_PHI) body[n.block].phis.push_back(id);
                else defs.push_back(id);
            } else if ((n.operation == GXP_IR_BRANCH || n.operation == GXP_IR_KILL) && n.condition)
                guards[n.block] = id; // Either one ends its block.
        }
    }

    // A register that nothing has written and that holds no input. The SDK copies such a lane together with others
    // and replaces it under the condition in which it is read, so its value does not matter.
    bool is_replaced(uint32_t id) const {
        const auto& n = node(id);
        if ((n.bank != GXP_BANK_TEMP && n.bank != GXP_BANK_PRIMARY) || n.format != GXP_FMT_F32) return false;
        for (const auto& r : roots) if (r.value == id) return false;
        for (const auto& user : nodes) {
            if (!user.live) continue;
            for (unsigned j = 0; j < user.count; ++j)
                if (edge(user,j).value == id && (user.kind != GXP_SSA_SELECT || j != 2)) return false;
        }
        return true;
    }

    void link_setup(const std::vector<GxpBinding>& bindings) {
        // Query the secondary exit only for SA lanes consumed by the primary
        // graph. Neither temporary registers nor predicates cross the boundary.
        Shader setup(program,GXP_SECONDARY);
        setup.control();
        auto exits = setup.terminals();
        std::vector<GxpSsaRead> lanes;
        setup.inputs = inputs;
        setup.identifiers = identifiers;
        for (const auto& b : iface.bindings) // for the lookups of the secondary program
            if (b.kind == GXP_BIND_SAMPLER_WORD || (b.kind == GXP_BIND_PARAMETER && b.parameter.category == GXP_CATEGORY_SAMPLER))
                setup.iface.bindings.push_back(b);
        for (const auto& n : nodes) {
            if (!n.live || n.kind != GXP_SSA_INPUT || n.bank != GXP_BANK_SECONDARY || word(n) != Word::none) continue;
            GxpSsaRead r{};
            r.reg.bank = n.bank;
            r.reg.value = n.number;
            r.reg.format = n.format == GXP_FMT_U32 ? GXP_FMT_F32 : n.format;
            require(r.reg.format == GXP_FMT_F32 || r.reg.format == GXP_FMT_F16, "unsupported secondary storage");
            r.lane = n.component ? n.component-1 : 0;
            lanes.push_back(r);
        }
        require(lanes.size() <= 65536 / exits.size(), "too many secondary exit values");
        for (auto block : exits) for (auto read : lanes) {
            read.block = block;
            setup.roots.push_back(read);
        }
        setup.build_graph(bindings);
        for (const auto& n : setup.nodes)
            if ((n.kind == GXP_SSA_DEF || n.kind == GXP_SSA_SELECT) && n.bank == GXP_BANK_SECONDARY)
                written.insert(n.number);
        for (const auto& n : nodes)
            require(!n.live || n.kind != GXP_SSA_INPUT || n.bank != GXP_BANK_SECONDARY || word(n) == Word::none || !written.contains(n.number),
                    "unsupported secondary word");
        setup.prepare_body();
        for (size_t i = 0; i < lanes.size(); ++i) {
            const auto& r = setup.roots[i];
            unsigned part = r.reg.format == GXP_FMT_F16 ? r.lane+1 : 0;
            string name = setup.names.at(r.value);
            if (exits.size() > 1) {
                name = setup.local("secondary");
                setup.line(setup.type(setup.node(r.value)) + " " + name + ";");
                setup.exit_names.push_back(name);
            }
            inputs[{r.reg.bank,r.reg.value,part}] = name;
        }
        setup.emit_graph();
        out << setup.out.str();
        identifiers = std::move(setup.identifiers);
    }

    std::vector<string> exit_names;

    string expression(const GxpSsaNode& n, const GxpIrOperation& op) const {
        if (n.kind == GXP_SSA_SELECT)
            return guard(n) + " ? " + arg(n,1) + " : " + arg(n,2);
        require(!op.scale && !op.saturate, "unsupported scaled or saturated operation");
        if (n.count && (word(n) != Word::none || word(node(edge(n,0).value)) != Word::none)) {
            if (n.count == 1) return arg(n,0);
            require(n.count == 2, "unsupported word operation");
            if (op.kind == GXP_IR_AND || op.kind == GXP_IR_OR) return arg(n,0) + (op.kind == GXP_IR_AND ? " && " : " || ") + arg(n,1);
            require(op.kind == GXP_IR_TEST && !op.details.test.write_back && op.details.test.sign < 3 && op.details.test.zero < 3 &&
                    (op.details.test.sign || op.details.test.zero), "unsupported predicate test");
            if (word(node(edge(n,0).value)) == Word::flag) {
                require(!op.details.test.sign && arg(n,1) == "false", "unsupported condition word");
                return op.details.test.zero == 2 ? arg(n,0) : "!" + arg(n,0);
            }
            static constexpr const char* relation[3][3] = {{"","==","!="},{"<","<=","<"},{">",">=",">"}};
            return arg(n,0) + " " + relation[op.details.test.sign][op.details.test.zero] + " " + arg(n,1);
        }
        if (op.kind == GXP_IR_OR && n.count == 1 && n.format == GXP_FMT_F32) return arg(n,0);
        unsigned used = 0;
        auto src = [&](unsigned j, unsigned lane, bool negate = true) {
            const auto& s = op.sources[j];
            require(s.format == GXP_FMT_F32 || s.format == GXP_FMT_F16, "unsupported operand format");
            string value;
            char c = s.swizzle[s.swizzle[1] ? lane : 0];
            if (c == '0' || c == '1' || c == '2') value = string(1,c) + ".0";
            else if (c == 'h') value = "0.5";
            else if (s.bank == GXP_BANK_IMMEDIATE) {
                require(!s.value, "unsupported immediate operand");
                value = "0.0";
            } else {
                const auto& input = edge(n,used++);
                value = names[input.value];
                if (s.bank == GXP_BANK_INTERNAL && node(input.value).format == GXP_FMT_F16 && s.format == GXP_FMT_F32)
                    value = "float(" + value + ")"; // every half is a float
                else if (node(input.value).format != s.format) {
                    // Internal registers convert on access. A sign or zero test
                    // of the wider value does not depend on that conversion.
                    require(s.bank == GXP_BANK_INTERNAL && node(input.value).format == GXP_FMT_F32 &&
                            s.format == GXP_FMT_F16, "register reinterpretation");
                    if (op.kind != GXP_IR_SELECT || j) value = "half(" + value + ")";
                }
            }
            if (s.absolute) value = "abs(" + value + ")";
            if (negate && s.negate) value = value[0] == '-' ? value.substr(1) : "(-" + value + ")";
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
        if (op.kind == GXP_IR_SELECT && op.opcode == GXP_OP_VMOVCU8) {
            require(n.count == 3 && node(edge(n,0).value).operation == GXP_IR_TEST_MASK &&
                    (op.comparison == GXP_COMPARE_NE || op.comparison == GXP_COMPARE_EQ),
                    "unsupported packed condition");
            string condition = (op.comparison == GXP_COMPARE_EQ ? "!" : "") + arg(n,0);
            ++used;
            string yes = src(1,n.lane);
            string no = src(2,n.lane);
            return condition + " ? " + yes + " : " + no;
        }
        unsigned lane = op.kind == GXP_IR_TEST ? op.details.test.channel : n.lane;
        bool subtract = (op.kind == GXP_IR_TEST || op.kind == GXP_IR_TEST_MASK) && op.details.test.alu == 2 &&
                        op.sources[0].negate && !op.sources[1].negate;
        string a = src(0,lane,!subtract);
        if (op.kind == GXP_IR_MOVE || op.kind == GXP_IR_CONVERT) return type(n) + "(" + a + ")";
        if (op.kind == GXP_IR_RCP) return "1.0 / " + a;
        if (op.kind == GXP_IR_RSQ) return "rsqrt(" + a + ")";
        if (op.kind == GXP_IR_LOG) return "log2(" + a + ")";
        if (op.kind == GXP_IR_EXP) return "exp2(" + a + ")";
        if (op.kind == GXP_IR_DDX || op.kind == GXP_IR_DDY) return (op.kind == GXP_IR_DDX ? "ddx(" : "ddy(") + a + ")";
        string b = src(1,lane);
        switch (op.kind) {
        case GXP_IR_FRACT: return a == b ? "frac(" + a + ")" : a + " - floor(" + b + ")";
        case GXP_IR_ADD: return a + " + " + b;
        case GXP_IR_MUL: return a + " * " + b;
        case GXP_IR_MAD: return a + " * " + b + " + " + src(2,lane);
        case GXP_IR_MIN: return "min(" + a + ", " + b + ")";
        case GXP_IR_MAX: return "max(" + a + ", " + b + ")";
        case GXP_IR_SELECT: {
            require(op.opcode == GXP_OP_VMOVC && op.comparison >= GXP_COMPARE_EQ &&
                    op.comparison <= GXP_COMPARE_LE, "unsupported conditional move");
            static constexpr const char* cmp[] = {"", "==", "!=", "<", "<="};
            return "(" + a + " " + cmp[op.comparison] + " 0.0) ? " + b + " : " + src(2,lane);
        }
        case GXP_IR_TEST_MASK:
        case GXP_IR_TEST: {
            const auto& t = op.details.test;
            if (t.group && op.kind == GXP_IR_TEST && op.sources[0].bank == GXP_BANK_IMMEDIATE && op.sources[1].bank == GXP_BANK_IMMEDIATE &&
                !op.sources[0].value && !op.sources[1].value && !t.sign && (t.zero == 1 || t.zero == 2)) return t.zero == 1 ? "true" : "false"; // a bit operation on zeros
            require(!t.group && (op.kind == GXP_IR_TEST_MASK ? !t.mask_type || t.mask_type == 2 : !t.write_back) && (t.alu == 2 || t.alu == 13 || t.alu == 14 || t.alu == 9 || t.alu == 10) &&
                    t.sign < 3 && t.zero < 3 && (t.sign || t.zero), "unsupported predicate test");
            static constexpr const char* compare[3][3] = {{"","==","!="},{"<","<=","<"},{">",">=",">"}};
            string sum = a + (t.alu == 2 ? " + " : t.alu == 13 ? " * " : " - ") + b;
            if (t.alu == 9 || t.alu == 10) sum = (t.alu == 9 ? "min(" : "max(") + a + ", " + b + ")";
            if (subtract) sum = b + " - " + a;
            sum = "(" + sum + ") " + compare[t.sign][t.zero] + " 0.0";
            return t.mask_type == 2 ? "(" + sum + ") ? 1.0 : 0.0" : sum;
        }
        default: throw std::runtime_error("unsupported SSA expression");
        }
    }

    string sampler_name(unsigned base) const {
        std::map<unsigned,unsigned> units;
        for (const auto& b : iface.bindings) {
            if (b.kind != GXP_BIND_SAMPLER_WORD || b.bank != GXP_BANK_SECONDARY ||
                b.first < base || b.first-base >= 4) continue;
            require(b.layout_word == b.first-base && units.emplace(b.layout_word,b.resource).second,
                    "ambiguous sampler layout");
        }
        require(units.size() == 4 && units[0] == units[1] && units[0] == units[2] &&
                units[0] == units[3] && units[0] < 16, "incomplete dependent sampler");
        for (const auto& b : iface.bindings)
            if (b.kind == GXP_BIND_PARAMETER && b.parameter.category == GXP_CATEGORY_SAMPLER &&
                b.resource == units[0] && !b.cube && b.parameter.array_size == 1)
                return b.parameter.name;
        throw std::runtime_error("unsupported dependent sampler");
    }

    // Secondary words overwritten before the primary stream runs. The four
    // sampler words must still hold the loaded descriptor.
    std::set<uint32_t> written;
    bool untouched(uint32_t base, uint32_t pc) const {
        if (stream == GXP_SECONDARY) { // earlier writes of the same stream
            if (blocks.size() != 1) return false;
            return std::none_of(nodes.begin(),nodes.end(),[&](const auto& n) {
                return (n.kind == GXP_SSA_DEF || n.kind == GXP_SSA_SELECT) && n.bank == GXP_BANK_SECONDARY &&
                       n.pc < pc && n.number >= base && n.number < base + 4;
            });
        }
        auto it = written.lower_bound(base);
        return it == written.end() || *it >= base + 4;
    }

    // One wait can complete several samples. Accept independent instructions
    // in between, as long as none touches the pending destination.
    bool waits(uint32_t index, uint32_t pc, const GxpIrOperation& sample) const {
        const uint32_t first = sample.destination.value, last = first + (sample.destination.format == GXP_FMT_F16 ? 2 : 4);
        auto overlaps = [&](const GxpOperand& r, unsigned repeats, unsigned words) {
            if (r.bank == GXP_BANK_INDEXED1 || r.bank == GXP_BANK_INDEXED2) return true;
            return r.bank == sample.destination.bank && r.value < last && first < r.value + 4*repeats + words;
        };
        // The words an operation reads or writes, four when it is not clear.
        auto written_words = [](const GxpOperation& op) {
            if (op.opcode == GXP_OP_OR) return 1u; // a copy of one register
            if (op.opcode == GXP_OP_SMP || op.destination.format == GXP_FMT_F16)
                return op.destination.format == GXP_FMT_F16 ? 2u : 4u;
            return op.destination.format == GXP_FMT_F32 && op.write_mask ? unsigned(std::bit_width(unsigned(op.write_mask))) : 4u;
        };
        auto read_words = [](const GxpOperation& op, unsigned j) {
            const auto& r = op.sources[j];
            if (op.opcode == GXP_OP_SMP) return j == 0 ? unsigned(op.details.sample.dimension) + 1 : j == 2 ? 1u : 4u;
            if (op.opcode == GXP_OP_OR) return 1u;
            if (op.opcode == GXP_OP_VTST && !op.details.test.write_back) // one lane or one word
                return r.format == GXP_FMT_F32 ? op.details.test.channel + 1u : r.format == GXP_FMT_F16 ? 2u : 1u;
            if (r.format == GXP_FMT_F16 || (op.opcode == GXP_OP_VPCK && op.source_count == 2)) return 2u;
            if (r.format != GXP_FMT_F32 || op.destination.format != GXP_FMT_F32 || !r.swizzle[0]) return 4u;
            const bool all = op.opcode == GXP_OP_VDP3 || op.opcode == GXP_OP_VDP4 || op.opcode == GXP_OP_VSSQ || op.opcode == GXP_OP_VDP;
            unsigned words = 0;
            for (unsigned l = 0; l < 4; ++l) if (all || op.write_mask >> l & 1) {
                const char c = r.swizzle[r.swizzle[1] ? l : 0];
                words = std::max(words, c == 'x' ? 1u : c == 'y' ? 2u : c == 'z' ? 3u : c == 'w' ? 4u : 0u);
            }
            return words;
        };
        for (++pc; pc <= blocks[index].last; ++pc) {
            GxpInstruction inst{};
            if (gxp_decode(code,stream,pc,&inst) != GXP_SUCCESS || inst.status != GXP_USSE_DECODED) return false;
            const auto& op = inst.operations[0];
            if ((op.opcode == GXP_OP_SMP_SPEC && op.details.sample.drc == sample.details.sample.drc) ||
                (op.opcode == GXP_OP_WDF && op.details.memory.drc == sample.details.sample.drc)) return true;
            for (unsigned k = 0; k < inst.operation_count; ++k) {
                const auto& other = inst.operations[k];
                unsigned repeats = other.repeat_count, words = written_words(other);
                if ((other.opcode == GXP_OP_VDP3 || other.opcode == GXP_OP_VDP4) && other.destination.format == GXP_FMT_F32) {
                    unsigned mask = 0; // every repeat writes the next lane of the same register
                    for (unsigned i = 0; i <= repeats; ++i) mask |= (other.write_mask << i % 4 | other.write_mask >> (4 - i % 4)) & 15u;
                    words = unsigned(std::bit_width(mask));
                    repeats = 0;
                }
                if (overlaps(other.destination,repeats,words)) return false;
                for (unsigned j = 0; j < other.source_count; ++j)
                    if (overlaps(other.sources[j],other.repeat_count,read_words(other,j))) return false;
            }
        }
        return false;
    }

    size_t cursor = 0;
    string diagnostic;
    static void packet(uint32_t index, uint32_t pc, const GxpIrPacket* ir, void* context) {
        auto& s = *static_cast<Shader*>(context);
        if (!s.diagnostic.empty() || !s.blocks[index].reachable) return;
        try {
            for (unsigned k = 0; k < ir->operation_count; ++k) {
                const auto& op = ir->operations[k];
                require(op.kind != GXP_IR_OPAQUE && op.kind != GXP_IR_LOAD && op.kind != GXP_IR_STORE,
                        "unresolved operation");
                if (op.destination.bank == GXP_BANK_SECONDARY && s.stream == GXP_PRIMARY)
                    throw std::runtime_error("primary write to secondary storage");
                if (op.kind == GXP_IR_SAMPLE) {
                    // The secondary program has no derivatives, so it names the level.
                    require(s.program.stage == GXP_STAGE_FRAGMENT &&
                            (s.stream == GXP_PRIMARY || op.details.sample.lod == 2) &&
                            !ir->condition && op.write_mask == 15 &&
                            s.untouched(op.sources[1].value,pc) &&
                            s.waits(index,pc,op), "unsupported texture instruction");
                }
                if (op.kind == GXP_IR_SAMPLE_SPEC)
                    require(pc > s.blocks[index].first,"branch into texture sequence");
                if (op.kind == GXP_IR_BRANCH) {
                    const auto& b = op.details.branch;
                    require(!b.any && !b.all && !b.exception && !b.monitor &&
                            (ir->condition == GXP_PRED_ALWAYS || s.blocks[index].fallthrough || s.blocks[index].leaves),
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
                if (!n.live || n.known) continue;
                if (n.kind == GXP_SSA_EFFECT) {
                    require(n.operation == GXP_IR_BRANCH || n.operation == GXP_IR_PHASE ||
                                 n.operation == GXP_IR_NOP || n.operation == GXP_IR_REPEAT_CONTROL ||
                                 n.operation == GXP_IR_EMIT || n.operation == GXP_IR_SAMPLE_SPEC ||
                                 (n.operation == GXP_IR_KILL && n.condition), "unsupported side effect");
                } else s.ops.emplace(uint32_t(id),ir->operations[n.slot]);
            }
        } catch (const std::exception& e) {
            s.diagnostic = (s.stream == GXP_PRIMARY ? "primary[" : "secondary[") + to_string(pc) + "] " + e.what();
        }
    }

    // Rebuild a swizzle only when every component names the same vector.
    static string pack(const std::vector<string>& lanes, const string& scalar) {
        if (lanes.size() == 1) return lanes[0];
        string base, mask, list;
        bool same = true;
        for (const auto& v : lanes) {
            if (!list.empty()) list += ", ";
            list += v;
            if (v.size() < 3 || v[v.size()-2] != '.' || string("xyzw").find(v.back()) == string::npos) {
                same = false;
                continue;
            }
            auto prefix = v.substr(0,v.size()-2);
            if (base.empty()) base = prefix;
            same &= prefix == base;
            mask += v.back();
        }
        if (same) return mask == "xyzw" ? base : base + "." + mask;
        return scalar + to_string(lanes.size()) + "(" + list + ")";
    }

    bool plain(uint32_t id) const {
        const auto& n = node(id);
        const auto& op = ops.at(id);
        if (n.kind != GXP_SSA_DEF || op.scale || op.saturate || n.bank == GXP_BANK_PREDICATE)
            return false;
        for (unsigned j = 0; j < op.source_count; ++j) {
            const auto& s = op.sources[j];
            if (s.absolute || s.negate || s.invert || s.rotate) return false;
        }
        return true;
    }

    // A run of dots is a matrix product only when one operand walks all
    // reflected rows and the other is identical for every row.
    unsigned matrix(size_t first) {
        auto id = defs[first];
        const auto& dot = node(id);
        unsigned width = ops.at(id).reduction_width;
        if (dot.operation != GXP_IR_DOT || dot.format != GXP_FMT_F32 ||
            (width != 3 && width != 4) || dot.count != 2*width ||
            first+width > defs.size()) return 0;
        for (unsigned side : {0u,width}) {
            const auto& start = node(edge(dot,side).value);
            if (start.kind != GXP_SSA_INPUT || start.bank != GXP_BANK_SECONDARY) continue;
            for (uint32_t k = 0; k < iface.bindings.size(); ++k) {
                const auto& b = iface.bindings[k];
                if (b.kind != GXP_BIND_PARAMETER || b.parameter.category != GXP_CATEGORY_UNIFORM ||
                    b.first != start.number || b.bank != start.bank || b.type ||
                    b.components != width || b.parameter.array_size != width) continue;
                bool ok = true;
                for (unsigned row = 0; row < width && ok; ++row) {
                    auto other = defs[first+row];
                    const auto& d = node(other);
                    if (d.block != dot.block || d.operation != GXP_IR_DOT || d.count != width*2 ||
                        !plain(other) || d.format != GXP_FMT_F32 || ops.at(other).reduction_width != width) {
                        ok = false;
                        break;
                    }
                    for (unsigned j = 0; j < width; ++j) {
                        const auto& cell = node(edge(d,side+j).value);
                        unsigned v = width-side+j;
                        ok &= cell.kind == GXP_SSA_INPUT && cell.format == GXP_FMT_F32 &&
                              cell.bank == b.bank && cell.number == b.first+row*4+j &&
                              edge(d,v).value == edge(dot,v).value && node(edge(d,v).value).format == GXP_FMT_F32;
                    }
                }
                if (!ok) continue;
                products[id] = {b.parameter.name, width-side, width};
                iface.matrices.insert(k);
                return width;
            }
        }
        return 0;
    }

    void group(const std::vector<uint32_t>& ids, size_t first, unsigned width) {
        auto id = ids[first];
        auto base = names[id];
        vectors[id] = base;
        for (unsigned j = 0; j < width; ++j) {
            auto part = ids[first+j];
            groups[id].push_back(part);
            names[part] = base + "." + "xyzw"[j];
        }
        line(type(node(id)) + to_string(width) + " " + base + ";");
    }

    string vector_rhs(uint32_t id) const {
        if (products.contains(id)) {
            const auto& p = products.at(id);
            std::vector<string> lanes;
            for (unsigned j = 0; j < p.width; ++j) lanes.push_back(arg(node(id),p.start+j));
            return "mul(" + p.name + ", " + pack(lanes,"float") + ")";
        }
        const auto& ids = groups.at(id);
        const auto& n = node(id);
        std::vector<string> args;
        for (unsigned j = 0; j < n.count; ++j) {
            std::vector<string> lanes;
            for (auto part : ids) lanes.push_back(arg(node(part),j));
            args.push_back(pack(lanes,type(node(edge(n,j).value))));
        }
        if (n.operation == GXP_IR_CONVERT) {
            auto src = type(node(edge(n,0).value)) + to_string(ids.size()) + "(";
            if (args[0].starts_with(src)) return type(n)+to_string(ids.size())+args[0].substr(src.size()-1);
            return type(n)+to_string(ids.size())+"("+args[0]+")";
        }
        if (n.operation == GXP_IR_MAD) return args[0]+" * "+args[1]+" + "+args[2];
        return args[0] + (n.operation == GXP_IR_ADD ? " + " : " * ") + args[1];
    }

    unsigned vector_width(size_t first) const {
        const auto& n = node(defs[first]);
        unsigned arity = n.operation == GXP_IR_CONVERT ? 1 : n.operation == GXP_IR_MAD ? 3 :
                         n.operation == GXP_IR_ADD || n.operation == GXP_IR_MUL ? 2 : 0;
        if (!arity) return 0;
        unsigned width = 0;
        for (; width < 4 && first+width < defs.size(); ++width) {
            auto id = defs[first+width];
            const auto& d = node(id);
            if (d.pc != n.pc || d.slot != n.slot || d.iteration != n.iteration ||
                d.lane != n.lane+width || !plain(id) || d.count != arity) break;
            for (unsigned j = 0; j < arity; ++j) {
                const auto& input = node(edge(d,j).value);
                if (input.format != ops.at(id).sources[j].format ||
                    (input.format != GXP_FMT_F32 && input.format != GXP_FMT_F16)) return width;
            }
        }
        return width;
    }

    void plan() {
        for (auto& b : body) {
            for (size_t i = 0; i < b.phis.size();) {
                auto id = b.phis[i];
                const auto& n = node(id);
                unsigned width = 1;
                while (width < 4 && i+width < b.phis.size() && !regions[n.block].latch_count &&
                       n.bank != GXP_BANK_PREDICATE && n.bank != GXP_BANK_INTERNAL) {
                    const auto& d = node(b.phis[i+width]);
                    unsigned scale = n.format == GXP_FMT_F16 ? 2 : 1;
                    if (n.bank != d.bank || n.format != d.format ||
                        n.number*scale + n.component + width != d.number*scale + d.component) break;
                    ++width;
                }
                if (width > 1) group(b.phis,i,width);
                else line(type(n)+" "+names[id]+";");
                i += width;
            }
        }
        // Finalize lane names before any uses, including backward CFG edges.
        for (size_t i = 0; i < defs.size();) {
            unsigned width = matrix(i);
            if (!width) width = vector_width(i);
            if (width > 1) group(defs,i,width);
            i += std::max(1u,width);
        }
        loops();
        std::map<unsigned,string> samples;
        std::map<std::pair<unsigned,unsigned>, std::pair<string,string>> masks;
        for (size_t i = 0; i < defs.size();) {
            auto id = defs[i];
            const auto& n = node(id);
            auto& b = body[n.block];
            if (groups.contains(id)) {
                b.statements.push_back(vectors[id]+" = "+vector_rhs(id)+";");
                i += groups.at(id).size();
                continue;
            }
            if (n.operation == GXP_IR_SAMPLE) {
                const auto& op = ops.at(id);
                const unsigned lod = op.details.sample.lod, level = lod && op.sources[2].bank != GXP_BANK_IMMEDIATE;
                const bool slopes = lod == 3;
                require(n.count == (slopes ? 6 : 2 + level), "invalid sample coordinates");
                for (unsigned k = 0; k < n.count; ++k)
                    require(node(edge(n,k).value).format == GXP_FMT_F32 || // every half in an internal register is a float
                            (op.sources[k < 2 ? 0 : 2].bank == GXP_BANK_INTERNAL && node(edge(n,k).value).format == GXP_FMT_F16),
                            "invalid sample coordinates");
                auto& name = samples[n.pc];
                if (name.empty()) {
                    name = local("texel");
                    line(type(n)+"4 "+name+";");
                    static constexpr const char* functions[] = {"tex2D","tex2Dbias","tex2Dlod","tex2D"};
                    auto coordinate = pack({arg(n,0),arg(n,1)},"float");
                    if (slopes) coordinate += ", " + pack({arg(n,2),arg(n,3)},"float") + ", " + pack({arg(n,4),arg(n,5)},"float");
                    else if (lod) coordinate = "float4(" + coordinate + ", 0.0, " + (level ? arg(n,2) : string("0.0")) + ")";
                    b.statements.push_back(name+" = "+functions[lod]+"("+sampler_name(op.sources[1].value)+", "+coordinate+");");
                }
                names[id] = name + "." + "xyzw"[n.lane];
                ++i;
                continue;
            }
            if (increments.contains(id)) { ++i; continue; }
            string rhs = expression(n,ops.at(id));
            // Only reconstruct packed tests that represent one scalar decision.
            if (n.operation == GXP_IR_TEST_MASK && n.kind == GXP_SSA_DEF && n.format == GXP_FMT_U8) {
                auto [it, fresh] = masks.emplace(std::make_pair(n.pc,n.iteration), std::make_pair(rhs,names[id]));
                if (!fresh) {
                    require(it->second.first == rhs, "divergent packed test lanes");
                    names[id] = it->second.second;
                    ++i;
                    continue;
                }
            }
            if (n.operation == GXP_IR_TEST && n.kind == GXP_SSA_DEF && uses[id] == 1 &&
                guards.contains(n.block) && edge(node(guards.at(n.block)),0).value == id) {
                tests[n.block] = rhs;
            } else {
                line(type(n)+" "+names[id]+";");
                b.statements.push_back(names[id]+" = "+rhs+";");
            }
            ++i;
        }
        for (auto [block,id] : guards) {
            const auto& n = node(id);
            string condition = guard(n);
            if (tests.contains(block)) {
                bool negated = n.condition >= GXP_PRED_NOT_P0;
                condition = negated ? "!(" + tests.at(block) + ")" : tests.at(block);
            }
            if (n.operation == GXP_IR_KILL) body[block].statements.push_back("if (" + condition + ") discard;");
            else body[block].condition = condition;
        }
    }

    // Only lift a two-block pre-test loop when moving the condition and
    // increment preserves every edge copy and the original test polarity.
    std::map<uint32_t,string> loop_conditions;
    std::set<uint32_t> increments;
    void loops() {
        std::map<uint32_t,unsigned> locals;
        for (auto id : defs) ++locals[node(id).block];
        for (auto [h,branch] : guards) {
            const auto& r = regions[h];
            const auto& b = blocks[h];
            if (r.loop_size != 2 || r.latch_count != 1 || !r.conditional ||
                r.loop_exit == none || locals[h] != 1) continue;
            bool taken_exit = b.target == r.loop_exit;
            auto latch = taken_exit ? h+1 : b.target;
            if (regions[latch].loop != h || blocks[latch].target != h || blocks[latch].fallthrough ||
                (!taken_exit && h+1 != r.loop_exit)) continue;
            const auto& branch_node = node(branch);
            auto test_id = edge(branch_node,0).value;
            const auto& test = node(test_id);
            if (test.block != h || test.kind != GXP_SSA_DEF || test.operation != GXP_IR_TEST ||
                uses[test_id] != 1) continue;
            string condition = expression(test,ops.at(test_id));
            if (taken_exit != (branch_node.condition >= GXP_PRED_NOT_P0)) condition = "!("+condition+")";
            loop_conditions[h] = condition;
            if (body[h].phis.size() != 1) continue;
            uint32_t id = body[h].phis[0];
            const auto& phi = node(id);
            if (phi.count != 2 || phi.format != GXP_FMT_F32 || test.count != 2 ||
                (edge(test,0).value != id && edge(test,1).value != id)) continue;
            unsigned back = edge(phi,0).predecessor == latch ? 0 : 1;
            auto step = edge(phi,back).value;
            auto seed = edge(phi,1-back).value;
            const auto& update = node(step);
            if (edge(phi,back).predecessor != latch || node(seed).format != GXP_FMT_F32 ||
                update.block != latch || uses[step] != 1 || update.kind != GXP_SSA_DEF ||
                update.operation != GXP_IR_ADD || update.count != 2 || update.format != GXP_FMT_F32) continue;
            unsigned self = edge(update,0).value == id ? 0 : 1;
            if (edge(update,self).value != id) continue;
            auto delta = edge(update,1-self).value;
            const auto& op = ops.at(step);
            if (node(delta).format != GXP_FMT_F32 || (node(delta).kind != GXP_SSA_INPUT && !node(delta).known) ||
                op.saturate || op.scale || op.sources[self].negate || op.sources[self].absolute ||
                op.sources[1-self].absolute) continue;
            string inc = op.sources[1-self].negate ? " -= " : " += ";
            counters[h] = {names[id]+" = "+names[seed], names[id]+inc+names[delta]};
            increments.insert(step);
        }
    }

    void copies(uint32_t from, uint32_t to) {
        if (counters.contains(to)) return;
        const auto& phis = body[to].phis;
        struct Copy { string dst, rhs, type; };
        std::vector<Copy> assignments;
        bool parallel = false;
        for (size_t i = 0; i < phis.size();) {
            auto id = phis[i];
            auto width = groups.contains(id) ? groups.at(id).size() : 1;
            std::vector<string> lanes;
            for (size_t k = 0; k < width; ++k) {
                const auto& n = node(phis[i+k]);
                unsigned j = 0;
                while (j < n.count && edge(n,j).predecessor != from) ++j;
                const auto& src = node(edge(n,j).value);
                require(type(src) == type(n), "invalid phi input");
                parallel |= src.kind == GXP_SSA_PHI && src.block == to;
                lanes.push_back(arg(n,j));
            }
            string dst = width == 1 ? names[id] : vectors.at(id);
            string rhs = pack(lanes,type(node(id)));
            if (dst != rhs) assignments.push_back({dst,rhs,type(node(id))+(width == 1 ? "" : to_string(width))});
            i += width;
        }
        if (parallel) {
            line("{");
            ++depth;
            for (auto& [dst,rhs,t] : assignments) {
                auto saved = local(dst+"Copy");
                line(t+" "+saved+" = "+rhs+";");
                rhs = saved;
            }
        }
        for (const auto& copy : assignments) line(copy.dst+" = "+copy.rhs+";");
        if (parallel) { --depth; line("}"); }
    }

    void simple_loop(uint32_t h) {
        auto exit = regions[h].loop_exit;
        auto latch = blocks[h].target == exit ? h+1 : blocks[h].target;
        body[h].emitted = body[latch].emitted = true;
        if (counters.contains(h)) {
            const auto& [init,step] = counters.at(h);
            line("for ("+init+"; "+loop_conditions.at(h)+"; "+step+") {");
        } else line("while ("+loop_conditions.at(h)+") {");
        ++depth;
        copies(h,latch);
        for (const auto& statement : body[latch].statements) line(statement);
        copies(latch,h);
        --depth;
        line("}");
        copies(h,exit);
    }

    void finish(uint32_t block) {
        auto it = std::lower_bound(roots.begin(), roots.end(), block,
            [](const auto& r, uint32_t v) { return r.block < v; });
        if (stream == GXP_SECONDARY) {
            for (const auto& name : exit_names) {
                require(it != roots.end() && it->block == block, "missing secondary exit value");
                line(name + " = " + names[it++->value] + ";");
            }
            return;
        }
        for (const auto& b : iface.bindings) {
            if (b.kind != GXP_BIND_OUTPUT) continue;
            std::vector<string> lanes;
            for (unsigned i = 0; i < b.components; ++i) {
                require(it != roots.end() && it->block == block, "missing exit value");
                lanes.push_back(names[it++->value]);
            }
            string value = pack(lanes,b.type ? "half" : "float") + ";";
            line(program.stage == GXP_STAGE_VERTEX ? "OUT." + varying_name(b) + " = " + value : "return " + value);
        }
    }

    bool inside(uint32_t block, uint32_t loop) const {
        for (auto h = regions[block].loop; h != none; h = regions[h].loop_parent)
            if (h == loop) return true;
        return false;
    }

    // For distinct loop exits, emit each disjoint tail up to the first
    // common post-dominator. Its phi copies belong on the exiting edge.
    uint32_t join(uint32_t h) const {
        if (!regions[h].multiple_exits) return regions[h].loop_exit;
        auto j = regions[h].ipdom;
        while (j != none && inside(j,h)) j = regions[j].ipdom;
        return j;
    }

    bool boundary(uint32_t to, uint32_t stop, uint32_t loop) {
        if (loop != none) {
            if (to == loop) { line("continue;"); return true; }
            if (regions[loop].multiple_exits && !inside(to,loop)) {
                auto merge = join(loop);
                if (to != merge) {
                    ++depth;
                    path(to,merge,regions[loop].loop_parent);
                    --depth;
                }
                line("break;");
                return true;
            }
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
                require(r.loop_parent == loop && (r.loop_exit != none || r.multiple_exits || r.can_exit),
                        "unsupported loop boundary");
                require(!r.multiple_exits || loop == none, "nested multi-exit loop");
                auto exit = join(i);
                if (loop_conditions.contains(i)) simple_loop(i);
                else {
                    line("while (true) {");
                    ++depth;
                    path(i,exit,i);
                    --depth;
                    line("}");
                }
                if (exit == none) return;
                i = exit;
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
                    if (r.merge == none || (loop != none && (r.merge == loop || !inside(r.merge,loop))))
                        return;
                    i = r.merge;
                } else {
                    if (!cfg.fallthrough && cfg.target == none) {
                        require(loop == none && stop == none,"unexpected terminal block");
                        finish(i);
                        return;
                    }
                    uint32_t to = cfg.target != none ? cfg.target : i+1;
                    if (cfg.leaves || cfg.exit_kind == GXP_FLOW_END) {
                        /* A predicated exit returns early and otherwise continues. */
                        require(!b.condition.empty(),"missing exit predicate");
                        line(cfg.leaves ? "if (!(" + b.condition + ")) {" : "if (" + b.condition + ") {");
                        ++depth;
                        finish(i);
                        --depth;
                        line("}");
                    }
                    copies(i,to);
                    i = to;
                }
            }
            if (boundary(i,stop,loop)) return;
        }
    }

    void prepare_body() {
        require(gxp_visit_ir(code,stream,blocks.data(),blocks.size(),scratch.data(),
                            scratch.size(),packet,this) == GXP_SUCCESS, "cannot read typed IR");
        require(diagnostic.empty(),diagnostic);
        plan();
    }

    void emit_graph() {
        copies(none,0);
        path(0,none,none);
        for (size_t i = 0; i < body.size(); ++i)
            require(!blocks[i].reachable || body[i].emitted,"unvisited region");
    }

    string render() {
        prepare_body();
        emit_graph();
        return iface.source(out.str());
    }
};
} // namespace

bool structured_cg(const GxpProgram& program, const std::vector<GxpValue>& nodes,
                   const std::vector<GxpBinding>& resources, string& source, string& error) {
    // Keep the vector and matrix formatter for complete linear expressions.
    auto gap = std::find_if(nodes.begin(),nodes.end(),[](const auto& v) { return v.kind == GXP_VALUE_GAP; });
    if (gap == nodes.end()) return false;
    GxpInstruction inst{};
    auto code = gap->stream == GXP_PRIMARY ? program.primary : program.secondary;
    if (gxp_decode(code,gap->stream,gap->instruction,&inst) != GXP_SUCCESS) return false;
    auto op = inst.operations[0].opcode;
    if (!inst.condition && op != GXP_OP_VTST && op != GXP_OP_VTSTMSK &&
        op != GXP_OP_VMOVC && op != GXP_OP_VMOVCU8 && op != GXP_OP_BR && op != GXP_OP_BA && op != GXP_OP_SMP && op != GXP_OP_VDSX && op != GXP_OP_VDSY) return false;
    try {
        Shader shader(program);
        shader.analyze(nodes,resources);
        source = shader.render();
        return true;
    } catch (const std::exception& e) {
        error = string("unresolved instruction at ") + (gap->stream == GXP_PRIMARY ? "primary[" : "secondary[") + to_string(gap->instruction) + "] or its region: " + e.what();
        return false;
    }
}
