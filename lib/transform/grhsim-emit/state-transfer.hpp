#pragma once

#include "transform/grhsim-emit/skeleton.hpp"

#include <cstdint>
#include <unordered_map>

namespace wolvrix::lib::transform::emit::skeleton_detail {

enum class PullClBalanceMode { Cap, Ccd, Global, Off };

PullClBalanceMode resolvePullClBalanceMode();
bool pullSummaryFilterEnabled();

void addStateTransfers(Skeleton& model, const partition::Schedule& schedule, const Shape& shape,
                       std::unordered_map<std::uint32_t, std::uint64_t>* pullByteCcds = nullptr);
void localizeRoundFlags(Skeleton& model, const Shape& shape);
void bindRoundFlagsForLane(ModelFunction& fn, const ActivityPlan& activity, std::size_t lane);

} // namespace wolvrix::lib::transform::emit::skeleton_detail
