#pragma once

#include "transform/grhsim-partition/partition.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <stdexcept>

namespace wolvrix::lib::transform::partition {

// Phase counts are an optional inspection artifact. They are kept outside
// the schedule so checkpoints and the partition algorithm stay independent.
class StructurePhases {
public:
    StructurePhases() {
        if (const char* path = std::getenv("WOLVRIX_GRHSIM_STRUCTURE_PHASES"); path && *path) {
            output_.open(path, std::ios::app);
            if (!output_)
                throw std::runtime_error("Cannot open partition structure phase output");
        }
    }

    void record(std::string_view phase, std::size_t count) {
        if (output_.is_open()) {
            output_ << phase << '\t' << count << '\n';
            output_.flush();
            if (!output_)
                throw std::runtime_error("Cannot write partition structure phase output");
        }
    }

    void record(std::string_view phase, const Schedule& schedule) {
        if (output_.is_open())
            record(phase, std::ranges::count_if(schedule.nodes, [](const Node& node) {
                return !node.members.empty();
            }));
    }

    bool enabled() const { return output_.is_open(); }

    void record(std::string_view phase, const Cones& cones) {
        if (output_.is_open())
            record(phase, std::ranges::count_if(cones.operations, [](const auto& entry) {
                return entry.second == Cone::Compute;
            }));
    }

private:
    std::ofstream output_;
};

} // namespace wolvrix::lib::transform::partition
