#ifndef WOLVRIX_TRANSFORM_GRHSIM_GUIDE_MODEL_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_GUIDE_MODEL_HPP

#include "core/transform.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace wolvrix::lib::transform::partition {
class EventAnalysis;
struct Event;
}

namespace wolvrix::lib::transform::guide {

struct BitView {
    // Sample i is bit i % 64 of word i / 64. Unused high bits are ignored.
    // The span must cover all samples.
    std::span<const std::uint64_t> words;
    std::size_t samples = 0;
};

// Zero samples represent one virtual cycle in which every record is active.
// Both operands of a binary query must refer to the same sampling window.
std::size_t count(BitView bits) noexcept;
std::size_t countOr(BitView lhs, BitView rhs) noexcept;
std::size_t countAndNot(BitView lhs, BitView rhs) noexcept;
std::size_t countAnd(BitView lhs, BitView rhs) noexcept;
double frequency(std::size_t activeCycles, std::size_t samples) noexcept;

struct ClusterEvents {
    std::span<const partition::Event> domains;
    std::span<const std::uint32_t> byComputeUnit;
};

class Model {
public:
    // The files must originate from this exact simplified graph. Record keys
    // are dense serialization ordinals and are mapped back to live IDs.
    static Model load(const core::Graph& graph, const std::filesystem::path& samplePrefix);

    std::size_t sampleCount() const noexcept;
    BitView chg(core::ValueId value) const noexcept;
    BitView need(core::OperationId operation) const noexcept;
    BitView tru(core::ValueId condition) const noexcept;
    std::size_t size(core::OperationId operation) const noexcept;
    std::size_t size(core::OperationKind kind, std::size_t width) const noexcept;

    double executionFrequency(core::OperationId operation) const noexcept;
    double mergedWakeFrequency(core::OperationId lhs, core::OperationId rhs) const noexcept;
    std::size_t companionCycles(core::OperationId wake, core::OperationId companion) const noexcept;
    double guardedExecutionFrequency(core::OperationId operation, core::ValueId condition) const noexcept;

private:
    struct Data;
    struct EventNeeds;
    friend Model buildPredefinedModel(const core::Graph& graph);
    friend void foldEventNeeds(Model&, const core::Graph&, const partition::EventAnalysis&,
                               std::span<const core::OperationId>, ClusterEvents);
    friend void inheritClonedRecords(Model& model, core::OperationId original, core::OperationId clone,
                                     core::ValueId originalResult, core::ValueId cloneResult);
    std::shared_ptr<Data> data_;
    std::shared_ptr<EventNeeds> eventNeeds_;
};

// Fold raw activity independently in each sample window using the canonical Z1 events.
// Other Model copies retain their own need views.
void foldEventNeeds(Model& model, const core::Graph& graph, const partition::EventAnalysis& events,
                    std::span<const core::OperationId> compute, ClusterEvents clusters = {});

// The records of a pure single-result clone are identical to those of its original.
void inheritClonedRecords(Model& model, core::OperationId original, core::OperationId clone,
                          core::ValueId originalResult, core::ValueId cloneResult);
std::string modelSessionKey(const core::Graph& graph);
std::unique_ptr<core::Pass> makeGuideModelPass(std::span<const std::string_view> arguments,
                                               std::string& error);

} // namespace wolvrix::lib::transform::guide

#endif
