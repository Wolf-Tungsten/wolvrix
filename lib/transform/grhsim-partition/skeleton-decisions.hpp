#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_SKELETON_DECISIONS_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_SKELETON_DECISIONS_HPP

#include "transform/grhsim-partition/skeleton.hpp"

#include <map>
#include <optional>

namespace wolvrix::lib::transform::partition::skeleton_detail {

struct BatchLevel {
    std::size_t size;
    std::size_t limit;
};

std::vector<BatchLevel> planBodyBatches(std::size_t statements, std::size_t maxOps);

struct ActivityTable {
    enum class Lookup { Empty, Direct, Sharded };
    std::vector<std::size_t> entries;
    std::size_t shardSize;
    Lookup lookup;
};

struct ActivityTables {
    struct MaskRows {
        ActivityTable offsets;
        ActivityTable entries;
    };
    std::optional<MaskRows> values;
    std::optional<MaskRows> backwardValues;
};

std::size_t activityTableShardSize(const SkeletonOptions& options);
ActivityTables planValueActivityTables(const emit::ActivityPlan& activity, std::size_t shardSize);
std::optional<ActivityTable> planStateActivityTable(const emit::ActivityPlan& activity, std::size_t shardSize);

struct StateTableChange {
    std::uint64_t keepMask;
    std::uint64_t backwardMask = 0;
    std::optional<std::size_t> backwardEnd;
};

StateTableChange planStateTableChange(const emit::ActivityPlan& activity,
                                     std::size_t state, std::size_t writerSlot, core::OperationId write = {});

struct ComputeWord {
    enum class Scan { LegacySwitch, LocalSwitch, Straight };
    Scan scan;
    bool gated;
    bool inlineLimits;
    std::map<std::string, std::uint64_t> masks;
};

ComputeWord planComputeWord(const emit::Shape& shape, std::span<const NodeId> nodes,
                            const SkeletonOptions& options);

bool isSmallComputeNode(const emit::Shape& shape, NodeId node, bool inlineLimits = false);

class InlineBudget {
public:
    explicit InlineBudget(bool enabled) : enabled_(enabled) {}
    bool fits(std::span<const emit::ModelStatement> body);

private:
    bool enabled_;
    std::size_t bytes_ = 0;
};

struct LocalComputeBody {
    bool inlineBody;
    bool sharedActivity;
};

LocalComputeBody planLocalComputeBody(const emit::Shape& shape, NodeId node, bool small,
                                      std::span<const emit::ModelStatement> body, InlineBudget& budget);

struct StraightGroup {
    std::uint64_t mask = 0;
    bool gated = false;
};

std::size_t straightGroupEnd(std::size_t begin, std::size_t nodes);
bool planStraightBit(StraightGroup& group, const emit::Shape& shape, NodeId node, std::size_t bit);
bool fitsStraightInline(std::size_t bodyBytes);

struct StraightPart {
    std::size_t end = 0;
    std::size_t bytes = 0;
    std::uint64_t mask = 0;
};

void planStraightGroup(std::vector<StraightPart>& parts, std::uint64_t mask, std::size_t groupBytes);

} // namespace wolvrix::lib::transform::partition::skeleton_detail

namespace wolvrix::lib::transform::emit::skeleton_detail {

Skeleton makeSkeleton(const core::Graph& graph, const partition::Schedule& schedule, Shape& shape,
                      const partition::SkeletonOptions& options, std::size_t threads);
void addPublicApi(Skeleton& model, Shape& shape, const partition::SkeletonOptions& options);
void addSampling(Skeleton& model, Shape& shape, const partition::SkeletonOptions& options);
std::size_t orderByteFunctions(Skeleton& model, std::size_t threads);
void addActivity(Skeleton& model, const ActivityPlan& activity, const partition::SkeletonOptions& options,
                 std::size_t shardSize);
void addInput(Skeleton& model, Shape& shape, std::size_t maxOps);
void addEvent(Skeleton& model, Shape& shape, std::size_t maxOps);
void addCompute(Skeleton& model, const core::Graph& graph, const partition::Schedule& schedule, Shape& shape,
                const partition::SkeletonOptions& options, std::size_t threads);
void addNba(Skeleton& model, Shape& shape, const partition::SkeletonOptions& options,
            std::size_t threads);
void addOutput(Skeleton& model, Shape& shape, std::size_t maxOps);
void addFixedPoints(Skeleton& model, Shape& shape, const partition::SkeletonOptions& options,
                    std::size_t threads);
PublicationStats countPublications(const core::Graph& graph, const partition::Schedule& schedule,
                                   const ActivityPlan& activity);

} // namespace wolvrix::lib::transform::emit::skeleton_detail

#endif
