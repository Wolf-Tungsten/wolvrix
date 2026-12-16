#ifndef WOLVRIX_TRANSFORM_STRIP_DEBUG_HPP
#define WOLVRIX_TRANSFORM_STRIP_DEBUG_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform
{

    struct StripDebugOptions
    {
        std::string path;
    };

    class StripDebugPass : public core::Pass
    {
    public:
        StripDebugPass();
        explicit StripDebugPass(StripDebugOptions options);

        core::PassResult run() override;

    private:
        StripDebugOptions options_;
    };

} // namespace wolvrix::lib::transform

#endif // WOLVRIX_TRANSFORM_STRIP_DEBUG_HPP
