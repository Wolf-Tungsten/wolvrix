#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace wolvrix::svvm {

// Directions are relative to the testbench. The host owns the clock.
enum class Direction { Clock, Sample, Drive };
struct Port {
    std::string name;
    Direction direction;
    unsigned width;
};

enum class Event { Start, Rising, Falling };

// One instance owns one elaborated testbench. Drive values are staged in the
// caller's port vector. The host alone decides when to evaluate the DUT.
class EdgeVm {
public:
    EdgeVm(std::string_view source, std::string_view file, std::span<const Port> ports,
           std::span<const std::filesystem::path> packages = {});
    ~EdgeVm();

    // Resume each eligible process once, until its next wait or completion.
    // Return true when all initial blocks have finished.
    bool resume(Event event, std::span<std::uint64_t> values, std::size_t budget = 100000);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace wolvrix::svvm
