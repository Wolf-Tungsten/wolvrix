#ifndef WOLVRIX_TRANSFORM_REMOVE_SINGLETON_STATE_AXIS_HPP
#define WOLVRIX_TRANSFORM_REMOVE_SINGLETON_STATE_AXIS_HPP

#include "core/transform.hpp"

namespace wolvrix::lib::transform {

class RemoveSingletonStateAxisPass final : public Pass {
public:
    RemoveSingletonStateAxisPass();

    PassResult run() override;
};

} // namespace wolvrix::lib::transform

#endif
