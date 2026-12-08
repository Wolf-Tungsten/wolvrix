#pragma once

#include "transform/grhsim-partition/partition.hpp"

#include <fstream>
#include <functional>
#include <memory>

namespace wolvrix::lib::transform::partition {

// Phase counts are an optional inspection artifact. They are kept outside
// the schedule so checkpoints and the partition algorithm stay independent.
class StructurePhases {
public:
    struct InitialSource {
        uint32_t interval;
        WakeSources fingerprint;
    };

    explicit StructurePhases(const core::Graph& graph);
    ~StructurePhases();

    void record(std::string_view phase, const Schedule& schedule);
    void record(std::string_view phase, std::span<const Node> nodes);
    void record(std::string_view phase, std::span<const core::OperationId> operations);
    void recordCones(const Cones& cones);
    void recordOwned(std::string_view phase, const Schedule& schedule, std::span<const uint32_t> owners);
    void recordInitialExamples(const Schedule& schedule,
                               const std::function<InitialSource(core::OperationId)>& source = {});
    void recordFinal(const Schedule& schedule);
    bool hasExamples() const;

private:
    struct Instances;
    void record(std::string_view phase, std::size_t count);

    std::ofstream output_;
    std::unique_ptr<Instances> instances_;
};

} // namespace wolvrix::lib::transform::partition
