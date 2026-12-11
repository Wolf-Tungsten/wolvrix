#pragma once

#include "core/wolvrix.hpp"

#include "slang/numeric/SVInt.h"

namespace wolvrix::lib::core::sample_replay {

struct Object {
    std::string category;
    std::string key;
    std::string name;
    std::string reason;
    uint32_t bits = 0;
    uint32_t leafBits = 0;
};

using Payload = std::vector<uint8_t>;
using Snapshot = std::vector<std::optional<Payload>>;

struct ExternalReturn {
    uint32_t object;
    std::optional<Payload> value;
};

enum class Issue {
    None,
    MissingSemantics,
    Event,
    MultipleWrites,
    External,
    MissingRecording,
    StateValue
};

std::string_view issueName(Issue issue) noexcept;

struct PhaseInput {
    const Snapshot& initial;
    const Snapshot& inputs;
    std::span<const ExternalReturn> external;
};

struct PhaseResult {
    // Index zero corresponds to v:1 in the serialized checkpoint.
    std::vector<std::optional<slang::SVInt>> values;
    // String constants use sparse slots in the same order. Views remain valid
    // while the replay plan is alive.
    std::vector<std::pair<uint32_t, std::string_view>> textValues;
    Snapshot final;
    std::vector<Issue> stateIssues;
    std::vector<uint32_t> writes;
    std::map<std::string, uint64_t> missingOperations;
};

struct Mismatch {
    uint32_t object;
    Issue reason;
};

class ReplayPlan {
public:
    // The graph must outlive the immutable plan and its phase evaluations.
    ReplayPlan(const Graph& graph, std::vector<Object> objects);

    std::size_t valueCount() const noexcept;
    // One-based checkpoint operation ordinal for a recorded state declaration,
    // or zero for inputs, detector history and other non-state objects.
    uint32_t stateDeclarationOrdinal(std::size_t object) const;
    PhaseResult replay(const PhaseInput& input) const;
    std::vector<Mismatch> verify(const PhaseResult& result, const Snapshot& expected,
                                 std::span<const uint32_t> recordedWrites) const;

private:
    struct Implementation;
    std::shared_ptr<const Implementation> implementation_;
};

} // namespace wolvrix::lib::core::sample_replay
