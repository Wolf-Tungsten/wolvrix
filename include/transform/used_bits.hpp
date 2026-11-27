#ifndef WOLVRIX_TRANSFORM_USED_BITS_HPP
#define WOLVRIX_TRANSFORM_USED_BITS_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform {

struct UsedBitsOptions {
    std::string top;
    bool twoState = false;
};

// Run the GSIM-style backward used-bit analysis as a standalone pass.  The
// default intentionally does not treat declared symbols as liveness roots;
// ports, effects and state accesses remain observable roots.
class UsedBitsPass final : public core::Pass {
public:
    explicit UsedBitsPass(UsedBitsOptions options = {});
    core::PassResult run() override;

private:
    UsedBitsOptions options_;
};

} // namespace wolvrix::lib::transform

#endif
