#pragma once

#include "core/transform.hpp"

namespace wolvrix::lib::transform
{

    class ClockGateFoldPass : public core::Pass
    {
    public:
        ClockGateFoldPass();

        core::PassResult run() override;
    };

} // namespace wolvrix::lib::transform
