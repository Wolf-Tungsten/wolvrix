#ifndef WOLVRIX_TRANSFORM_WRITE_COVERAGE_HPP
#define WOLVRIX_TRANSFORM_WRITE_COVERAGE_HPP

#include "core/wolvrix.hpp"
#include "dialect/grh/builders.hpp"
#include "ingest/node_attributes.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::detail {

// This analysis only filters the liveness seed list. The normal DCE sweep
// erases dead writers and their exclusive enable/data cones afterwards.
class RegisterWriteCoverage {
    using ValueId = core::ValueId;
    using OperationId = core::OperationId;
    using Kind = core::OperationKind;
    struct Term {
        uint64_t one = 0, zero = 0;
        bool operator==(const Term &) const = default;
    };
    using Dnf = std::vector<Term>;
    struct Truth { Dnf one, zero; };
    struct Expression {
        Kind kind;
        core::LogicalType type;
        std::vector<uint32_t> operands;
        std::vector<std::pair<std::string, core::AttributeValue>> attrs;
        bool operator==(const Expression &) const = default;
    };
    struct ExpressionHash {
        std::size_t operator()(const Expression &expression) const noexcept {
            std::size_t hash = static_cast<std::size_t>(expression.kind);
            for (const auto operand : expression.operands)
                hash ^= operand + 0x9e3779b9u + (hash << 6) + (hash >> 2);
            return hash;
        }
    };
    const core::Graph &graph_;
    bool failed_ = false;
    unsigned work_ = 0;
    uint32_t nextIdentity_ = 1;
    std::unordered_map<ValueId, uint32_t, core::ValueIdHash> identities_;
    std::unordered_map<Expression, uint32_t, ExpressionHash> expressions_;
    std::unordered_map<uint32_t, unsigned> atoms_;
    std::unordered_map<ValueId, Truth, core::ValueIdHash> truths_;

    bool step() {
        if (++work_ > 100000) failed_ = true;
        return !failed_;
    }
    static bool subsumes(Term weak, Term strong) {
        return (weak.one & strong.one) == weak.one &&
               (weak.zero & strong.zero) == weak.zero;
    }
    bool insert(Dnf &dnf, Term term) {
        if (!step() || (term.one & term.zero)) return false;
        for (const auto existing : dnf) {
            if (!step() || subsumes(existing, term)) return false;
        }
        std::erase_if(dnf, [&](Term existing) { return subsumes(term, existing); });
        if (dnf.size() >= 64) { failed_ = true; return false; }
        dnf.push_back(term);
        return true;
    }
    void simplify(Dnf &dnf) {
        // Simulation predicates are Boolean regardless of frontend metadata.
        bool changed = true;
        while (changed && !failed_) {
            changed = false;
            for (std::size_t i = 0; i < dnf.size() && !changed && !failed_; ++i) {
                for (std::size_t j = i + 1; j < dnf.size() && !failed_; ++j) {
                    if (!step()) break;
                    const auto a = dnf[i], b = dnf[j];
                    const auto conflict = (a.one & b.zero) | (a.zero & b.one);
                    if (std::popcount(conflict) != 1) continue;
                    if (insert(dnf, {(a.one | b.one) & ~conflict,
                                     (a.zero | b.zero) & ~conflict})) {
                        changed = true;
                        break;
                    }
                }
            }
        }
    }
    Dnf either(Dnf left, const Dnf &right) {
        for (const auto term : right) insert(left, term);
        simplify(left);
        return left;
    }
    Dnf both(const Dnf &left, const Dnf &right) {
        Dnf result;
        for (const auto a : left)
            for (const auto b : right) insert(result, {a.one | b.one, a.zero | b.zero});
        simplify(result);
        return result;
    }
    bool covers(const Dnf &later, const Dnf &earlier) {
        for (const auto term : earlier) {
            bool matched = false;
            for (const auto candidate : later) {
                if (!step()) return false;
                if (subsumes(candidate, term)) { matched = true; break; }
            }
            if (!matched) return false;
        }
        return true;
    }
    static bool structuralKind(Kind kind) {
        switch (kind) {
        case wolvrix::lib::dialect::grh::op::constant: case wolvrix::lib::dialect::grh::op::registerReadPort:
        case wolvrix::lib::dialect::grh::op::eq: case wolvrix::lib::dialect::grh::op::ne: case wolvrix::lib::dialect::grh::op::caseEq: case wolvrix::lib::dialect::grh::op::caseNe:
        case wolvrix::lib::dialect::grh::op::lt: case wolvrix::lib::dialect::grh::op::le: case wolvrix::lib::dialect::grh::op::gt: case wolvrix::lib::dialect::grh::op::ge:
        case wolvrix::lib::dialect::grh::op::bitAnd: case wolvrix::lib::dialect::grh::op::bitOr: case wolvrix::lib::dialect::grh::op::bitXor: case wolvrix::lib::dialect::grh::op::bitXnor:
        case wolvrix::lib::dialect::grh::op::bitNot: case wolvrix::lib::dialect::grh::op::logicAnd: case wolvrix::lib::dialect::grh::op::logicOr:
        case wolvrix::lib::dialect::grh::op::logicNot: case wolvrix::lib::dialect::grh::op::reduceAnd: case wolvrix::lib::dialect::grh::op::reduceOr:
        case wolvrix::lib::dialect::grh::op::reduceXor: case wolvrix::lib::dialect::grh::op::reduceNor: case wolvrix::lib::dialect::grh::op::reduceNand:
        case wolvrix::lib::dialect::grh::op::reduceXnor: case wolvrix::lib::dialect::grh::op::concat: case wolvrix::lib::dialect::grh::op::sliceStatic:
        case wolvrix::lib::dialect::grh::op::mux: case wolvrix::lib::dialect::grh::op::assign:
            return true;
        default: return false;
        }
    }
    uint32_t identity(ValueId value, unsigned depth = 0) {
        if (const auto it = identities_.find(value); it != identities_.end()) return it->second;
        // Beyond the structural budget, exact Value identity remains safe.
        const auto unique = nextIdentity_++;
        identities_.emplace(value, unique);
        if (depth >= 32 || identities_.size() > 512) return unique;
        const auto operation = graph_.valueDef(value);
        if (!operation.valid() || !structuralKind(graph_.opKind(operation)) ||
            graph_.opResults(operation).size() != 1) return unique;
        const auto args = graph_.opOperands(operation);
        const auto type = graph_.valueLogicalType(value);
        if (graph_.opKind(operation) == wolvrix::lib::dialect::grh::op::assign && args.size() == 1 &&
            graph_.valueLogicalType(args[0]) == type) {
            const auto source = identity(args[0], depth + 1);
            identities_[value] = source;
            return source;
        }
        Expression key{graph_.opKind(operation), type, {}, {}};
        for (const auto arg : args) key.operands.push_back(identity(arg, depth + 1));
        for (const auto attr : graph_.opAttrRange(operation)) {
            if (attr.key() == "originModules" || ingest::node::isAttribute(attr.key())) continue;
            key.attrs.emplace_back(std::string(attr.key()), attr.value().toOwned());
        }
        std::sort(key.attrs.begin(), key.attrs.end(),
                  [](const auto &a, const auto &b) { return a.first < b.first; });
        // Hashes only select candidates; full typed expressions establish equality.
        const auto it = expressions_.try_emplace(std::move(key), unique).first;
        identities_[value] = it->second;
        return it->second;
    }
    Truth atom(ValueId value) {
        const auto id = identity(value);
        const auto it = atoms_.try_emplace(id, static_cast<unsigned>(atoms_.size())).first;
        if (atoms_.size() > 64) { failed_ = true; return {}; }
        const auto bit = uint64_t{1} << it->second;
        return {{{bit, 0}}, {{0, bit}}};
    }
    Truth truth(ValueId value, unsigned depth = 0) {
        if (const auto it = truths_.find(value); it != truths_.end()) return it->second;
        if (!step() || truths_.size() >= 256) { failed_ = true; return {}; }
        const auto finish = [&](Truth result) {
            truths_.emplace(value, result);
            return result;
        };
        if (depth >= 32 || graph_.valueType(value) != core::ValueType::Logic ||
            graph_.valueWidth(value) != 1 || !graph_.valueShape(value).empty())
            return finish(atom(value));
        const auto operation = graph_.valueDef(value);
        if (!operation.valid()) return finish(atom(value));
        const auto kind = graph_.opKind(operation);
        const auto args = graph_.opOperands(operation);
        if (kind == wolvrix::lib::dialect::grh::op::constant) {
            const auto attr = graph_.opAttrRange(operation).find("constValue");
            const auto literal = attr ? attr->value().get<std::string>() : std::nullopt;
            if (literal) {
                try {
                    auto bits = *literal == "'1" ? slang::SVInt(1, 1, false) :
                        *literal == "'0" ? slang::SVInt(1, 0, false) :
                        slang::SVInt::fromString(*literal).resize(1);
                    bits.flattenUnknowns();
                    return finish(bits.isEven() ? Truth{{}, {{}}} : Truth{{{}}, {}});
                } catch (const std::exception &) {}
            }
            return finish(atom(value));
        }
        if (kind == wolvrix::lib::dialect::grh::op::assign && args.size() == 1 &&
            graph_.valueLogicalType(args[0]) == graph_.valueLogicalType(value))
            return finish(truth(args[0], depth + 1));
        for (const auto arg : args) {
            if (graph_.valueType(arg) != core::ValueType::Logic || graph_.valueWidth(arg) != 1 ||
                !graph_.valueShape(arg).empty())
                return finish(atom(value));
        }
        if ((kind == wolvrix::lib::dialect::grh::op::bitNot || kind == wolvrix::lib::dialect::grh::op::logicNot) && args.size() == 1) {
            auto result = truth(args[0], depth + 1);
            std::swap(result.one, result.zero);
            return finish(std::move(result));
        }
        if ((kind == wolvrix::lib::dialect::grh::op::bitAnd || kind == wolvrix::lib::dialect::grh::op::logicAnd ||
             kind == wolvrix::lib::dialect::grh::op::bitOr || kind == wolvrix::lib::dialect::grh::op::logicOr) && args.size() == 2) {
            const auto a = truth(args[0], depth + 1), b = truth(args[1], depth + 1);
            if (kind == wolvrix::lib::dialect::grh::op::bitAnd || kind == wolvrix::lib::dialect::grh::op::logicAnd)
                return finish({both(a.one, b.one), either(a.zero, b.zero)});
            return finish({either(a.one, b.one), both(a.zero, b.zero)});
        }
        if (kind == wolvrix::lib::dialect::grh::op::mux && args.size() == 3) {
            const auto c = truth(args[0], depth + 1), a = truth(args[1], depth + 1),
                       b = truth(args[2], depth + 1);
            return finish({either(both(c.one, a.one), both(c.zero, b.one)),
                           either(both(c.one, a.zero), both(c.zero, b.zero))});
        }
        return finish(atom(value));
    }
    ValueId stripAssign(ValueId value) const {
        for (unsigned depth = 0; depth < 32; ++depth) {
            const auto op = graph_.valueDef(value);
            if (!op.valid() || graph_.opKind(op) != wolvrix::lib::dialect::grh::op::assign) break;
            const auto args = graph_.opOperands(op);
            if (args.size() != 1 || graph_.valueLogicalType(args[0]) != graph_.valueLogicalType(value)) break;
            value = args[0];
        }
        return value;
    }

public:
    explicit RegisterWriteCoverage(const core::Graph &graph) : graph_(graph) {}

    std::size_t prune(std::string_view symbol, OperationId declaration,
                      std::vector<OperationId> &ports) {
        if (ports.size() < 2 || ports.size() > 64 || !declaration.valid() ||
            graph_.opKind(declaration) != wolvrix::lib::dialect::grh::op::registerDecl) return 0;
        core::LogicalType type;
        try { type = ::wolvrix::lib::dialect::grh::stateLogicalType(graph_, declaration); }
        catch (const std::exception &) { return 0; }
        if (type.kind != core::ValueType::Logic || !type.shape.empty()) return 0;
        struct Writer {
            OperationId id;
            int64_t order;
            ValueId enable, data;
            std::vector<ValueId> events;
            std::vector<std::string> edges;
            Dnf enabled;
            bool known = false;
            bool removed = false;
        };
        std::vector<Writer> writers;
        for (const auto port : ports) {
            // Partial masks and indexed destinations require a separate bit/
            // address coverage proof; exclude their entire storage family.
            if (graph_.opKind(port) != wolvrix::lib::dialect::grh::op::registerWritePort) return 0;
            const auto attrs = graph_.opAttrRange(port);
            const auto orderAttr = attrs.find("writerOrder"), edgesAttr = attrs.find("eventEdge");
            const auto order = orderAttr ? orderAttr->value().get<int64_t>() : std::nullopt;
            const auto edges = edgesAttr ? edgesAttr->value().get<std::vector<std::string>>() : std::nullopt;
            const auto args = graph_.opOperands(port);
            if (!order || *order < 0 || !edges || edges->empty() || args.size() != 2 + edges->size() ||
                graph_.valueLogicalType(args[1]) != type || graph_.valueWidth(args[0]) != 1 ||
                graph_.valueType(args[0]) != core::ValueType::Logic || !graph_.valueShape(args[0]).empty())
                return 0;
            Writer writer{port, *order, args[0], args[1], {}, {}, {}, false, false};
            for (std::size_t i = 2; i < args.size(); ++i) writer.events.push_back(stripAssign(args[i]));
            for (const auto edge : *edges) writer.edges.emplace_back(edge);
            writers.push_back(std::move(writer));
        }
        std::sort(writers.begin(), writers.end(), [](const Writer &a, const Writer &b) { return a.order < b.order; });
        for (std::size_t i = 1; i < writers.size(); ++i)
            if (writers[i - 1].order == writers[i].order) return 0;
        for (std::size_t j = 0; j < writers.size(); ++j) {
            auto &writer = writers[j];
            writer.enabled = truth(writer.enable).one;
            // A failed predicate is unknown, never a disabled writer. Keep
            // proofs already completed before this later, complex guard.
            if (failed_) break;
            writer.known = true;
            for (std::size_t i = 0; i < j; ++i) {
                auto &earlier = writers[i];
                if (earlier.removed || !earlier.known || earlier.events != writer.events ||
                    earlier.edges != writer.edges) continue;
                const bool covered = covers(writer.enabled, earlier.enabled);
                if (failed_) break;
                if (covered) earlier.removed = true;
            }
            if (failed_) break;
        }
        // Completed DNFs retain their atom identities. Do not reuse any
        // partially built truth-cache entry after a budget failure; the
        // remaining union proofs consume the original, unreset work budget.
        truths_.clear();
        failed_ = false;
        for (std::size_t i = writers.size(); i-- > 0;) {
            auto &writer = writers[i];
            if (writer.removed || !writer.known) continue;
            if (writer.enabled.empty()) { writer.removed = true; continue; }
            if (work_ >= 100000) break;
            Dnf covered;
            for (std::size_t j = i + 1; j < writers.size(); ++j) {
                if (writers[j].removed || !writers[j].known || writers[j].events != writer.events ||
                    writers[j].edges != writer.edges) continue;
                covered = either(std::move(covered), writers[j].enabled);
                if (failed_) break;
            }
            if (failed_) break;
            const bool fullyCovered = covers(covered, writer.enabled);
            if (failed_) break;
            writer.removed = fullyCovered;
        }
        bool earlierSurvives = false;
        for (auto &writer : writers) {
            if (writer.removed) continue;
            const auto data = stripAssign(writer.data);
            const auto read = graph_.valueDef(data);
            const auto storage = read.valid() && graph_.opKind(read) == wolvrix::lib::dialect::grh::op::registerReadPort ?
                graph_.opAttrRange(read).find("regSymbol") : std::nullopt;
            const auto name = storage ? storage->value().get<std::string>() : std::nullopt;
            // Qold is a real overwrite after another active writer. Only a
            // leading readback is a noop, even across different event domains.
            if (!earlierSurvives && name && *name == symbol) writer.removed = true;
            else earlierSurvives = true;
        }
        std::vector<OperationId> kept;
        kept.reserve(ports.size());
        for (const auto &writer : writers) if (!writer.removed) kept.push_back(writer.id);
        const auto removed = ports.size() - kept.size();
        if (removed) ports.swap(kept);
        return removed;
    }
};

inline std::size_t pruneShadowedRegisterWrites(const core::Graph &graph, std::string_view symbol,
                                             core::OperationId declaration,
                                             std::vector<core::OperationId> &ports) {
    return RegisterWriteCoverage(graph).prune(symbol, declaration, ports);
}

} // namespace wolvrix::lib::transform::detail

#endif
