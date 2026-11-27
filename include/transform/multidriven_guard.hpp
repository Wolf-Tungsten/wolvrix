#pragma once

#include "core/transform.hpp"

namespace wolvrix::lib::transform
{

    class MultiDrivenGuardPass : public core::Pass
    {
    public:
        MultiDrivenGuardPass();

        core::PassResult run() override;
    };

} // namespace wolvrix::lib::transform
