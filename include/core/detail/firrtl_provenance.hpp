#pragma once

#include "core/wolvrix.hpp"

#include <cstdint>
#include <vector>

namespace wolvrix::lib::core::detail {

struct FirrtlSource {
    std::string file;
    std::string module;
    std::string instance;
    uint32_t line = 0;
    std::string scala;

    bool operator==(const FirrtlSource&) const = default;
};

struct FirrtlProvenance {
    std::vector<FirrtlSource> sources;
    uint64_t truncated = 0;
    bool synthetic = false;
};

struct FirrtlCoverage {
    uint64_t operations = 0;
    uint64_t sourced = 0;
    uint64_t synthetic = 0;
    uint64_t missing = 0;
    uint64_t truncated = 0;
};

inline constexpr std::string_view firrtlProvenanceKey = "grhsim.firrtl.provenance";
inline constexpr std::string_view firrtlTruncationKey = "grhsim.firrtl.provenance-truncated";
inline constexpr std::string_view firrtlSyntheticKey = "grhsim.firrtl.provenance-synthetic";
inline constexpr std::string_view firrtlInstanceKey = "grhsim.firrtl.provenance-instance";

inline bool isFirrtlProvenanceKey(std::string_view key) {
    return key == firrtlProvenanceKey || key == firrtlTruncationKey || key == firrtlSyntheticKey ||
           key == firrtlInstanceKey;
}

bool firrtlProvenanceEnabled();
FirrtlProvenance firrtlProvenance(const Graph& graph, OperationId operation);
FirrtlProvenance firrtlValueProvenance(const Graph& graph, ValueId value,
                                       std::string_view instance = {});
void mergeFirrtlProvenance(FirrtlProvenance& target, const FirrtlProvenance& source);
void mergeFirrtlProvenance(Graph& target, OperationId op, const Graph& source, OperationId sourceOp,
                          std::string_view instance = {}, bool synthetic = false);
inline void mergeFirrtlProvenance(Graph& graph, OperationId op, OperationId source,
                                 bool synthetic = false) {
    mergeFirrtlProvenance(graph, op, graph, source, {}, synthetic);
}
void addFirrtlProvenance(Graph& graph, OperationId op, const FirrtlProvenance& source,
                        bool synthetic = false);
void copyFirrtlProvenance(Graph& target, OperationId op, const Graph& source, OperationId sourceOp);
void setFirrtlInstance(Graph& graph, OperationId op, std::string_view module, std::string_view instance);
void relocateFirrtlInstance(Graph& graph, OperationId op, std::string_view module, std::string_view instance);
void markFirrtlSynthetic(Graph& graph, OperationId operation, std::span<const ValueId> servedValues);
FirrtlCoverage firrtlCoverage(const Graph& graph);

} // namespace wolvrix::lib::core::detail
