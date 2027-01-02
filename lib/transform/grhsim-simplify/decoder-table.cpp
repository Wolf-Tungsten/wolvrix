#include "transform/grhsim-simplify/simplify.hpp"

#include "../scalar-logic.hpp"
#include "core/attributes.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/grhsim-partition/decode.hpp"

#include <algorithm>
#include <bit>
#include <map>
#include <tuple>

namespace wolvrix::lib::transform::simplify {
namespace {
using namespace core;
namespace op = dialect::grh::op;

bool scalar(const Graph& g, ValueId v)
{
    return g.valueType(v) == ValueType::Logic && g.valueDomain(v) == LogicDomain::TwoState &&
           g.valueShape(v).empty() && !g.valueSigned(v);
}

using Bit = std::pair<uint32_t, unsigned>;
using Product = std::map<Bit, bool>;
struct Products {
    const Graph& g;
    std::map<uint32_t, ValueId> words;
    unsigned budget = 0;
    bool impossible = false;

    std::optional<uint64_t> literal(ValueId v) const
    {
        if (!scalar(g, v) || g.valueWidth(v) > 64) return {};
        const auto lit = detail::scalarLogicLiteral(g, v, 64);
        if (!lit || lit->hasUnknown()) return {};
        return lit->as<uint64_t>();
    }

    bool test(ValueId v, unsigned i, bool expected, Product& result, unsigned depth)
    {
        if (!budget || depth > 32 || !scalar(g, v) || i >= static_cast<unsigned>(g.valueWidth(v))) return false;
        --budget;
        const auto id = g.valueDef(v);
        if (id) {
            const auto kind = g.opKind(id);
            const auto args = g.opOperands(id);
            if (kind == op::sliceStatic) {
                const auto lo = readAttribute<int64_t>(g, id, "sliceStart").value_or(-1);
                if (lo < 0 || lo > g.valueWidth(args[0]) - g.valueWidth(v)) return false;
                return test(args[0], lo + i, expected, result, depth + 1);
            }
            if (kind == op::bitNot && g.sameValueType(v, args[0]))
                return test(args[0], i, !expected, result, depth + 1);
            if (kind == op::concat) {
                for (auto it = args.rbegin(); it != args.rend(); ++it) {
                    const auto w = static_cast<unsigned>(g.valueWidth(*it));
                    if (i < w) return test(*it, i, expected, result, depth + 1);
                    i -= w;
                }
                return false;
            }
            if (kind == op::constant) {
                const auto c = literal(v);
                if (!c) return false;
                impossible |= ((*c >> i) & 1U) != expected;
                return true;
            }
        }
        if (g.valueWidth(v) > 64) return false;
        words.emplace(v.index, v);
        const auto [it, inserted] = result.emplace(Bit{v.index, i}, expected);
        impossible |= !inserted && it->second != expected;
        return true;
    }

    bool match(ValueId v, Product& result, unsigned depth = 0)
    {
        if (!budget || depth > 24 || !scalar(g, v) || g.valueWidth(v) != 1) return false;
        --budget;
        const auto id = g.valueDef(v);
        if (!id) return test(v, 0, true, result, depth);
        const auto kind = g.opKind(id);
        const auto a = g.opOperands(id);
        if (kind == op::bitAnd)
            return match(a[0], result, depth + 1) && match(a[1], result, depth + 1);
        if (kind == op::reduceAnd && scalar(g, a[0]) && g.valueWidth(a[0]) <= 64) {
            for (int i = 0; i < g.valueWidth(a[0]); ++i)
                if (!test(a[0], i, true, result, depth + 1)) return false;
            return true;
        }
        if (kind != op::eq) return test(v, 0, true, result, depth);
        if (!g.sameValueType(a[0], a[1])) return false;
        ValueId x = a[0];
        auto pattern = literal(a[1]);
        if (!pattern) {
            x = a[1];
            pattern = literal(a[0]);
        }
        if (!pattern) return false;
        uint64_t mask = ~uint64_t{0};
        const auto def = g.valueDef(x);
        if (def && g.opKind(def) == op::bitAnd) {
            const auto args = g.opOperands(def);
            if (!g.sameValueType(x, args[0]) || !g.sameValueType(x, args[1])) return false;
            if (auto m = literal(args[1])) {
                mask = *m;
                x = args[0];
            } else if (auto m = literal(args[0])) {
                mask = *m;
                x = args[1];
            } else return false;
        }
        impossible |= (*pattern & ~mask) != 0;
        for (int i = 0; i < g.valueWidth(x); ++i)
            if (((mask >> i) & 1) && !test(x, i, (*pattern >> i) & 1, result, depth + 1)) return false;
        return true;
    }
};

struct Output {
    OperationId id;
    std::vector<Product> rows;
};
using Term = std::tuple<uint64_t, uint64_t, unsigned>;
using State = std::vector<Term>;
struct Stage {
    unsigned start, count;
    std::vector<unsigned> entries;
};

// A state is the disjunction of the products that remain possible after
// reading a prefix of the input. Identical residual products share outputs.
State advanceState(const State& state, uint64_t mask, uint64_t input)
{
    State next;
    for (const auto& [m, p, out] : state)
        if ((input & m & mask) == (p & mask))
            next.emplace_back(m & ~uint64_t(mask), p & ~uint64_t(mask), out);
    std::sort(next.begin(), next.end());
    std::size_t size = 0;
    for (auto [m, p, out] : next) {
        if (size && std::get<0>(next[size - 1]) == m && std::get<1>(next[size - 1]) == p)
            std::get<2>(next[size - 1]) |= out;
        else next[size++] = {m, p, out};
    }
    next.resize(size);
    return next;
}

std::vector<Stage> buildTables(const State& initial, unsigned width)
{
    std::vector<State> states{initial};
    std::vector<Stage> stages;
    std::size_t work = 0;
    for (unsigned i = 0; i < width;) {
        const auto n = std::min(4U, width - i);
        const auto radix = 1U << n;
        const auto mask = uint64_t(radix - 1) << i;
        Stage stage{i, n, {}};
        std::map<State, unsigned> next;
        for (const auto& s : states) {
            work += radix * s.size();
            if (work > 2000000) return {};
            for (unsigned j = 0; j < radix; ++j) {
                auto row = advanceState(s, mask, uint64_t(j) << i);
                if (i + n == width)
                    stage.entries.push_back(row.empty() ? 0 : std::get<2>(row.front()));
                else
                    stage.entries.push_back(next.emplace(std::move(row), next.size()).first->second);
                if (next.size() > 1024) return {};
            }
        }
        stages.push_back(std::move(stage));
        states.resize(next.size());
        for (const auto& [s, index] : next) states[index] = s;
        i += n;
    }
    // Merge states with identical transitions from the last stage backwards.
    for (std::size_t i = stages.size() - 1; i; --i) {
        auto& stage = stages[i];
        const auto radix = 1U << stage.count;
        std::map<std::vector<unsigned>, unsigned> ids;
        std::vector<unsigned> compact, remap;
        for (auto it = stage.entries.begin(); it != stage.entries.end(); it += radix) {
            const auto [pos, fresh] = ids.emplace(std::vector<unsigned>(it, it + radix), ids.size());
            remap.push_back(pos->second);
            if (fresh) compact.insert(compact.end(), it, it + radix);
        }
        if (ids.size() > 256) return {};
        for (auto& x : stages[i - 1].entries) x = remap[x];
        stage.entries = std::move(compact);
    }
    return stages;
}

bool lowerTable(Graph& g, std::span<const Output> outputs, const std::map<uint32_t, ValueId>& words)
{
    std::map<Bit, unsigned> positions;
    for (auto& out : outputs)
        for (auto& row : out.rows)
            for (const auto& [bit, _] : row) positions.emplace(bit, 0);
    if (positions.size() > 64 || positions.empty()) return false;
    std::vector<Bit> ordered;
    for (const auto& [key, _] : positions) ordered.push_back(key);
    std::stable_sort(ordered.begin(), ordered.end(), [&](Bit a, Bit b) {
        return g.valueWidth(words.at(a.first)) > g.valueWidth(words.at(b.first));
    });
    unsigned count = 0;
    for (auto key : ordered) positions[key] = count++;
    State initial;
    for (unsigned i = 0; i < outputs.size(); ++i) {
        for (const auto& row : outputs[i].rows) {
            uint64_t m = 0, p = 0;
            for (const auto& [key, expected] : row) {
                const auto bit = uint64_t{1} << positions.at(key);
                m |= bit;
                if (expected) p |= bit;
            }
            initial.emplace_back(m, p, 1U << i);
        }
    }
    const auto stages = buildTables(initial, count);
    if (stages.empty()) return false;
    std::size_t bytes = 0;
    for (const auto& stage : stages) bytes += std::bit_ceil(stage.entries.size());
    if (bytes > 32768 || bytes > initial.size() * 16) return false;

    auto make = [&](OperationKind kind, int width, std::span<const ValueId> args, int elements = 0) {
        auto id = g.createTemporaryOperation(kind);
        LogicalType type{ValueType::Logic, width, false, LogicDomain::TwoState, {}};
        if (elements) type.shape.push_back(elements);
        auto result = g.createTemporaryValue(type);
        for (auto arg : args) g.addOperand(id, arg);
        g.addResult(id, result);
        core::detail::mergeFirrtlProvenance(g, id, outputs.front().id);
        return result;
    };
    std::vector<ValueId> input;
    for (auto key : ordered) {
        auto word = words.at(key.first);
        if (g.valueWidth(word) == 1) input.push_back(word);
        else {
            const auto v = make(op::sliceStatic, 1, std::span(&word, 1));
            g.setAttr(g.valueDef(v), "sliceStart", static_cast<int64_t>(key.second));
            g.setAttr(g.valueDef(v), "sliceEnd", static_cast<int64_t>(key.second));
            input.push_back(v);
        }
    }
    ValueId index{};
    for (const auto& stage : stages) {
        const auto size = std::bit_ceil(stage.entries.size());
        const auto width = std::bit_width(size - 1);
        std::vector<ValueId> parts;
        if (width > stage.count) parts.push_back(index);
        for (unsigned j = stage.count; j; --j) parts.push_back(input[stage.start + j - 1]);
        auto address = parts.size() == 1 ? parts.front() :
            make(op::concat, stage.count + (width > stage.count ? 8 : 0), parts);
        std::string literal = std::to_string(size * 8) + "'h";
        const char* digits = "0123456789abcdef";
        for (auto k = size; k; --k) {
            const auto x = k > stage.entries.size() ? 0 : stage.entries[k - 1];
            literal += digits[x >> 4];
            literal += digits[x & 15];
        }
        const auto table = make(op::constant, size * 8, {}, size);
        g.setAttr(g.valueDef(table), "constValue", literal);
        index = make(op::sliceArray, 8, std::array{table, address});
    }
    for (unsigned i = 0; i < outputs.size(); ++i) {
        const auto id = outputs[i].id;
        g.replaceOperands(id, std::span(&index, 1));
        g.setOpKind(id, op::sliceStatic);
        g.setAttr(id, "sliceStart", static_cast<int64_t>(i));
        g.setAttr(id, "sliceEnd", static_cast<int64_t>(i));
    }
    return true;
}
} // namespace

bool packDecoderTables(core::Graph& g, std::size_t threads, bool keepDeclared)
{
    if (g.metadata(fixedPointBodyMetadata) == core::AttributeValue(true)) return false;
    const auto blocked = protectedAssemblyOps(g);
    std::map<std::vector<uint32_t>, std::vector<Output>> groups;
    Products parser{g, {}};
    for (const auto id : g.operations()) {
        if (g.opKind(id) != op::reduceOr || blocked[id.index] ||
            (keepDeclared && g.isDeclaredSymbol(g.operationSymbol(id)))) continue;
        auto source = g.opOperands(id)[0];
        if (!scalar(g, source) || g.valueWidth(source) < 256 || g.valueWidth(source) > 2048 ||
            !scalar(g, g.opResults(id)[0])) continue;
        const auto concat = g.valueDef(source);
        if (!concat || g.opKind(concat) != op::concat) continue;
        Output out{id, {}};
        std::vector<uint32_t> keys;
        parser.budget = 200000;
        bool ok = true;
        for (auto term : g.opOperands(concat)) {
            Product row;
            parser.impossible = false;
            if (!parser.match(term, row)) { ok = false; break; }
            if (parser.impossible) continue;
            for (const auto& [bit, _] : row) keys.push_back(bit.first);
            out.rows.push_back(std::move(row));
        }
        if (!ok || out.rows.size() < 256) continue;
        std::sort(keys.begin(), keys.end());
        keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
        if (keys.size() <= 8 && !keys.empty()) groups[keys].push_back(std::move(out));
    }
    bool changed = false;
    for (auto& [_, group] : groups) {
        for (std::size_t pos = 0; pos < group.size(); pos += 8) {
            const auto count = std::min<std::size_t>(group.size() - pos, 8);
            if (count >= 2) changed |= lowerTable(g, std::span(group).subspan(pos, count), parser.words);
        }
    }
    if (changed) {
        eliminateDeadCode(g, threads, false, keepDeclared);
        refreshReadAccesses(g);
        partition::annotateDecodeFamilies(g);
    }
    return changed;
}
} // namespace wolvrix::lib::transform::simplify
