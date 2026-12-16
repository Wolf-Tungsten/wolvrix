#ifndef WOLVRIX_TRANSFORM_GRHSIM_SPLIT_COMPUTE_NBA_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_SPLIT_COMPUTE_NBA_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform::grhsim {

class SplitComputeNbaPass final : public core::Pass {
public:
    explicit SplitComputeNbaPass(std::string top = {}, bool foldScalarWrites = true);
    core::PassResult run() override;

private:
    std::string top_;
    bool foldScalarWrites_;
};

} // namespace wolvrix::lib::transform::grhsim

#endif
