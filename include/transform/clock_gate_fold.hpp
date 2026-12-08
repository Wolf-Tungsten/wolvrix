#pragma once

#include "core/transform.hpp"

namespace wolvrix::lib::transform
{

    class ClockGateFoldPass : public Pass
    {
    public:
        ClockGateFoldPass();

        PassResult run() override;
    };

} // namespace wolvrix::lib::transform
