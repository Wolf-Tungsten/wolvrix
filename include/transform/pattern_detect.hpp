#ifndef WOLVRIX_TRANSFORM_PATTERN_DETECT_HPP
#define WOLVRIX_TRANSFORM_PATTERN_DETECT_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform {

struct PatternDetectOptions {
    std::string top;
    bool twoStateSemantics = false;
};

// Detect safe, local expression patterns in an unpartitioned ordinary GRH.
// Liveness cleanup remains an explicit caller-owned DCE boundary.
class PatternDetectPass final : public core::Pass {
public:
    explicit PatternDetectPass(PatternDetectOptions options = {});

    core::PassResult run() override;

private:
    PatternDetectOptions options_;
};

} // namespace wolvrix::lib::transform

#endif
