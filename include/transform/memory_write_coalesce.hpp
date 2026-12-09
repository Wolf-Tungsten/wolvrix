#ifndef WOLVRIX_TRANSFORM_MEMORY_WRITE_COALESCE_HPP
#define WOLVRIX_TRANSFORM_MEMORY_WRITE_COALESCE_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform
{
    // Join disjoint constant-mask array writes with equivalent guards.
    class MemoryWriteCoalescePass : public core::Pass
    {
    public:
        MemoryWriteCoalescePass();
        core::PassResult run() override;
    };
}

#endif
