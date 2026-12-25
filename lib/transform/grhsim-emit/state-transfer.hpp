#pragma once

#include "transform/grhsim-emit/skeleton.hpp"

namespace wolvrix::lib::transform::emit::skeleton_detail {

void addStateTransfers(Skeleton& model, const partition::Schedule& schedule, const Shape& shape);
void localizeRoundFlags(Skeleton& model, const Shape& shape);

} // namespace wolvrix::lib::transform::emit::skeleton_detail
