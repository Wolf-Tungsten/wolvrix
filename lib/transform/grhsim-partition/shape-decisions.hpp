#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_SHAPE_DECISIONS_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_SHAPE_DECISIONS_HPP

#include "transform/grhsim-partition/shape.hpp"

#include "slang/numeric/SVInt.h"

#include <charconv>

namespace wolvrix::lib::transform::partition {

using ValueNames = std::unordered_map<core::ValueId, std::string, core::ValueIdHash>;
using ValueSet = std::unordered_set<core::ValueId, core::ValueIdHash>;
using ElementWidths = std::unordered_map<core::ValueId, int32_t, core::ValueIdHash>;
using Boundaries = std::unordered_map<core::ValueId, std::size_t, core::ValueIdHash>;
using PublicationRows = std::map<std::size_t, bool>; // Row index to whether it occurs more than once.

struct EventLayout {
    std::vector<core::OperationId> order;
    std::vector<std::size_t> ends;
};
EventLayout eventLayout(const core::Graph& graph, const Schedule& schedule);

struct StorageOrder {
    std::vector<std::size_t> nodes, states;
};
std::vector<std::uint32_t> planNbaOwnerThreads(const core::Graph& graph, const Schedule& schedule);
StorageOrder storageOrder(const Schedule& schedule);
StorageOrder storageOrder(const Schedule& schedule, std::span<const std::uint32_t> nbaOwners);

ElementWidths planElements(const core::Graph& graph);
core::LogicalType storageType(const core::Graph& graph, core::ValueId value, const ElementWidths* elements);
bool inlineProjection(const core::LogicalType& source, const core::LogicalType& dest,
                      int64_t from, int64_t count);
bool coalescesPublication(const PublicationRows* rows, std::size_t row);

namespace shape_detail {

constexpr bool useDecoderSlots(std::uint64_t span, std::size_t rows) {
    return span <= 4096 || span / 2 < rows;
}

std::uint64_t hashDecoderRows(std::span<const DecodeRow> rows, std::vector<std::uint32_t>& slots);

// The verifier checks the same thresholds from the actual suppressed operands.
bool hasAccumulator(const core::Graph& graph, const Node& node);

struct StickyLimits {
    static constexpr std::size_t maxAccumulatorCut = 8;
    static constexpr std::size_t maxCut = 4;
    static constexpr std::size_t maxFanout = 32;
    static constexpr std::size_t minSources = 4;
    static constexpr std::size_t minDecodedSources = 2;
    static constexpr std::size_t broadcast = 8;
    static constexpr std::size_t largeBundle = 64;
};

emit::ActivityPlan::StickyEnables planStickyEnables(const core::Graph& graph, const Schedule& schedule,
                                                   const Boundaries& boundaries);

struct WriteSpan {
    std::size_t first;
    std::size_t last;
    std::size_t epoch;
    bool eligible = true;
};
using MergedWrites = std::unordered_map<core::OperationId, WriteSpan, core::OperationIdHash>;
MergedWrites planMergedWrites(const core::Graph& graph, const Node& node, std::size_t segmentMaxOps);
MergedWrites planMergedWrites(const core::Graph& graph, const Node& node, const emit::Shape& shape);

bool verifyWriteControls(const core::Graph& graph, const Node& node, const Boundaries& boundaries,
                         const emit::Shape& shape, const MergedWrites& merged, NodeId id);

// One planner per Compute box. Number groups in signature order and count
// each distinct tail publication once, including ungrouped sites.
class PublicationPlanner {
public:
    PublicationPlanner(const emit::Shape& shape, std::size_t slot) : shape_(shape), slot_(slot) {}
    void value(core::ValueId id, core::OperationId operation, std::size_t boundary,
               const core::LogicalType& type);
    void state(const core::Graph& graph, core::OperationId operation, std::size_t index, bool commit);
    void finish(emit::ActivityPlan::NodePublications& plan);
    std::string change(core::ValueId value, std::string_view frame) const;
    std::string change(core::OperationId op, std::string_view frame) const;

private:
    using Activity = emit::ActivityPlan;
    struct Site {
        core::OperationId operation;
        core::ValueId value;
        bool branchedCommit = false;
    };
    void include(const Activity::WordMask& mask, std::size_t weight = 1);
    const emit::Shape& shape_;
    std::size_t slot_;
    std::map<Activity::Notification, std::vector<Site>> candidates_;
    std::map<std::size_t, std::pair<Activity::WordMask, std::size_t>> words_;
    std::unordered_map<core::ValueId, std::size_t, core::ValueIdHash> values_;
    std::unordered_map<core::OperationId, std::size_t, core::OperationIdHash> writes_;
};

core::ValueId writeEnable(const core::Graph& graph, core::OperationId op);

enum class RowRead { Element, Inline, Borrow };
enum class Concat { Flat, PairTree, WordGroups, BitGroups };
enum class ConcatLeaf { Shift, NativePack, StoreLeaf, CopyLeaves, NativeInsert, CopyBits };
enum class ArrayConstant { Zero, Fill, List };

struct SegmentValue {
    std::string type;
    std::string name;
    std::size_t first = noNode;
    std::size_t last = noNode;
    std::string frameCell;
    bool zeroInit = false;
};

// Lowering puts a slot marker at each reference. Walk exactly the markers in
// the rendered statement, including references made by local rewrites.
template <typename Values, typename Reference>
void visitSegmentReferences(std::string_view code, Values&& values, Reference reference) {
    constexpr char marker = '\x1f';
    for (std::size_t offset = 0; (offset = code.find(marker, offset)) != std::string_view::npos;) {
        const auto end = code.find(marker, offset + 1);
        if (end == std::string_view::npos) break;
        std::size_t index;
        const auto parsed = std::from_chars(code.data() + offset + 1, code.data() + end, index);
        if (parsed.ec == std::errc{} && parsed.ptr == code.data() + end && index < values.size())
            reference(offset, end + 1, values[index]);
        offset = end + 1;
    }
}

RowRead planRowRead(const core::LogicalType& type);
Concat planConcat(const core::Graph& graph, std::span<const core::ValueId> args,
                  const core::LogicalType& type, const ElementWidths* elements);
bool useRepeatFill(const core::Graph& graph, std::span<const core::ValueId> args,
                   const core::LogicalType& type, const ElementWidths* elements);
std::size_t repeatedLeaves(const core::Graph& graph, std::span<const core::ValueId> args, std::size_t i,
                           bool reverse, int32_t offset, const core::LogicalType& type, const ElementWidths* elements);
ConcatLeaf planConcatLeaf(const core::LogicalType& type, const core::LogicalType& source,
                          int32_t offset);
bool useTaskArgumentTable(std::size_t args, bool hasFormat);
ArrayConstant planArrayConstant(const slang::SVInt& bits, const core::LogicalType& type);
bool useScalarPublication(const core::LogicalType& type, bool observed);
bool useBitRangeWrite(const core::LogicalType& leaf, bool array);

std::size_t dataOperand(const core::Graph& graph, core::OperationId op);
bool needsWriteMask(const core::Graph& graph, core::OperationId write,
                    const core::LogicalType& type, bool inPlace);
std::size_t branchlessRowBytes(const core::Graph& graph, core::OperationId write,
                              const core::LogicalType& type, const core::LogicalType& data,
                              const emit::ActivityPlan& activity, std::size_t state, std::size_t slot,
                              std::span<const emit::ActivityPlan::WordMask> merged);

} // namespace shape_detail
} // namespace wolvrix::lib::transform::partition

#endif
