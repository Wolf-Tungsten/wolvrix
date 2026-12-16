#ifndef WOLVRIX_TRANSFORM_GRH_TO_GRHSIM_HPP
#define WOLVRIX_TRANSFORM_GRH_TO_GRHSIM_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform::grhsim {

struct GrhToGrhsimOptions {
    std::string top;
    core::LogicDomain logicDomain = core::LogicDomain::TwoState;
};

class GrhToGrhsimPass final : public core::Pass {
public:
    explicit GrhToGrhsimPass(GrhToGrhsimOptions options = {});
    core::PassResult run() override;

private:
    GrhToGrhsimOptions options_;
};

} // namespace wolvrix::lib::transform::grhsim

#endif
