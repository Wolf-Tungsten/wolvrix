#ifndef WOLVRIX_TRANSFORM_XMR_RESOLVE_HPP
#define WOLVRIX_TRANSFORM_XMR_RESOLVE_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform
{

    class XmrResolvePass : public core::Pass
    {
    public:
        XmrResolvePass();

        core::PassResult run() override;
    };

} // namespace wolvrix::lib::transform

#endif // WOLVRIX_TRANSFORM_XMR_RESOLVE_HPP
