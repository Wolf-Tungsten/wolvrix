#pragma once

#include "core/generation_options.hpp"
#include "core/wolvrix.hpp"

#include <cstdlib>
#include <fnmatch.h>
#include <string>
#include <string_view>
#include <vector>

namespace wolvrix::lib::ingest {

inline std::string_view moduleCoverage(std::string_view module) {
    const char* kinds = core::generationOption("coverage");
    if (!kinds) return {};
    if (auto* skip = core::generationOption("coverage-skip-module"); skip && module == skip) return {};
    const char* filter = core::generationOption("coverage-modules");
    if (!filter) return kinds;
    std::string_view patterns(filter);
    while (!patterns.empty()) {
        const auto end = patterns.find('\n');
        if (!fnmatch(std::string(patterns.substr(0, end)).c_str(), std::string(module).c_str(), 0)) return kinds;
        if (end == patterns.npos) break;
        patterns.remove_prefix(end + 1);
    }
    return {};
}

enum class ConditionOp { And, Or, Parity };

// Bound the truth table for long parity chains by retaining nested groups.
inline constexpr size_t maxParityInputs = 10;

// The caller supplies graph operations (SV) or Boolean guards (FIRRTL).
template<class Id, class And, class Not, class Emit>
void conditionPatterns(ConditionOp op, const std::vector<Id>& inputs, std::string pattern,
                       And both, Not invert, Emit emit) {
    const auto n = inputs.size();
    if (!n) return;
    std::vector<size_t> positions;
    for (size_t i = 0; i < pattern.size(); ++i)
        if (pattern[i] != '-') positions.push_back(i);
    std::vector<Id> zeros;
    for (auto input : inputs) zeros.push_back(invert(input));
    if (op == ConditionOp::Parity) {
        auto visit = [&](auto&& self, size_t index, Id path) -> void {
            if (index == n) {
                emit(pattern, path);
                return;
            }
            for (char bit : {'0', '1'}) {
                pattern[positions[index]] = bit;
                const auto term = bit == '1' ? inputs[index] : zeros[index];
                self(self, index + 1, index ? both(path, term) : term);
            }
        };
        visit(visit, 0, inputs.front());
        return;
    }
    // Share prefix and suffix predicates across all single-input changes.
    const bool all = op == ConditionOp::And;
    const auto& base = all ? inputs : zeros;
    const auto& flipped = all ? zeros : inputs;
    std::vector<Id> prefix{base.front()};
    for (size_t i = 1; i < n; ++i) prefix.push_back(both(prefix.back(), base[i]));
    for (auto i : positions) pattern[i] = all ? '1' : '0';
    emit(pattern, prefix.back());
    auto suffix = base.back();
    for (size_t i = n; i-- > 0;) {
        auto path = i ? both(prefix[i - 1], flipped[i]) : flipped[i];
        if (i + 1 < n) {
            path = both(path, suffix);
            if (i) suffix = both(base[i], suffix);
        }
        pattern[positions[i]] = all ? '0' : '1';
        emit(pattern, path);
        pattern[positions[i]] = all ? '1' : '0';
    }
}

inline void nameCoverageSite(core::Graph& graph, core::OperationId task) {
    // A named operation carries its instance path through hierarchy flattening.
    std::string symbol = "__grh_cov_site_" + std::to_string(task.index);
    while (graph.lookupSymbol(symbol).valid()) symbol += '_';
    graph.setOpSymbol(task, graph.internSymbol(symbol));
}

} // namespace wolvrix::lib::ingest
