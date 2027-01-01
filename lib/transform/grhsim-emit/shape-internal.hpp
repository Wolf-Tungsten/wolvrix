#ifndef WOLVRIX_TRANSFORM_GRHSIM_EMIT_SHAPE_INTERNAL_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_EMIT_SHAPE_INTERNAL_HPP

#include "transform/grhsim-emit/shape.hpp"
#include "../grhsim-partition/shape-decisions.hpp"

namespace wolvrix::lib::transform::emit::shape_detail {

using namespace core;
using partition::Boundaries;
using partition::ElementWidths;
using partition::PublicationRows;
using partition::ValueNames;
using partition::ValueSet;

enum class Phase { Compute, Event, Output, FixedPoint };

struct OutputPublication {
    std::string direct;
    std::vector<std::string> mirrors;
    std::size_t dirty = partition::noNode;
};
using OutputPublications = std::unordered_map<ValueId, OutputPublication, ValueIdHash>;
struct StateShape {
    LogicalType type;
    std::string member;
    std::size_t index;
};
using States = std::unordered_map<OperationId, StateShape, OperationIdHash>;
bool largeWidth(int32_t width);
int32_t publicLogicWidth(int32_t width);
std::string number(std::uint64_t value);
std::string hexWord(std::uint64_t value);
std::string identifier(std::string_view text);
std::string quoteCpp(std::string_view text);
std::string literal(std::string_view text, const LogicalType& type);
std::string publicType(const LogicalType& type);
std::string clean(std::string_view expr, const LogicalType& type);
std::string edgeHistory(OperationId op);
std::string privateType(const LogicalType& type);
inline std::string debugStorageType(const LogicalType& type) {
    auto key = privateType(type) + ":" + number(type.width);
    for (auto extent : type.shape) key += ":" + number(extent);
    return key;
}
std::string stringView(std::string_view text);
ValueNames planStringLiterals(const Graph& graph);
std::string condition(std::string_view expr);
std::string openGuard(std::string_view guard);
inline constexpr std::string_view closeGuard = "}\n";
std::string guarded(std::string_view guard, std::string_view body);
std::string assignment(std::string_view name, std::string_view expression);
std::string cacheAssignment(std::string_view name, std::string_view expression, bool predicate, bool declared);

void addField(Shape& shape, const std::string& type, const std::string& name);
std::string storageCellName(std::string_view prefix, std::size_t pool, std::size_t cell);
void declareStoragePool(Shape& shape, std::string_view prefix, std::size_t id,
                        const std::string& type, std::size_t cells, bool fillElements,
                        bool align64 = false);
std::string declareLocal(std::string_view type, std::string_view name);
void nameModel(Shape& shape, const Graph& graph, std::string_view publicTop);
bool traceVisible(const LogicalType& type, std::string_view name = {}, bool memory = false);
std::string addPublicPort(Shape& shape, const Graph& graph, const Port& port,
                          std::unordered_set<std::string>& names, bool input);
void addDecoderSelection(Shape& shape, std::size_t count);
void appendActivityAccumulator(const ActivityPlan& activity, std::size_t slot, ActivityPlan::WordMask target,
                               std::string& prologue, std::string& epilogue,
                               Shape::NodeSegments* segments);
void activateSampleNode(Shape& shape, std::size_t slot);
void requireTwoState(const LogicalType& type, std::string_view where);
void addState(Shape& shape, const Graph& graph, OperationId op, const StateShape& state,
              std::size_t pool,
              std::vector<std::vector<OperationId>>& zeroedInitializers);
void addStateDump(Shape&, const Graph&, OperationId, const StateShape&, std::size_t, std::size_t,
                  std::string&, const std::string&, unsigned);
void finishStateDump(Shape& shape, const Graph& graph, std::string_view prefix, std::size_t poolCount);
void planInitialX(Shape& shape, const Graph& graph, const States& states, OperationId declaration);
void planSamples(Shape& shape, const Graph& graph, const States& states,
                 const ValueNames& compute, const ValueNames& event, const ValueNames& output,
                 const ElementWidths& elements);
// Raw control bytes cannot appear in escaped source literals.
inline constexpr std::string_view sampleBegin = "\x1eGRH_SAMPLE_BEGIN\x1e";
inline constexpr std::string_view sampleEnd = "\x1eGRH_SAMPLE_END\x1e";
std::string sampleOnly(std::string code);
enum class SampleKind { State, Input, Source };
std::string sampleObserve(std::size_t id, std::string_view value, int32_t leafBits, SampleKind kind);
std::string activation(const ActivityPlan& activity, const Boundaries& boundaries, ValueId value);
std::string inputCode(const std::string& port, const std::string& destination,
                      const LogicalType& type, std::string notify,
                      const OutputPublication* publication, bool conditionalLeafWrite);
std::string outputCode(const std::string& port, const std::string& source, const LogicalType& type);
std::string arrayWriteOperand(std::string_view pool, std::size_t column);
Statement arrayWriteBatch(std::span<const OperationId> batch, std::string body);
struct ArrayWriteRow {
    std::vector<std::string> names;
    std::vector<std::size_t> indices;
    std::string body;
};
std::string arrayWriteLoop(std::span<const ArrayWriteRow> rows,
                           std::span<const std::size_t> columns, std::string_view body);
void renderSegmentStorage(std::vector<Statement>& statements, std::span<const std::size_t> ends,
                          std::span<partition::shape_detail::SegmentValue> values,
                          Shape::NodeSegments& segments, bool poolFrame);
void renderSegmentReferences(std::string& code, std::span<const partition::shape_detail::SegmentValue> values);

void appendPublications(const PublicationRows& rows, std::string_view prefix,
                        std::string& prologue, std::string& epilogue, const auto& notify,
                        Shape::NodeSegments* segments) {
    for (const auto& [row, repeated] : rows) {
        if (!repeated) continue;
        const auto flag = std::string(prefix) + number(row);
        if (segments) segments->fields.push_back("bool " + flag + " = false;");
        else prologue += "bool " + flag + " = false;\n";
        epilogue += guarded(segments ? "frame." + flag : flag, notify(row));
    }
}

struct Address {
    std::string valid = "true";
    std::string offset = "0";
};

struct CellStep {
    std::string cell;
    std::string update;
    std::string store;
};

bool smallLeafArray(const LogicalType& type);
bool provenUnsignedInBounds(const Graph& graph, ValueId index, int64_t extent);

struct Assembly {
    std::string type;
    std::string initial;
    std::vector<std::string> steps;
};
std::string declareAssembly(const Assembly& assembly, std::string_view name);

class Lowering {
public:
    Lowering(const Graph& graph, Phase phase, const ValueNames& primary, const ValueNames& compute,
             const States& states, const Boundaries& boundaries, const ActivityPlan& activity,
             std::size_t node = partition::noNode,
             bool eventGated = false, const ValueNames* locals = nullptr,
             const ElementWidths* elements = nullptr,
             std::span<const ActivityPlan::WordMask> aggregatedWords = {},
             const PublicationRows* valuePublications = nullptr,
             const PublicationRows* statePublications = nullptr,
             const partition::LocalNode* localPlan = nullptr,
             const ValueNames* loads = nullptr, const ValueNames* conditions = nullptr)
        : graph_(graph), phase_(phase), primary_(primary), compute_(compute),
          states_(states), boundaries_(boundaries), activity_(activity), node_(node),
          eventGated_(eventGated), locals_(locals), elements_(elements),
          aggregatedWords_(aggregatedWords), valuePublications_(valuePublications),
          statePublications_(statePublications), localPlan_(localPlan), loads_(loads),
          conditions_(conditions) {}

    std::string value(ValueId id) const;

    std::string storage(ValueId id, bool writing = false) const {
        if (locals_)
            if (const auto found = locals_->find(id); found != locals_->end()) return found->second;
        if (const auto found = primary_.find(id); found != primary_.end()) return found->second;
        if (!writing || phase_ != Phase::Output)
            if (const auto found = compute_.find(id); found != compute_.end()) return found->second;
        throw std::invalid_argument("Stage-three operand has no storage: " + graph_.valueDisplayName(id));
    }

    std::string predicate(ValueId id) const {
        if (localPlan_) id = localPlan_->canonical(id);
        if (conditions_)
            if (const auto found = conditions_->find(id); found != conditions_->end()) return found->second;
        return condition(value(id));
    }

    std::string publish(ValueId id, std::string_view expr, int32_t expressionWidth = -1,
                        bool borrowedArray = false) const;

    Statement make(OperationId operation, bool nba = false, const partition::LocalMember* local = nullptr) const;
    std::string lowerSparseStage(OperationId op, std::string_view nextExpr, std::string_view addedVar,
                                 std::uint64_t dirtyBit, bool allowChangeFilter, bool omitFireGuard) const;
    std::string lowerSparseCommit(OperationId op, std::string_view nextExpr, bool changeFiltered) const;
    bool canSelectWrite(OperationId operation, bool candidate) const;
    std::string write(OperationId operation, bool nba,
                      std::span<const std::string> operands = {}, std::string_view preparation = {},
                      bool sharedEnable = false, bool direct = false, const std::string& candidate = {},
                      bool branchlessGuard = true, CellStep* step = nullptr,
                      std::string_view sampledEnable = {}, bool replay = false) const;
    Statement commitWrite(OperationId operation, const std::string& candidate) const;
    std::optional<Assembly> assembly(OperationId operation, std::string_view accumulator) const;
    std::string systemTask(OperationId operation, const Lowering& output, bool callOnly = false) const;
    std::string immediateTasks(std::span<const OperationId> tasks) const;
    std::pair<std::string, std::string> dpi(OperationId operation) const;
    Statement guardedWrite(OperationId operation, std::string_view preparation, bool direct,
                           bool branchlessGuard = true, CellStep* step = nullptr) const;
    Lowering withCaches(const ValueNames& loads, const ValueNames& conditions) const {
        auto scope = *this;
        scope.loads_ = &loads;
        scope.conditions_ = &conditions;
        return scope;
    }
    Lowering withReadStats(ReadShapeStats& stats) const {
        auto scope = *this;
        scope.readStats_ = &stats;
        return scope;
    }
    Lowering withOutputPublications(const OutputPublications& publications) const {
        auto scope = *this;
        scope.outputPublications_ = &publications;
        return scope;
    }
    Lowering withEventValues(const ValueNames* values) const {
        auto scope = *this;
        scope.eventValues_ = values;
        return scope;
    }
    Lowering withPublications(const partition::shape_detail::PublicationPlanner& plan) const {
        auto scope = *this;
        scope.publications_ = &plan;
        return scope;
    }
    Lowering withSegmentFrame(bool split) const {
        auto scope = *this;
        if (split) scope.frame_ = "frame.";
        return scope;
    }
    Lowering withStickyEnable(bool sticky) const {
        auto scope = *this;
        scope.sticky_ = sticky;
        return scope;
    }
    Lowering withSamples(const std::optional<SamplingShape>& samples) const {
        auto scope = *this;
        if (samples) scope.sampling_ = &*samples;
        return scope;
    }
    Lowering withStringLiterals(const ValueNames& literals) const {
        auto scope = *this;
        scope.stringLiterals_ = &literals;
        return scope;
    }
    bool eventTwoLayer() const { return activity_.eventTwoLayer; }
    Statement groupWrite(OperationId operation, bool direct) const;

private:
    const std::string* stringLiteral(ValueId id) const {
        if (!stringLiterals_ || stringLiterals_->empty()) return nullptr;
        const auto found = stringLiterals_->find(id);
        return found == stringLiterals_->end() ? nullptr : &found->second;
    }
    const OutputPublication* outputPublication(ValueId id) const {
        if (!outputPublications_) return nullptr;
        const auto found = outputPublications_->find(id);
        return found == outputPublications_->end() ? nullptr : &found->second;
    }
    std::string pure(OperationId operation, ValueId result, const partition::LocalMember* local) const;
    std::string arrayRead(ValueId result, const LogicalType& type, const Address& access,
                          std::string_view array, int32_t expressionWidth) const;
    std::string projectedRead(OperationId op, ValueId result, const LogicalType& type,
                              const partition::LocalExpression& expression, int32_t expressionWidth) const;
    std::string systemFunction(OperationId operation, ValueId result) const;
    std::string argument(ValueId id) const;
    std::string writeNotification(OperationId op, const StateShape& state, bool nba) const;
    std::string sampleWrite(OperationId state) const;
    std::string sampleSource(ValueId result) const;
    std::string sampleEffect(OperationId operation) const;
    std::string taskArgumentTable(std::span<const ValueId> args,
                                  const std::optional<std::string>& format,
                                  std::string_view name, bool monitor, const std::string& rank,
                                  std::string_view subscope = {}) const;
    std::string callGuard(OperationId operation) const;
    std::string reactivate(OperationId operation) const;
    std::string deferPublication(std::string flag, std::string_view guard,
                                std::size_t repeatedAttempts) const;

    const Graph& graph_;
    Phase phase_;
    const ValueNames& primary_;
    const ValueNames& compute_;
    const States& states_;
    const Boundaries& boundaries_;
    const ActivityPlan& activity_;
    std::size_t node_;
    bool eventGated_;
    bool sticky_ = false;
    const ValueNames* locals_;
    const ElementWidths* elements_;
    std::span<const ActivityPlan::WordMask> aggregatedWords_;
    const PublicationRows* valuePublications_;
    const PublicationRows* statePublications_;
    const partition::LocalNode* localPlan_;
    const ValueNames* loads_;
    const ValueNames* conditions_;
    ReadShapeStats* readStats_ = nullptr;
    const partition::shape_detail::PublicationPlanner* publications_ = nullptr;
    const OutputPublications* outputPublications_ = nullptr;
    const ValueNames* eventValues_ = nullptr;
    const SamplingShape* sampling_ = nullptr;
    const ValueNames* stringLiterals_ = nullptr;
    std::string frame_;
};

void lowerDeferredOutputs(Shape& shape, const Graph& graph, const Lowering& output,
                          const OutputPublications& publications, std::size_t count);
Statement lowerDecoder(const partition::DecodeFamily& family, std::size_t familyId,
                       std::span<const OperationId> members, const DecodeShape& layout,
                       const ActivityPlan& activity, std::size_t activitySlot,
                       const Graph& graph, const OutputPublications& publications,
                       std::string_view dictLookup = {});

struct OperationShape {
    std::vector<Statement> statements;
    std::string globalDeclaration;
    std::vector<std::string> members;
    std::vector<Statement> initialize;
    std::vector<FixedPointShape> fixedPoints;
};

struct ShapeBatch {
    std::vector<Statement> statements;
    std::vector<std::string> declarations;
    std::vector<std::string> members;
    std::vector<Statement> initialize;
    std::vector<FixedPointShape> fixedPoints;
    std::size_t guardedValues = 0;
    std::size_t mergedPorts = 0;
    std::size_t groupedWrites = 0;
    ReadShapeStats reads;
    std::vector<int64_t> writeGroupIds;
    Shape::PrivateWrites privateWrites;
};

OperationShape makeOperation(const Design& design, const Graph& graph, const Lowering& lowering,
                             const Lowering& output, OperationId op, Phase phase, bool nba = false,
                             const partition::LocalMember* local = nullptr);
void append(ShapeBatch& batch, OperationShape&& operation);
void finishBatch(Shape& shape, ShapeBatch& batch, std::unordered_set<std::string>& declarations);
void mergeCone(Shape& shape, std::vector<Statement>& statements, std::vector<std::size_t>& blockEnds,
               std::vector<ShapeBatch>& batches, std::unordered_set<std::string>& declarations);
std::string gate(const Graph& graph, const Lowering& event, const partition::Gate& detectors);

} // namespace wolvrix::lib::transform::emit::shape_detail

#endif
