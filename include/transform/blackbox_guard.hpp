#pragma once

#include "core/transform.hpp"

namespace wolvrix::lib::transform
{
    class BlackboxGuardPass final : public core::Pass
    {
    public:
        BlackboxGuardPass();
        core::PassResult run() override;
    };
} // namespace wolvrix::lib::transform
