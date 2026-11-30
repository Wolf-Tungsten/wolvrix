#pragma once

#include "core/transform.hpp"

namespace wolvrix::lib::transform {

struct EventExemptionOptions {
    std::string top;
    std::string clockPort = "clock";
    std::string resetPort = "reset";
};

class EventExemptionPass final : public core::Pass {
public:
    explicit EventExemptionPass(EventExemptionOptions options = {});
    core::PassResult run() override;

private:
    EventExemptionOptions options_;
};

} // namespace wolvrix::lib::transform
