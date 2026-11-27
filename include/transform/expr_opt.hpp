#ifndef WOLVRIX_TRANSFORM_EXPR_OPT_HPP
#define WOLVRIX_TRANSFORM_EXPR_OPT_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform {

struct ExprOptOptions {
    std::string top;
    bool twoState = false;
};

// The narrow expression-tree cleanup that follows the first GSIM DCE.  The
// pass deliberately has its own identity so that its cost and graph delta can
// be measured independently from the broader fixed-point simplifier.
class ExprOptPass final : public core::Pass {
public:
    explicit ExprOptPass(ExprOptOptions options = {});
    core::PassResult run() override;

private:
    ExprOptOptions options_;
};

} // namespace wolvrix::lib::transform

#endif
