#ifndef WOLVRIX_TRANSFORM_GRHSIM_SPLIT_EVENT_OUTPUT_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_SPLIT_EVENT_OUTPUT_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform::grhsim {

struct SplitEventOutputOptions {
    std::string top;
};

class SplitEventOutputPass final : public core::Pass {
public:
    explicit SplitEventOutputPass(SplitEventOutputOptions options = {});
    core::PassResult run() override;
private:
    SplitEventOutputOptions options_;
};

}
#endif
