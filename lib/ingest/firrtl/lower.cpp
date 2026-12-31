#include "core/generation_options.hpp"
#include "annotations.hpp"
#include "semantic.hpp"
#include "../coverage.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "slang/numeric/SVInt.h"
#include "slang/util/SmallVector.h"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <memory>
#include <set>
#include <utility>

namespace wolvrix::lib::ingest::firrtl::detail {
namespace {
using core::LogicalType;
using core::OperationKind;
using core::ValueId;
using LeafKey = std::pair<std::string, std::vector<std::string>>;

struct AccessPath {
    std::string_view name;
    template <typename T, std::size_t InlineCapacity>
    class InlinePath {
    public:
        void push_back(const T& value) {
            if (heap_.empty() && size_ < InlineCapacity) {
                inline_[size_++] = value;
                return;
            }
            if (heap_.empty()) {
                heap_.reserve(InlineCapacity * 2);
                heap_.insert(heap_.end(), inline_.begin(), inline_.end());
            }
            heap_.push_back(value);
            ++size_;
        }
        template <typename Range>
        void append(const Range& values) {
            for (const auto& value : values) push_back(value);
        }
        bool empty() const noexcept { return size_ == 0; }
        std::size_t size() const noexcept { return size_; }
        const T& operator[](std::size_t index) const noexcept {
            return heap_.empty() ? inline_[index] : heap_[index];
        }
        std::span<const T> span() const noexcept {
            return heap_.empty() ? std::span<const T>(inline_.data(), size_)
                                 : std::span<const T>(heap_.data(), heap_.size());
        }
    private:
        std::array<T, InlineCapacity> inline_{};
        std::vector<T> heap_;
        std::size_t size_ = 0;
    };
    InlinePath<std::string_view, 4> fields;
    InlinePath<ExprId, 2> indices;
};
struct DriverPiece {
    int64_t end = 0;
    ValueId value;
    int definedGuard = 1;
    int64_t sourceOffset = 0;
};
using DriverPieces = std::map<int64_t, DriverPiece>;
struct DriverUpdates {
    std::vector<ValueId> operands;
    std::vector<int64_t> indexCounts;
    Range range;
};
struct MemoryWrite {
    ValueId enable;
    std::vector<ValueId> indices;
    ValueId data;
    Range range;
};
struct Driver {
    Leaf leaf;
    ValueId value;
    ValueId current;
    Range range;
    // Disjoint half-open bit intervals, with a sentinel at total width.
    std::map<int64_t, int> coverage;
    // Current packed provenance.  Static indexed writes replace pieces in
    // this map, so a later field overwrite does not retain the old aggregate
    // value merely as an operand of a historical grh.concat.
    std::unique_ptr<DriverPieces> pieces;
    const Range* pendingPieces = nullptr;
    bool trackPieceDefinedGuards = false;
    bool omitInvalidReset = false;
    std::string regSymbol;
    core::SemanticId semantic = 0;
    core::SemanticId nextSemantic = 0;
    std::unique_ptr<DriverUpdates> updates;
    core::SemanticId directSource = 0;
    // Defined paths for scalar drivers that have an explicit invalidate.
    int definedGuard = 1;
};

struct LeafKeyView {
    std::string_view name;
    std::span<const std::string> fields;
};

struct LeafKeyBorrowedView {
    std::string_view name;
    std::span<const std::string_view> fields;
};

struct LeafKeyLess {
    using is_transparent = void;

    static std::string_view name(const LeafKey& key) { return key.first; }
    static std::string_view name(const LeafKeyView& key) { return key.name; }
    static std::string_view name(const LeafKeyBorrowedView& key) { return key.name; }
    static const std::vector<std::string>& fields(const LeafKey& key) { return key.second; }
    static std::span<const std::string> fields(const LeafKeyView& key) { return key.fields; }
    static std::span<const std::string_view> fields(const LeafKeyBorrowedView& key) { return key.fields; }

    template <typename LeftFields, typename RightFields>
    static bool less(std::string_view leftName, const LeftFields& leftFields,
                     std::string_view rightName, const RightFields& rightFields) {
        if (leftName != rightName) return leftName < rightName;
        const auto count = std::min(leftFields.size(), rightFields.size());
        for (std::size_t i = 0; i < count; ++i) {
            const auto left = std::string_view(leftFields[i]);
            const auto right = std::string_view(rightFields[i]);
            if (left != right) return left < right;
        }
        return leftFields.size() < rightFields.size();
    }

    template <typename Left, typename Right>
    bool operator()(const Left& left, const Right& right) const {
        return less(name(left), fields(left), name(right), fields(right));
    }
};

class Lowerer {
public:
    Lowerer(Semantics& semantics, core::Graph& graph, const FirrtlOptions& options)
        : semantics_(semantics), graph_(graph), options_(options), sourceFile_(semantics.source.path().generic_string()) {}
    ModuleSignature run(const AnnotationIndex* annotations = nullptr);
private:
    Semantics& semantics_;
    core::Graph& graph_;
    dialect::grh::WriterOrder writerOrder_;
    const FirrtlOptions& options_;
    // Source locations are attached to every generated op/value, but the
    // source file and line-level FIRRTL info are shared by a large number of
    // generated operations. Keep owned strings here so location()
    // avoids rescanning the source for each operation on the same line.
    std::string sourceFile_;
    mutable uint64_t locationLine_ = 0;
    mutable std::string locationSourceInfo_;
    std::map<LeafKey, Driver, LeafKeyLess> drivers_;
    slang::flat_hash_map<const Driver*, std::vector<MemoryWrite>> memoryWrites_;
    // Empty field paths (including arrays) use one hash lookup. Both the key
    // storage and Driver addresses belong to stable, never-erased map nodes.
    slang::flat_hash_map<std::string_view, Driver*> rootDrivers_;
    bool privateModel_ = false;
    ValueId lastTemporary_;
    slang::flat_hash_map<std::string, ValueId> constants_;
    std::vector<Driver*> pendingUpdates_;
    std::map<LeafKey, core::SemanticId, LeafKeyLess> semanticLeaves_;
    std::map<std::pair<core::SemanticPathId, std::string>, core::SemanticPathId> semanticPaths_;
    std::set<std::pair<core::SemanticPathId, std::string>> semanticNames_;
    slang::flat_hash_map<core::SemanticId, uint32_t> semanticPipelineIndices_;
    std::vector<int64_t> semanticReadAddressNodes_;
    struct GuardValue {
        ValueId value;
        std::vector<core::OperationId> operations;
        std::vector<core::SemanticId> consumers;
        std::vector<core::SemanticBoundaryUse> references;
    };
    std::map<int, GuardValue> guards_;
    int currentGuard_ = -1;
    core::SemanticId currentSemantic_ = 0;
    class SemanticScope {
    public:
        SemanticScope(core::SemanticId& current, core::SemanticId semantic)
            : current_(current), previous_(std::exchange(current, semantic)) {}
        ~SemanticScope() { current_ = previous_; }
    private:
        core::SemanticId& current_;
        core::SemanticId previous_;
    };
    void setOpSemantic(core::OperationId operation);
    void setOpSemantic(core::OperationId operation, core::SemanticId semantic);
    std::string reserveGeneratedSemanticName(core::SemanticPathId parent, std::string name);
    core::SemanticId generatedSemantic(std::string name);
    core::SemanticId generatedSemantic(core::SemanticPathId parent, std::string name);
    core::SemanticPathId semanticPath(core::SemanticPathId parent, std::string_view name);
    core::SemanticId semanticLeaf(std::string_view name, std::span<const std::string> fields);
    void finishGuardSemantics();
    void boundaryReference(core::SemanticId source, ValueId value,
                           core::OperationId user = {}, uint32_t operand = std::numeric_limits<uint32_t>::max());
    void bindClockReferences(ValueId clock, core::OperationId user, uint32_t operand);
    Driver* rootDriver(std::string_view name) const;
    Driver& findDriver(std::string_view name, std::span<const std::string> fields);
    const Driver& findDriver(std::string_view name, std::span<const std::string> fields) const;
    Driver& findDriver(std::string_view name, std::span<const std::string_view> fields);
    const Driver& findDriver(std::string_view name, std::span<const std::string_view> fields) const;
    core::SrcLocView location(Range range) const;
    LogicalType logical(const Leaf& leaf) const;
    const Leaf& projected(ExprId expression, const std::vector<std::string>& fields) const;
    ValueId op(OperationKind kind, const LogicalType& type, std::span<const ValueId> args, Range range);
    ValueId op(OperationKind kind, const LogicalType& type, std::initializer_list<ValueId> args, Range range) {
        return op(kind, type, std::span(args.begin(), args.size()), range);
    }
    ValueId constant(const LogicalType& type, std::string bits, Range range);
    ValueId number(int64_t value, int32_t width, Range range);
    ValueId invalid(const LogicalType& type, Range range);
    bool firtoolRules() const {
        return options_.invalidPolicy == FirrtlInvalidPolicy::Firtool ||
               options_.invalidPolicy == FirrtlInvalidPolicy::FirtoolSv;
    }
    void initializeState(core::OperationId state, const LogicalType& type, Range range);
    ValueId view(ValueId value, const LogicalType& type, Range range);
    ValueId adapt(ValueId value, const LogicalType& type, Range range);
    ValueId slice(ValueId value, int64_t start, int64_t width, bool sign, Range range);
    bool access(ExprId expression, AccessPath& path) const;
    ValueId index(ExprId expression);
    ValueId readIndex(ExprId expression, int64_t extent, Range range, ValueId& valid);
    ValueId inBounds(ValueId index, int64_t extent, Range range);
    ValueId read(ValueId base, std::span<const ExprId> indices, Range range);
    ValueId stateRead(const Driver& driver, std::span<const ExprId> indices, Range range);
    std::optional<ExprId> effectiveAsyncReset(const Driver& driver, const Declaration::Register& state) const;
    void stateWrite(const Driver& driver, const Declaration::Register& state, ValueId enable,
                    const std::vector<ValueId>& indices, ValueId data, Range range, bool resetWriter = false);
    ValueId expression(ExprId id, const std::vector<std::string>& fields = {},
                       core::SemanticId* directSource = nullptr);
    ValueId primitive(ExprId id, const LogicalType& type);
    ValueId guard(int id, Range range);
    bool tracksInvalidation(const Driver& driver, const AccessPath& path) const;
    void connect(const Connection& connection);
    void appendUpdate(Driver& driver, ValueId enable, std::span<const ExprId> indices,
                      ValueId data, const LogicalType& fullType, Range range);
    void materializePieces(Driver& driver);
    ValueId readPiece(const DriverPieces::value_type& entry, Range range);
    void finishUpdates();
    void cover(Driver& driver, int64_t begin, int64_t end, int guard);
    void drive(ValueId target, ValueId source, Range range, bool root = false,
               core::SemanticId directSource = 0);
    void checkCycles() const;
    void memories();
    bool memorySource(const LeafKey& key) const;
    ValueId pipeline(ValueId data, ValueId clock, int64_t stages, Range range, bool readAddress = false,
                     ValueId inputEnable = {});
    void effects();
    void instances();
};

core::SrcLocView Lowerer::location(Range range) const {
    core::SrcLocView result;
    result.file = sourceFile_;
    result.line = static_cast<uint32_t>(range.line);
    result.column = static_cast<uint32_t>(range.column);
    std::string_view sourceInfo = range.info;
    if (sourceInfo.empty()) {
        if (locationLine_ == range.line) {
            sourceInfo = locationSourceInfo_;
        }
        else {
            locationLine_ = range.line;
            locationSourceInfo_ = sourceInfoAt(semantics_.source, range);
            sourceInfo = locationSourceInfo_;
        }
    }
    result.pass = "ingest-firrtl"; result.note = sourceInfo;
    return result;
}
Driver* Lowerer::rootDriver(std::string_view name) const {
    const auto found = rootDrivers_.find(name);
    if (found == rootDrivers_.end()) throw std::out_of_range("map::at");
    return found->second;
}
Driver& Lowerer::findDriver(std::string_view name, std::span<const std::string> fields) {
    if (fields.empty()) return *rootDriver(name);
    const auto found = drivers_.find(LeafKeyView{name, fields});
    if (found == drivers_.end()) throw std::out_of_range("map::at");
    return found->second;
}
const Driver& Lowerer::findDriver(std::string_view name, std::span<const std::string> fields) const {
    if (fields.empty()) return *rootDriver(name);
    const auto found = drivers_.find(LeafKeyView{name, fields});
    if (found == drivers_.end()) throw std::out_of_range("map::at");
    return found->second;
}
Driver& Lowerer::findDriver(std::string_view name, std::span<const std::string_view> fields) {
    if (fields.empty()) return *rootDriver(name);
    const auto found = drivers_.find(LeafKeyBorrowedView{name, fields});
    if (found == drivers_.end()) throw std::out_of_range("map::at");
    return found->second;
}
const Driver& Lowerer::findDriver(std::string_view name, std::span<const std::string_view> fields) const {
    if (fields.empty()) return *rootDriver(name);
    const auto found = drivers_.find(LeafKeyBorrowedView{name, fields});
    if (found == drivers_.end()) throw std::out_of_range("map::at");
    return found->second;
}
LogicalType Lowerer::logical(const Leaf& leaf) const {
    return {core::ValueType::Logic, static_cast<int32_t>(semantics_.total(leaf)),
            semantics_.resolvedKind(leaf.type) == TypeKind::SInt, core::LogicDomain::FourState, leaf.shape};
}
const Leaf& Lowerer::projected(ExprId id, const std::vector<std::string>& fields) const {
    const auto& leaves = semantics_.leavesCached(semantics_.expressions[id]);
    if (fields.empty() && leaves.size() == 1 && leaves.front().fields.empty()) return leaves.front();
    const auto found = std::find_if(leaves.begin(), leaves.end(), [&](const auto& leaf) { return leaf.fields == fields; });
    if (found == leaves.end()) throw std::logic_error("invalid FIRRTL expression leaf");
    return *found;
}
void Lowerer::setOpSemantic(core::OperationId operation) {
    setOpSemantic(operation, currentSemantic_);
}
void Lowerer::setOpSemantic(core::OperationId operation, core::SemanticId semantic) {
    if (semantic) graph_.setOpSemanticIds(operation, std::span<const core::SemanticId>(&semantic, 1));
    else if (currentGuard_ >= 0 && graph_.semanticTree())
        guards_.at(currentGuard_).operations.push_back(operation);
}
core::SemanticId Lowerer::generatedSemantic(std::string name) {
    auto* tree = graph_.semanticTree();
    if (!tree) return 0;
    return generatedSemantic(tree->root(), std::move(name));
}
core::SemanticId Lowerer::generatedSemantic(core::SemanticPathId parent, std::string name) {
    auto* tree = graph_.semanticTree();
    if (!tree || !parent) return 0;
    return tree->addNode(parent, reserveGeneratedSemanticName(parent, std::move(name)));
}
std::string Lowerer::reserveGeneratedSemanticName(core::SemanticPathId parent, std::string name) {
    const auto base = name;
    for (uint32_t suffix = 1; !semanticNames_.emplace(parent, name).second; ++suffix)
        name = base + "$" + std::to_string(suffix);
    return name;
}
core::SemanticPathId Lowerer::semanticPath(core::SemanticPathId parent, std::string_view name) {
    auto* tree = graph_.semanticTree();
    if (!tree || !parent) return 0;
    auto [found, inserted] = semanticPaths_.try_emplace(std::pair{parent, std::string(name)});
    if (inserted) {
        if (!semanticNames_.emplace(parent, name).second)
            throw std::logic_error("FIRRTL semantic path collides with a Node");
        found->second = tree->addPath(parent, name);
    }
    return found->second;
}
core::SemanticId Lowerer::semanticLeaf(std::string_view name, std::span<const std::string> fields) {
    auto* tree = graph_.semanticTree();
    if (!tree) return 0;
    auto [found, inserted] = semanticLeaves_.try_emplace(LeafKey{std::string(name), {fields.begin(), fields.end()}});
    if (!inserted) return found->second;
    auto parent = tree->root();
    auto leafName = name;
    if (!fields.empty()) {
        parent = semanticPath(parent, name);
        for (std::size_t i = 0; i + 1 < fields.size(); ++i) parent = semanticPath(parent, fields[i]);
        leafName = fields.back();
    }
    if (!semanticNames_.emplace(parent, leafName).second)
        throw std::logic_error("FIRRTL semantic Node name collision");
    found->second = tree->addNode(parent, leafName);
    return found->second;
}
ValueId Lowerer::op(OperationKind kind, const LogicalType& type, std::span<const ValueId> args, Range range) {
    if (!type.width) return {};

    const auto operation = graph_.createTemporaryOperation(kind);

    const auto result = graph_.createTemporaryValue(type);

    if (args.size() > 1) graph_.reserveOpOperandCapacity(operation, args.size());
    for (const auto value : args) {
        if (!value) throw std::logic_error("zero-width FIRRTL operand was not eliminated");
        graph_.addOperand(operation, value);
    }

    graph_.addResult(operation, result);

    // Both entities borrow the same source text and share one pooled record.
    graph_.setOpAndValueSrcLocView(operation, result, location(range));

    setOpSemantic(operation);
    lastTemporary_ = result;
    return result;
}
ValueId Lowerer::constant(const LogicalType& type, std::string bits, Range range) {
    if (!type.width) return {};
    auto literal = std::to_string(type.width) + (type.isSigned ? "'sb" : "'b") + bits;
    const bool share = privateModel_ && type.shape.empty() && type.domain == core::LogicDomain::FourState &&
                       bits.find_first_not_of("01") == std::string::npos;
    if (share) {
        if (const auto found = constants_.find(literal); found != constants_.end()) return found->second;
    }
    const auto value = op(::wolvrix::lib::dialect::grh::op::constant, type, {}, range);
    if (share) constants_.emplace(literal, value);
    graph_.setAttr(graph_.valueDef(value), "constValue", std::move(literal));
    return value;
}
ValueId Lowerer::number(int64_t value, int32_t width, Range range) {
    auto unsignedValue = static_cast<uint64_t>(value);
    std::string bits;
    do { bits += char('0' + (unsignedValue & 1)); unsignedValue >>= 1; } while (unsignedValue);
    std::reverse(bits.begin(), bits.end());
    if (bits.size() > static_cast<std::size_t>(width)) bits.erase(0, bits.size() - width);
    return constant({core::ValueType::Logic, width, false}, std::move(bits), range);
}
ValueId Lowerer::invalid(const LogicalType& type, Range range) {
    return constant(type, options_.invalidPolicy == FirrtlInvalidPolicy::Zero ? "0" : "x", range);
}
void Lowerer::initializeState(core::OperationId state, const LogicalType& type, Range range) {
    dialect::grh::InitStep init;
    if (options_.initPolicy == FirrtlInitPolicy::Random) {
        init.kind = dialect::grh::InitKind::Random;
        graph_.setAttr(state, "grhsim.randomInit", true);
    } else {
        if (type.width > std::numeric_limits<int32_t>::max()) init.kind = dialect::grh::InitKind::Fill;
        const auto width = init.kind == dialect::grh::InitKind::Fill ? type.leafWidth() : type.width;
        init.value = std::to_string(width) + (options_.initPolicy == FirrtlInitPolicy::Unknown ? "'bx" : "'b0");
    }
    dialect::grh::setStateInitSpec(graph_, state, {init});
    graph_.setOpSrcLocView(state, location(range));
}
ValueId Lowerer::view(ValueId value, const LogicalType& type, Range range) {
    if (graph_.valueLogicalType(value) == type) return value;
    return op(::wolvrix::lib::dialect::grh::op::assign, type, {value}, range);
}
ValueId Lowerer::slice(ValueId value, int64_t start, int64_t width, bool sign, Range range) {
    if (!width) return {};
    const LogicalType type{core::ValueType::Logic, static_cast<int32_t>(width), sign};
    if (start == 0 && graph_.valueWidth(value) == width) return view(value, type, range);
    const auto result = op(::wolvrix::lib::dialect::grh::op::sliceStatic, type, {value}, range);
    graph_.setAttr(graph_.valueDef(result), "sliceStart", start);
    graph_.setAttr(graph_.valueDef(result), "sliceEnd", start + width - 1);
    return result;
}
ValueId Lowerer::adapt(ValueId value, const LogicalType& type, Range range) {
    if (!type.width) return {};
    if (!value) return constant(type, "0", range);
    const auto original = graph_.valueLogicalType(value);
    if (original.width == type.width && original.shape == type.shape) return view(value, type, range);
    if (original.shape != type.shape) throw std::logic_error("FIRRTL width adaptation changed array geometry");
    if (!type.shape.empty()) {
        auto childType = type; childType.width /= type.shape[0]; childType.shape.erase(childType.shape.begin());
        std::vector<ValueId> children;
        children.reserve(type.shape[0]);
        for (int64_t i = 0; i < type.shape[0]; ++i) {
            auto sourceType = original; sourceType.width /= original.shape[0]; sourceType.shape.erase(sourceType.shape.begin());
            const auto child = op(::wolvrix::lib::dialect::grh::op::sliceArray, sourceType, {value, number(i, 32, range)}, range);
            children.push_back(adapt(child, childType, range));
        }
        return op(::wolvrix::lib::dialect::grh::op::arrayCreate, type, children, range);
    }
    if (original.width > type.width) return slice(value, 0, type.width, type.isSigned, range);
    const auto extra = type.width - original.width;
    ValueId high;
    if (original.isSigned) {
        high = slice(value, original.width - 1, 1, false, range);
        if (extra > 1) {
            const auto repeated = op(::wolvrix::lib::dialect::grh::op::replicate, {core::ValueType::Logic, extra, false}, {high}, range);
            graph_.setAttr(graph_.valueDef(repeated), "rep", int64_t(extra)); high = repeated;
        }
    } else high = number(0, extra, range);
    return op(::wolvrix::lib::dialect::grh::op::concat, type, {high, value}, range);
}

bool Lowerer::access(ExprId id, AccessPath& path) const {
    const auto& expr = semantics_.body.arena.expressions[id];

    if (expr.kind == ExprKind::Reference) {
        path.name = expr.name; return true;
    }
    if (expr.kind != ExprKind::Field && expr.kind != ExprKind::Index) return false;
    if (!access(expr.operands[0], path)) return false;
    if (expr.kind == ExprKind::Field) {
        path.fields.push_back(expr.name);
    } else {
        path.indices.push_back(expr.operands[1]);
    }
    return true;
}
ValueId Lowerer::index(ExprId id) {
    const auto& expr = semantics_.body.arena.expressions[id];
    if (expr.kind == ExprKind::Integer) return number(*semantics_.staticIndex(id), 32, expr.range);
    const auto result = expression(id);
    return result ? result : number(0, 1, expr.range);
}
ValueId Lowerer::inBounds(ValueId value, int64_t extent, Range range) {
    const auto width = std::max(graph_.valueWidth(value), static_cast<int32_t>(std::bit_width(static_cast<uint64_t>(extent))));
    const LogicalType type{core::ValueType::Logic, width, false};
    return op(::wolvrix::lib::dialect::grh::op::lt, {core::ValueType::Logic, 1, false}, {adapt(value, type, range), number(extent, width, range)}, range);
}
ValueId Lowerer::readIndex(ExprId expression, int64_t extent, Range range, ValueId& valid) {
    auto value = index(expression);
    if (semantics_.staticIndex(expression)) return value;
    if (firtoolRules()) {
        // FIRTool lowers a Vec read to a power-of-two mux padded with lane zero.
        if (extent == 1) return number(0, 1, range);
        const auto bits = static_cast<int32_t>(std::bit_width(static_cast<uint64_t>(extent - 1)));
        if (graph_.valueWidth(value) > bits) value = slice(value, 0, bits, false, range);
        if (std::has_single_bit(static_cast<uint64_t>(extent)) || graph_.valueWidth(value) < bits)
            return value;
        return op(dialect::grh::op::mux, graph_.valueLogicalType(value),
                  {inBounds(value, extent, range), value, number(0, bits, range)}, range);
    }
    const auto inside = inBounds(value, extent, range);
    valid = valid ? op(dialect::grh::op::bitAnd, {core::ValueType::Logic, 1, false}, {valid, inside}, range) : inside;
    return value;
}
ValueId Lowerer::read(ValueId base, std::span<const ExprId> indices, Range range) {
    if (indices.empty() || !base) return base;
    const auto original = graph_.valueLogicalType(base);
    auto resultType = original;
    for (std::size_t i = 0; i < indices.size(); ++i) resultType.width /= original.shape[i];
    resultType.shape.erase(resultType.shape.begin(), resultType.shape.begin() + indices.size());
    for (std::size_t i = 0; i < indices.size(); ++i)
        if (const auto fixed = semantics_.staticIndex(indices[i]); fixed && *fixed >= original.shape[i])
            return invalid(resultType, range);
    std::vector<ValueId> operands;
    operands.reserve(indices.size() + 1);
    operands.push_back(base);
    ValueId valid;
    for (std::size_t i = 0; i < indices.size(); ++i)
        operands.push_back(readIndex(indices[i], original.shape[i], range, valid));
    const auto result = op(::wolvrix::lib::dialect::grh::op::sliceArray, resultType, operands, range);
    return valid ? op(::wolvrix::lib::dialect::grh::op::mux, resultType, {valid, result, invalid(resultType, range)}, range) : result;
}
ValueId Lowerer::expression(ExprId id, const std::vector<std::string>& fields,
                            core::SemanticId* directSource) {
    const auto& expr = semantics_.body.arena.expressions[id];


    const auto& projectedLeaf = projected(id, fields);
    if (!semantics_.total(projectedLeaf)) return {};
    AccessPath path;
    if (access(id, path)) {
        path.fields.append(fields);
        const auto& driver = findDriver(path.name, path.fields.span());
        const auto base = driver.value;
        if (!base) return invalid(logical(projectedLeaf), expr.range);
        if (!driver.regSymbol.empty() && !path.indices.empty()) {
            const auto selected = stateRead(driver, path.indices.span(), expr.range);
            boundaryReference(driver.semantic, selected, graph_.valueDef(selected));
            return selected;
        }
        const auto selected = read(base, path.indices.span(), expr.range);
        if (path.indices.empty()) {
            boundaryReference(driver.semantic, base);
            if (directSource) *directSource = driver.semantic;
        } else {
            const auto operation = graph_.valueDef(selected);
            if (operation && graph_.opKind(operation) == ::wolvrix::lib::dialect::grh::op::sliceArray)
                boundaryReference(driver.semantic, base, operation, 0);
            else boundaryReference(driver.semantic, base);
        }
        return selected;
    }
    if (expr.kind == ExprKind::Field) {
        auto projection = fields; projection.insert(projection.begin(), std::string(expr.name));
        return expression(expr.operands[0], projection);
    }
    if (expr.kind == ExprKind::Index) {
        const std::array<ExprId, 1> indexExpression{expr.operands[1]};
        return read(expression(expr.operands[0], fields), indexExpression, expr.range);
    }
    const auto type = logical(projectedLeaf);
    if (expr.kind == ExprKind::UInt || expr.kind == ExprKind::SInt) {
        auto value = literal(expr.literal, type.isSigned, expr.range);
        if (value.negative) value.bits.insert(value.bits.begin(), type.width - value.bits.size(), '1');
        return constant(type, std::move(value.bits), expr.range);
    }
    if (expr.kind == ExprKind::Mux) {
        const auto select = adapt(expression(expr.operands[0]), {core::ValueType::Logic, 1, false}, expr.range);
        const auto a = adapt(expression(expr.operands[1], fields), type, expr.range);
        const auto b = adapt(expression(expr.operands[2], fields), type, expr.range);
        return op(::wolvrix::lib::dialect::grh::op::mux, type, {select, a, b}, expr.range);
    }
    if (expr.kind == ExprKind::Primitive) {
        return primitive(id, type);
    }
    if (expr.kind == ExprKind::Probe || expr.kind == ExprKind::RWProbe || expr.kind == ExprKind::Read) return expression(expr.operands[0], fields);
    throw Error(expr.range, "FIRRTL expression lowering is not supported yet (F06)");
}

ValueId Lowerer::primitive(ExprId id, const LogicalType& type) {
    const auto& expr = semantics_.body.arena.expressions[id];

    const auto word = expr.name; const auto range = expr.range;
    slang::SmallVector<ValueId, 4> args;
    slang::SmallVector<int64_t, 4> widths, parameters;
    args.reserve(expr.operands.size());
    widths.reserve(expr.operands.size());
    parameters.reserve(expr.operands.size());
    for (const auto arg : expr.operands) {
        if (semantics_.body.arena.expressions[arg].kind == ExprKind::Integer) {
            parameters.push_back(*semantics_.staticIndex(arg));
        } else {
            args.push_back(expression(arg)); widths.push_back(semantics_.width(semantics_.expressions[arg]));
        }
    }
    if (word == "cat") {
        slang::SmallVector<ValueId, 4> nonzero;
        nonzero.reserve(args.size());
        for (const auto arg : args) if (arg) nonzero.push_back(arg);
        return nonzero.size() == 1 ? view(nonzero[0], type, range) :
            op(::wolvrix::lib::dialect::grh::op::concat, type, std::span<const ValueId>(nonzero.data(), nonzero.size()), range);
    }
    if (word == "asUInt" || word == "asSInt" || word == "asClock" || word == "asReset" || word == "asAsyncReset" || word == "cvt" || word == "pad")
        return adapt(args[0], type, range);
    if (word == "head" || word == "tail" || word == "bits" || word == "shr") {
        const auto start = word == "head" ? widths[0] - parameters[0] : word == "tail" ? 0 :
                           word == "bits" ? parameters[1] : std::min(parameters[0], std::max<int64_t>(0, widths[0] - 1));
        return args[0] ? slice(args[0], start, type.width, type.isSigned, range) : constant(type, "0", range);
    }
    if (word == "shl" || word == "dshl" || word == "dshr") {
        const auto input = adapt(args[0], type, range);
        const auto amount = word == "shl" ? number(parameters[0], 32, range) : args[1] ? args[1] : number(0, 1, range);
        return op(word != "dshr" ? ::wolvrix::lib::dialect::grh::op::shl : type.isSigned ? ::wolvrix::lib::dialect::grh::op::aShr : ::wolvrix::lib::dialect::grh::op::lShr, type, {input, amount}, range);
    }
    if (word == "neg") return op(::wolvrix::lib::dialect::grh::op::sub, type, {constant(type, "0", range), adapt(args[0], type, range)}, range);
    if (word == "not") return op(::wolvrix::lib::dialect::grh::op::bitNot, type, {adapt(args[0], type, range)}, range);
    if (word == "andr" || word == "orr" || word == "xorr") {
        if (!args[0]) return constant(type, word == "andr" ? "1" : "0", range);
        return op(word == "andr" ? ::wolvrix::lib::dialect::grh::op::reduceAnd : word == "orr" ? ::wolvrix::lib::dialect::grh::op::reduceOr : ::wolvrix::lib::dialect::grh::op::reduceXor, type, {args[0]}, range);
    }
    if (word == "mul") {
        if (!args[0] || !args[1]) return constant(type, "0", range);
        return op(::wolvrix::lib::dialect::grh::op::mul, type, std::span<const ValueId>(args.data(), args.size()), range);
    }
    static const std::map<std::string_view, OperationKind> kinds{
        {"add", ::wolvrix::lib::dialect::grh::op::add}, {"sub", ::wolvrix::lib::dialect::grh::op::sub}, {"div", ::wolvrix::lib::dialect::grh::op::div}, {"rem", ::wolvrix::lib::dialect::grh::op::mod},
        {"eq", ::wolvrix::lib::dialect::grh::op::eq}, {"neq", ::wolvrix::lib::dialect::grh::op::ne}, {"lt", ::wolvrix::lib::dialect::grh::op::lt}, {"leq", ::wolvrix::lib::dialect::grh::op::le},
        {"gt", ::wolvrix::lib::dialect::grh::op::gt}, {"geq", ::wolvrix::lib::dialect::grh::op::ge}, {"and", ::wolvrix::lib::dialect::grh::op::bitAnd}, {"or", ::wolvrix::lib::dialect::grh::op::bitOr}, {"xor", ::wolvrix::lib::dialect::grh::op::bitXor}};
    const bool compare = word == "eq" || word == "neq" || word == "lt" || word == "leq" || word == "gt" || word == "geq";
    const bool divide = word == "div" || word == "rem";
    auto operandType = type;
    if (compare || divide) operandType.width = static_cast<int32_t>(std::max<int64_t>({1, widths[0], widths[1], divide ? type.width : 1}));
    // Extend with the source's signedness before interpreting a bitwise result as UInt.
    operandType.isSigned = semantics_.expressions[expr.operands[0]]->kind == TypeKind::SInt;
    const auto a = adapt(args[0], operandType, range), b = adapt(args[1], operandType, range);
    auto resultType = divide ? operandType : type;
    auto result = adapt(op(kinds.at(word), resultType, {a, b}, range), type, range);
    if (divide) {
        const auto nonzero = op(::wolvrix::lib::dialect::grh::op::reduceOr, {core::ValueType::Logic, 1, false}, {b}, range);
        result = op(::wolvrix::lib::dialect::grh::op::mux, type, {nonzero, result, invalid(type, range)}, range);
    }
    return result;
}

ValueId Lowerer::stateRead(const Driver& driver, std::span<const ExprId> indices, Range range) {
    auto type = graph_.valueLogicalType(driver.value);
    const auto shape = type.shape;
    for (std::size_t i = 0; i < indices.size(); ++i) type.width /= shape[i];
    type.shape.erase(type.shape.begin(), type.shape.begin() + indices.size());
    for (std::size_t i = 0; i < indices.size(); ++i)
        if (const auto fixed = semantics_.staticIndex(indices[i]); fixed && *fixed >= shape[i])
            return invalid(type, range);
    std::vector<ValueId> args;
    args.reserve(indices.size());
    ValueId valid;
    for (std::size_t i = 0; i < indices.size(); ++i)
        args.push_back(readIndex(indices[i], shape[i], range, valid));
    const auto result = op(::wolvrix::lib::dialect::grh::op::registerReadArrayPort, type, args, range);
    graph_.setAttr(graph_.valueDef(result), "regSymbol", driver.regSymbol);
    return valid ? op(::wolvrix::lib::dialect::grh::op::mux, type, {valid, result, invalid(type, range)}, range) : result;
}
std::optional<ExprId> Lowerer::effectiveAsyncReset(const Driver& driver, const Declaration::Register& state) const {
    if (state.reset && !driver.omitInvalidReset &&
        semantics_.resolvedKind(semantics_.expressions[*state.reset]) == TypeKind::AsyncReset)
        return state.reset;
    if (state.asyncFullReset) return state.asyncFullReset;
    return std::nullopt;
}
void Lowerer::stateWrite(const Driver& driver, const Declaration::Register& state, ValueId enable,
                         const std::vector<ValueId>& indices, ValueId data, Range range, bool resetWriter) {
    const auto owner = resetWriter ? driver.semantic : driver.nextSemantic;
    SemanticScope scope(currentSemantic_, owner);
    const auto writer = graph_.createTemporaryOperation(indices.empty() ? ::wolvrix::lib::dialect::grh::op::registerWritePort : ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort);
    graph_.addOperand(writer, enable);
    for (const auto value : indices) graph_.addOperand(writer, value);
    const auto clock = expression(state.clock);
    graph_.addOperand(writer, data);
    const auto clockOperand = static_cast<uint32_t>(graph_.opOperands(writer).size());
    graph_.addOperand(writer, clock);
    graph_.setAttr(writer, "firrtl.clockOperand", static_cast<int64_t>(clockOperand));
    std::vector<std::string> edges{"posedge"};
    const auto asyncReset = effectiveAsyncReset(driver, state);
    if (asyncReset) {
        graph_.setAttr(writer, "firrtl.asyncResetOperand", int64_t(clockOperand + 1));
        graph_.addOperand(writer, expression(*asyncReset)); edges.push_back("posedge");
    }
    if (resetWriter) graph_.setAttr(writer, "firrtl.resetWriter", std::string(asyncReset ? "async" : "sync"));
    graph_.setAttr(writer, "regSymbol", driver.regSymbol); graph_.setAttr(writer, "eventEdge", edges);
    writerOrder_.assign(graph_, writer, driver.regSymbol);
    graph_.setOpSrcLocView(writer, location(range));
    // Ordinary writes implement NEXT. Reset belongs with the current state.
    setOpSemantic(writer);
    bindClockReferences(clock, writer, clockOperand);
    if (!resetWriter && driver.nextSemantic && driver.semantic)
        graph_.addSemanticBoundaryUse({driver.nextSemantic, driver.semantic, {}, writer,
            std::numeric_limits<uint32_t>::max(), "state_update"});
}

void Lowerer::boundaryReference(core::SemanticId source, ValueId value,
                                core::OperationId user, uint32_t operand)
{
    if (!source || !value || !graph_.semanticTree()) return;
    core::SemanticBoundaryUse use{source, currentSemantic_, value, user, operand, "data"};
    if (currentSemantic_) graph_.addSemanticBoundaryUse(std::move(use));
    else if (currentGuard_ >= 0) guards_.at(currentGuard_).references.push_back(std::move(use));
}

void Lowerer::bindClockReferences(ValueId clock, core::OperationId user, uint32_t operand) {
    for (auto& use : graph_.unboundSemanticBoundaryUsesForValue(clock, currentSemantic_)) {
        use.user = user;
        use.operandIndex = operand;
        use.kind = "clock";
        graph_.addSemanticBoundaryUse(std::move(use));
    }
}

ValueId Lowerer::guard(int id, Range range) {
    auto& generated = guards_[id];
    if (currentSemantic_) generated.consumers.push_back(currentSemantic_);
    if (generated.value) return generated.value;
    // A normalized guard is shared implementation of its consuming source
    // declarations/effects, not a new FIRRTL expression declaration. Publish
    // the complete consumer set once, after all requests have been collected.
    SemanticScope scope(currentSemantic_, 0);
    struct Context {
        int& current;
        int previous;
        ~Context() { current = previous; }
    } context{currentGuard_, std::exchange(currentGuard_, id)};
    ValueId result;
    const LogicalType bit{core::ValueType::Logic, 1, false};
    if (id < 2) result = number(id, 1, range);
    else {
        const auto branch = semantics_.guards.branches[id];
        const auto condition = adapt(expression(semantics_.guards.expressions[branch.variable]), bit, range);
        result = op(::wolvrix::lib::dialect::grh::op::mux, bit, {condition, guard(branch.high, range), guard(branch.low, range)}, range);
    }
    generated.value = result; return result;
}
void Lowerer::finishGuardSemantics() {
    if (!graph_.semanticTree()) return;
    // Guards::make appends parents after their children. Reverse ID order is
    // therefore a parent-before-child traversal, including cached subguards.
    for (auto at = guards_.rbegin(); at != guards_.rend(); ++at) {
        auto& [id, generated] = *at;
        auto& consumers = generated.consumers;
        std::sort(consumers.begin(), consumers.end());
        consumers.erase(std::unique(consumers.begin(), consumers.end()), consumers.end());
        if (consumers.empty()) throw std::logic_error("FIRRTL guard has no source consumer");
        for (const auto operation : generated.operations) graph_.setOpSemanticIds(operation, consumers);
        for (auto reference : generated.references) for (const auto consumer : consumers) {
            reference.target = consumer;
            graph_.addSemanticBoundaryUse(reference);
        }
        if (id >= 2) {
            const auto branch = semantics_.guards.branches[id];
            for (const auto child : {branch.high, branch.low}) {
                if (child >= id) throw std::logic_error("FIRRTL guard DAG is not append-ordered");
                auto& inherited = guards_.at(child).consumers;
                inherited.insert(inherited.end(), consumers.begin(), consumers.end());
            }
        }
        std::vector<core::SemanticId>().swap(consumers);
    }
}
void Lowerer::cover(Driver& driver, int64_t begin, int64_t end, int guard) {
    if (begin == end) return;
    const auto split = [&](int64_t position) {
        auto next = driver.coverage.upper_bound(position);
        const int value = std::prev(next)->second;
        return driver.coverage.try_emplace(position, value).first;
    };
    const auto first = split(begin), last = split(end);
    for (auto at = first; at != last; ++at) at->second = semantics_.guards.disjunction(at->second, guard);
}
void Lowerer::appendUpdate(Driver& driver, ValueId enable, std::span<const ExprId> indices,
                          ValueId data, const LogicalType& fullType, Range range) {
    if (!driver.updates) {
        driver.updates = std::make_unique<DriverUpdates>();
        auto base = driver.current ? view(driver.current, fullType, range) : invalid(fullType, range);
        driver.updates->operands.push_back(base);
        driver.pieces.reset();
        pendingUpdates_.push_back(&driver);
    }
    auto& updates = *driver.updates;
    updates.range = range;
    updates.indexCounts.push_back(static_cast<int64_t>(indices.size()));
    updates.operands.push_back(enable);
    for (const auto expression : indices) {
        auto value = index(expression);
        auto type = graph_.valueLogicalType(value);
        type.isSigned = false;
        type.shape.clear();
        value = view(value, type, range);
        updates.operands.push_back(value);
    }
    updates.operands.push_back(data);
}
ValueId Lowerer::readPiece(const DriverPieces::value_type& entry, Range range) {
    const auto& [begin, piece] = entry;
    return slice(piece.value, piece.sourceOffset, piece.end - begin, false, range);
}
// Static writes update disjoint pieces. Packing the whole array after every
// element would retain a quadratic number of dead concat operands.
void Lowerer::materializePieces(Driver& driver) {
    if (!driver.pendingPieces) return;
    const auto& range = *std::exchange(driver.pendingPieces, nullptr);
    const auto fullType = graph_.valueLogicalType(driver.value);
    auto flatType = fullType;
    flatType.shape.clear();
    flatType.isSigned = false;
    std::vector<ValueId> parts;
    parts.reserve(driver.pieces->size());
    // Preserve element layout for large dense vectors. A scalar concat followed
    // by an unpack would generate an enormous integer in the waveform replay.
    if (fullType.shape.size() == 1 && fullType.shape.front() >= 1024 &&
        2 * std::ssize(*driver.pieces) >= fullType.shape.front()) {
        auto element = fullType;
        element.width = fullType.leafWidth();
        element.shape.clear();
        parts.reserve(fullType.shape.front());
        for (const auto& entry : *driver.pieces) {
            const auto& [begin, piece] = entry;
            if (piece.end - begin == element.width) {
                parts.push_back(view(readPiece(entry, range), element, range));
                continue;
            }
            // A surviving run from a whole-vector assignment is still an
            // array. Index its original source without packing it first.
            auto source = piece.value;
            const auto def = graph_.valueDef(source);
            if (def && graph_.opKind(def) == dialect::grh::op::assign &&
                graph_.valueLogicalType(graph_.opOperands(def).front()) == fullType)
                source = graph_.opOperands(def).front();
            const bool array = graph_.valueLogicalType(source) == fullType;
            for (auto pos = begin; pos < piece.end; pos += element.width) {
                const auto bit = piece.sourceOffset + pos - begin;
                parts.push_back(array ? op(dialect::grh::op::sliceArray, element,
                    {source, number(bit / element.width, 32, range)}, range) :
                    slice(source, bit, element.width, element.isSigned, range));
            }
        }
        driver.current = op(dialect::grh::op::arrayCreate, fullType, parts, range);
        return;
    }
    for (auto it = driver.pieces->rbegin(); it != driver.pieces->rend(); ++it)
        parts.push_back(readPiece(*it, range));
    const auto packed = parts.size() == 1 ? parts.front() :
        op(::wolvrix::lib::dialect::grh::op::concat, flatType, parts, range);
    driver.current = view(packed, fullType, range);
}
void Lowerer::finishUpdates() {
    for (auto* driver : pendingUpdates_) {
        auto& updates = *driver->updates;
        SemanticScope scope(currentSemantic_, driver->semantic);
        const auto publish = [&](const std::vector<ValueId>& operands) {
            if (updates.indexCounts.empty()) return operands.front();
            std::vector<dialect::grh::CombArrayUpdateEntry> entries;
            entries.reserve(updates.indexCounts.size());
            std::size_t offset = 1;
            for (const auto count : updates.indexCounts) {
                const auto rank = static_cast<std::size_t>(count);
                entries.push_back({operands[offset], std::span(operands).subspan(offset + 1, rank),
                                   operands[offset + rank + 1]});
                offset += rank + 2;
            }
            const auto value = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph_, operands.front(), entries);
            const auto operation = graph_.valueDef(value);
            graph_.setOpAndValueSrcLocView(operation, value, location(updates.range));
            setOpSemantic(operation);
            return value;
        };
        driver->current = publish(updates.operands);
        driver->updates.reset();
    }
    pendingUpdates_.clear();
}
bool Lowerer::tracksInvalidation(const Driver& driver, const AccessPath& path) const {
    if (!driver.value || !driver.regSymbol.empty() ||
        semantics_.memoryPorts.contains(path.name) || semantics_.memories.contains(std::string(path.name)))
        return false;
    const auto kind = semantics_.resolvedKind(driver.leaf.type);
    return kind == TypeKind::UInt || kind == TypeKind::SInt;
}

void Lowerer::connect(const Connection& connection) {
    if (!connection.guard) return;
    AccessPath path;
    if (!access(connection.sink.expression, path)) throw Error(connection.range, "connect requires a component destination");
    path.fields.append(connection.sink.fields);
    auto& driver = findDriver(path.name, path.fields.span());
    if (!driver.value) return;
    SemanticScope scope(currentSemantic_, driver.regSymbol.empty() ? driver.semantic : driver.nextSemantic);
    const auto fullType = graph_.valueLogicalType(driver.value);
    auto dataType = fullType;
    for (std::size_t i = 0; i < path.indices.size(); ++i) dataType.width /= fullType.shape[i];
    dataType.shape.erase(dataType.shape.begin(), dataType.shape.begin() + path.indices.size());
    for (std::size_t i = 0; i < path.indices.size(); ++i)
        if (const auto fixed = semantics_.staticIndex(path.indices[i]); fixed && *fixed >= fullType.shape[i]) {
            if (connection.define) throw Error(connection.range, "probe definition requires a static component destination");
            return;
        }
    bool wholeConnect = connection.guard == 1;
    if (connection.invalid || driver.definedGuard != 1) {
        if (fullType.shape.empty() && !connection.define && tracksInvalidation(driver, path)) {
            const auto previous = semantics_.guards.conjunction(driver.definedGuard,
                semantics_.guards.negate(connection.guard));
            if (connection.invalid) {
                driver.definedGuard = previous;
                if (previous && driver.current) {
                    cover(driver, 0, fullType.width, connection.guard);
                    return;
                }
            } else {
                driver.definedGuard = semantics_.guards.disjunction(previous, connection.guard);
            }
            wholeConnect = !previous;
        }
    }
    core::SemanticId directSource = 0;
    // FIRTool ties unresolved invalid connections to zero in the emitted
    // SV. Keep this local to invalidate statements: disabled reads and
    // division by zero still produce X.
    const auto referenced = !connection.invalid ?
        expression(connection.source.expression, connection.source.fields, &directSource) :
        options_.invalidPolicy == FirrtlInvalidPolicy::FirtoolSv ? constant(dataType, "0", connection.range) :
        invalid(dataType, connection.range);
    auto data = connection.invalid ? referenced : adapt(referenced, dataType, connection.range);
    if (semantics_.memoryPorts.contains(path.name)) {
        const LogicalType bit{core::ValueType::Logic, 1, false};
        MemoryWrite write{guard(connection.guard, connection.range), {}, data, connection.range};
        write.indices.reserve(path.indices.size());
        for (std::size_t i = 0; i < path.indices.size(); ++i) {
            const auto value = index(path.indices[i]);
            write.indices.push_back(value);
            if (!semantics_.staticIndex(path.indices[i]))
                write.enable = op(::wolvrix::lib::dialect::grh::op::bitAnd, bit,
                    {write.enable, inBounds(value, fullType.shape[i], connection.range)}, connection.range);
        }
        auto& writes = memoryWrites_[&driver];
        if (write.indices.empty() && connection.guard == 1) writes.clear();
        writes.push_back(std::move(write));
        return;
    }
    if (!driver.regSymbol.empty()) {
        const auto& state = *semantics_.declaration(path.name).state;
        auto enable = guard(connection.guard, connection.range);
        const LogicalType bit{core::ValueType::Logic, 1, false};
        const auto asyncReset = effectiveAsyncReset(driver, state);
        if (state.reset && !driver.omitInvalidReset) {
            const auto reset = op(::wolvrix::lib::dialect::grh::op::bitNot, bit, {expression(*state.reset)}, connection.range);
            if (currentSemantic_) graph_.setAttr(graph_.valueDef(reset), "firrtl.resetInhibit", true);
            enable = op(::wolvrix::lib::dialect::grh::op::bitAnd, bit, {enable, reset}, connection.range);
        }
        if (asyncReset && (!state.reset || driver.omitInvalidReset || *asyncReset != *state.reset)) {
            const auto reset = op(::wolvrix::lib::dialect::grh::op::bitNot, bit, {expression(*asyncReset)}, connection.range);
            if (currentSemantic_) graph_.setAttr(graph_.valueDef(reset), "firrtl.resetInhibit", true);
            enable = op(::wolvrix::lib::dialect::grh::op::bitAnd, bit, {enable, reset}, connection.range);
        }
        std::vector<ValueId> indices;
        indices.reserve(path.indices.size());
        for (std::size_t i = 0; i < path.indices.size(); ++i) {
            const auto value = index(path.indices[i]); indices.push_back(value);
            if (semantics_.staticIndex(path.indices[i])) continue;
            enable = op(::wolvrix::lib::dialect::grh::op::bitAnd, bit, {enable, inBounds(value, fullType.shape[i], connection.range)}, connection.range);
        }
        stateWrite(driver, state, enable, indices, data, connection.range);
        return;
    }
    driver.directSource = path.indices.empty() && wholeConnect && data == referenced
        ? directSource : 0;
    int64_t offset = 0, stride = fullType.width; bool staticWrite = true;
    for (std::size_t i = 0; i < path.indices.size(); ++i) {
        stride /= fullType.shape[i]; const auto fixed = semantics_.staticIndex(path.indices[i]);
        if (!fixed || *fixed >= fullType.shape[i]) staticWrite = false;
        else offset += *fixed * stride;
    }
    if (connection.define) {
        if (!staticWrite) throw Error(connection.range, "probe definition requires a static component destination");
        for (auto at = driver.coverage.begin(); std::next(at) != driver.coverage.end(); ++at)
            if (at->first < offset + dataType.width && std::next(at)->first > offset && at->second)
                throw Error(connection.range, "probe has multiple definitions");
    }
    if (staticWrite) cover(driver, offset, offset + dataType.width, connection.guard);

    auto flatType = fullType; flatType.shape.clear(); flatType.isSigned = false;
    auto splitPiece = [&](int64_t position) {
        if (position <= 0 || position >= fullType.width || !driver.pieces) return;
        auto next = driver.pieces->upper_bound(position);
        if (next == driver.pieces->begin()) return;
        auto piece = std::prev(next);
        if (position == piece->first || position >= piece->second.end) return;
        const auto begin = piece->first;
        auto upper = piece->second;
        // Keep both ranges relative to their original source. Repeated splits
        // must not build a chain of progressively narrower shift temporaries.
        upper.sourceOffset += position - begin;
        piece->second.end = position;
        driver.pieces->emplace(position, upper);
    };
    auto ensurePieces = [&]() {
        if (driver.pieces) return;
        const auto base = driver.current ? view(driver.current, flatType, connection.range) : invalid(flatType, connection.range);
        driver.pieces = std::make_unique<DriverPieces>();
        const int defined = driver.current || !driver.trackPieceDefinedGuards;
        driver.pieces->emplace(0, DriverPiece{fullType.width, base, defined});
    };
    auto replacePieceRange = [&](ValueId value, int definedGuard = 1) {
        ensurePieces();
        splitPiece(offset); splitPiece(offset + dataType.width);
        auto first = driver.pieces->lower_bound(offset);
        auto last = driver.pieces->lower_bound(offset + dataType.width);
        driver.pieces->erase(first, last);
        driver.pieces->emplace(offset, DriverPiece{offset + dataType.width, value, definedGuard});
        driver.pendingPieces = &connection.range;
    };
    if (driver.updates || !staticWrite) {
        if (driver.updates && path.indices.empty() && connection.guard == 1) {
            // An unconditional whole connect retires all earlier connection
            // intents, including dynamic indices and their array boundary.
            driver.updates->operands.assign(1, data);
            driver.updates->indexCounts.clear();
            return;
        }
        // Expanding a last-axis write onto invalid lanes gives mux(sel, data,
        // invalid) for each lane. FIRTool folds each such mux to data. Only
        // replace a completely invalid row, never a defined or pending write.
        if (firtoolRules() && !driver.updates &&
            !connection.invalid && driver.pieces && driver.trackPieceDefinedGuards &&
            !semantics_.staticIndex(path.indices[path.indices.size() - 1])) {
            const auto lanes = fullType.shape[path.indices.size() - 1];
            const auto end = offset + lanes * stride;
            const auto prefix = path.indices.span().first(path.indices.size() - 1);
            const auto first = std::prev(driver.pieces->upper_bound(offset));
            const bool fixedRow = std::all_of(prefix.begin(), prefix.end(),
                [&](ExprId id) { return semantics_.staticIndex(id).has_value(); });
            // A second write of the broadcast element is a no-op. Keep the
            // piece map intact so unrelated invalid rows retain provenance.
            if (fixedRow && first->first == offset && first->second.end == end &&
                graph_.valueWidth(first->second.value) == end - offset) {
                const auto def = graph_.valueDef(first->second.value);
                if (def && graph_.opKind(def) == dialect::grh::op::replicate &&
                    graph_.opOperands(def).front() == data) return;
            }
            if (fixedRow && std::all_of(first, driver.pieces->lower_bound(end),
                    [](const auto& part) { return !part.second.definedGuard; })) {
                const LogicalType row{core::ValueType::Logic, static_cast<int32_t>(end - offset), false};
                auto element = dataType;
                element.shape.clear();
                element.isSigned = false;
                const auto incoming = view(data, element, connection.range);
                const auto repeated = op(dialect::grh::op::replicate, row, {incoming}, connection.range);
                graph_.setAttr(graph_.valueDef(repeated), "rep", int64_t(lanes));
                dataType.width = row.width;
                replacePieceRange(repeated);
                return;
            }
        }
        // Later connections remain an ordered batch on the unpublished accumulator.
        materializePieces(driver);
        appendUpdate(driver, guard(connection.guard, connection.range), path.indices.span(), data,
                     fullType, connection.range);
        return;
    }
    if ((connection.invalid || driver.trackPieceDefinedGuards) && !fullType.shape.empty() &&
        !connection.define && tracksInvalidation(driver, path)) {
        driver.trackPieceDefinedGuards = true;
        if (path.indices.empty() && connection.guard == 1) {
            driver.pendingPieces = nullptr;
            driver.current = data;
            driver.pieces.reset();
            driver.trackPieceDefinedGuards = connection.invalid;
            if (connection.invalid)
                replacePieceRange(view(data, flatType, connection.range), 0);
            return;
        }

        ensurePieces();
        const auto end = offset + dataType.width;
        splitPiece(offset);
        splitPiece(end);
        const auto first = driver.pieces->lower_bound(offset);
        const auto last = driver.pieces->lower_bound(end);
        const auto keep = semantics_.guards.negate(connection.guard);
        auto partType = dataType;
        partType.shape.clear();
        partType.isSigned = false;
        const auto part = view(data, partType, connection.range);
        const auto hasPriorDefinedPath = [&](const auto& entry) {
            return semantics_.guards.conjunction(entry.second.definedGuard, keep) != 0;
        };
        if (std::none_of(first, last, hasPriorDefinedPath)) {
            replacePieceRange(part, connection.invalid ? 0 : connection.guard);
            if (path.indices.empty() && data == referenced) {
                driver.pendingPieces = nullptr;
                driver.current = data;
                driver.directSource = directSource;
            }
            return;
        }

        // Each written subrange can have a different prior defined path.
        // An explicit invalidation retires coverage even when we reuse its old value.
        const auto enable = connection.invalid ? ValueId{} : guard(connection.guard, connection.range);
        for (auto at = first; at != last; ++at) {
            auto& piece = at->second;
            const auto previous = semantics_.guards.conjunction(piece.definedGuard, keep);
            if (connection.invalid && previous) {
                piece.definedGuard = previous;
                continue;
            }
            partType.width = static_cast<int32_t>(piece.end - at->first);
            const auto incoming = slice(part, at->first - offset, partType.width, false, connection.range);
            if (previous) {
                piece.value = op(::wolvrix::lib::dialect::grh::op::mux, partType,
                    {enable, incoming, readPiece(*at, connection.range)}, connection.range);
                graph_.setAttr(graph_.valueDef(piece.value), "firrtl.when", true);
            } else {
                piece.value = incoming;
            }
            piece.sourceOffset = 0;
            piece.definedGuard = connection.invalid ? 0 : semantics_.guards.disjunction(previous, connection.guard);
        }
        driver.pendingPieces = &connection.range;
        return;
    }
    const auto enable = wholeConnect && connection.guard != 1
        ? ValueId{} : guard(connection.guard, connection.range);
    if (!path.indices.empty() && staticWrite) {
        // Guard only the written slice. An array-wide mux would introduce
        // false dependencies from the condition to untouched elements.
        auto partType = dataType; partType.shape.clear(); partType.isSigned = false;
        ensurePieces();
        auto part = view(data, partType, connection.range);
        if (connection.guard != 1) {
            // Keep the old arm local to the written range, without retaining a whole-array snapshot.
            splitPiece(offset); splitPiece(offset + dataType.width);
            const auto first = driver.pieces->lower_bound(offset);
            auto last = driver.pieces->lower_bound(offset + dataType.width);
            std::vector<ValueId> priorParts;
            while (last != first) priorParts.push_back(readPiece(*--last, connection.range));
            const auto prior = priorParts.size() == 1 ? view(priorParts.front(), partType, connection.range) :
                op(::wolvrix::lib::dialect::grh::op::concat, partType, priorParts, connection.range);
            part = op(::wolvrix::lib::dialect::grh::op::mux, partType,
                {enable, part, prior}, connection.range);
            graph_.setAttr(graph_.valueDef(part), "firrtl.when", true);
        }
        replacePieceRange(part);
    } else {
        if (wholeConnect) {
            driver.pendingPieces = nullptr;
            driver.current = data;
        } else {
            materializePieces(driver);
            const auto current = driver.current ? driver.current : invalid(fullType, connection.range);
            driver.current = op(::wolvrix::lib::dialect::grh::op::mux, fullType,
                                {enable, data, view(current, fullType, connection.range)}, connection.range);
            graph_.setAttr(graph_.valueDef(driver.current), "firrtl.when", true);
        }
        driver.pieces = std::make_unique<DriverPieces>();
        driver.pieces->emplace(0, DriverPiece{fullType.width, view(driver.current, flatType, connection.range)});
    }
}
void Lowerer::drive(ValueId target, ValueId source, Range range, bool root,
                    core::SemanticId directSource) {
    if (!target) return;
    const auto operation = graph_.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::assign);
    graph_.addOperand(operation, source); graph_.addResult(operation, target); graph_.setOpSrcLocView(operation, location(range));
    setOpSemantic(operation);
    if (directSource && currentSemantic_) {
        // The root reference belongs to the assignment's data operand.
        // References from guards and earlier connects keep their own context.
        auto uses = graph_.semanticBoundaryUsesForNode(currentSemantic_);
        const core::SemanticBoundaryUse reference{directSource, currentSemantic_, source};
        if (auto at = std::ranges::find(uses, reference); at != uses.end()) {
            at->user = operation;
            at->operandIndex = 0;
            graph_.replaceSemanticBoundaryUsesForNode(currentSemantic_, uses);
        }
    }
    if (root && currentSemantic_) {
        const std::span<const core::SemanticId> semantic(&currentSemantic_, 1);
        graph_.setValueSemanticIds(target, semantic);
    }
}

bool Lowerer::memorySource(const LeafKey& key) const {
    const auto found = semantics_.memories.find(key.first);
    if (found == semantics_.memories.end() || !found->second.standard || key.second.size() < 2) return false;
    for (const auto& port : found->second.ports)
        if (port.name == key.second[0] && port.read && key.second[1] == (port.write ? "rdata" : "data")) return true;
    return false;
}
ValueId Lowerer::pipeline(ValueId data, ValueId clock, int64_t stages, Range range, bool readAddress,
                          ValueId inputEnable) {
    const auto type = graph_.valueLogicalType(data);
    for (int64_t i = 0; i < stages; ++i) {
        core::SemanticId current = 0, next = 0;
        if (const auto* tree = graph_.semanticTree()) {
            if (!currentSemantic_) throw std::logic_error("FIRRTL memory pipeline has no consumer Node");
            const auto parent = tree->node(currentSemantic_).parent;
            const auto name = std::string(tree->name(currentSemantic_)) +
                (readAddress ? "$ADDR" : "$PIPE") + std::to_string(semanticPipelineIndices_[currentSemantic_]++);
            current = generatedSemantic(parent, name);
            next = generatedSemantic(parent, name + "$NEXT");
            // A delayed address belongs below its read port in the flattened
            // name. Before flattening the port must remain a leaf Node.
            if (readAddress && stages == 1) {
                semanticReadAddressNodes_.insert(semanticReadAddressNodes_.end(),
                    {currentSemantic_, current, next});
            }
        }
        const auto state = graph_.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl);
        const std::string symbol(graph_.getOperation(state).symbolText());
        dialect::grh::setStateLogicalType(graph_, state, type);
        initializeState(state, type, range);
        graph_.setAttr(state, "firrtl.memoryPipeline", true);
        setOpSemantic(state, current);
        const auto write = graph_.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::registerWritePort);
        {
            SemanticScope scope(currentSemantic_, next);
            const auto enable = i == 0 && inputEnable ? inputEnable : number(1, 1, range);
            for (const auto value : {enable, data, clock}) graph_.addOperand(write, value);
        }
        graph_.setAttr(write, "regSymbol", symbol); graph_.setAttr(write, "eventEdge", std::vector<std::string>{"posedge"});
        graph_.setAttr(write, "firrtl.clockOperand", int64_t(2));
        writerOrder_.assign(graph_, write, symbol);
        graph_.setOpSrcLocView(write, location(range));
        setOpSemantic(write, next);
        if (current && next) graph_.addSemanticBoundaryUse({next, current, {}, write,
            std::numeric_limits<uint32_t>::max(), "state_update"});
        {
            SemanticScope scope(currentSemantic_, current);
            data = op(::wolvrix::lib::dialect::grh::op::registerReadPort, type, {}, range);
        }
        graph_.setAttr(graph_.valueDef(data), "regSymbol", symbol);
        if (current) graph_.setValueSemanticIds(data, std::span<const core::SemanticId>(&current, 1));
    }
    return data;
}
void Lowerer::memories() {
    const LogicalType bit{core::ValueType::Logic, 1, false};
    const auto both = [&](ValueId a, ValueId b, Range r) { return op(::wolvrix::lib::dialect::grh::op::bitAnd, bit, {a, b}, r); };
    slang::flat_hash_map<ValueId, ValueId, core::ValueIdHash> aliases;
    for (const auto& [key, driver] : drivers_)
        if (driver.value && driver.current) aliases.emplace(driver.value, driver.current);
    const auto clockSource = [&](ValueId clock) {
        slang::flat_hash_set<ValueId, core::ValueIdHash> visited;
        while (visited.insert(clock).second) {
            if (const auto found = aliases.find(clock); found != aliases.end()) { clock = found->second; continue; }
            const auto definition = graph_.valueDef(clock);
            if (!definition || graph_.opKind(definition) != ::wolvrix::lib::dialect::grh::op::assign) break;
            const auto operands = graph_.opOperands(definition);
            if (operands.size() != 1 || graph_.valueWidth(operands[0]) != 1) break;
            clock = operands[0];
        }
        return clock;
    };
    const auto knownZeroAddress = [&](ExprId id) {
        if (const auto index = semantics_.staticIndex(id)) return *index == 0;
        AccessPath path;
        if (!access(id, path) || !path.indices.empty()) return false;
        auto value = findDriver(path.name, path.fields.span()).value;
        slang::flat_hash_set<ValueId, core::ValueIdHash> visited;
        while (value && visited.insert(value).second) {
            if (const auto found = aliases.find(value); found != aliases.end()) {
                value = found->second;
                continue;
            }
            const auto definition = graph_.valueDef(value);
            if (!definition) return false;
            if (graph_.opKind(definition) == ::wolvrix::lib::dialect::grh::op::constant) {
                const auto literal = graph_.opAttrRange(definition).find("constValue");
                if (!literal) return false;
                const auto bits = slang::SVInt::fromString(*literal->value().get<std::string>());
                return !bits.hasUnknown() && bits == 0;
            }
            const auto operands = graph_.opOperands(definition);
            if (graph_.opKind(definition) != ::wolvrix::lib::dialect::grh::op::assign || operands.size() != 1 ||
                graph_.valueWidth(operands[0]) != graph_.valueWidth(value)) return false;
            value = operands[0];
        }
        return false;
    };
    for (const auto& [name, memory] : semantics_.memories) {
        const bool svRead = options_.invalidPolicy == FirrtlInvalidPolicy::FirtoolSv;
        const bool canScalarize = !svRead && !memory.standard && memory.depth == 1 && memory.readLatency == 0 &&
            memory.readUnderWrite == "undefined" &&
            std::ranges::any_of(memory.ports, [](const auto& port) { return port.read; }) &&
            std::ranges::count_if(memory.ports, [](const auto& port) { return port.write; }) == 1 &&
            std::ranges::all_of(memory.ports, [&](const auto& port) { return knownZeroAddress(*port.address); });
        if (memory.readUnderWrite == "undefined") {
            std::vector<std::string> warnings;
            if (const auto existing = graph_.metadata("firrtl.readUnderWriteWarnings"))
                warnings = std::get<std::vector<std::string>>(*existing);
            warnings.push_back("memory '" + name + "' read-under-write=undefined uses new-value collision behavior" +
                (svRead ? " and returns X when disabled" :
                 options_.invalidPolicy == FirrtlInvalidPolicy::Firtool && memory.readLatency > 0 ?
                 " and holds the read address when disabled" : " and ungated disabled/OOB reads for two-state simulation"));
            graph_.setMetadata("firrtl.readUnderWriteWarnings", warnings);
        }
        std::map<std::string, ValueId> writeModes;
        if (!memory.standard) for (const auto& port : memory.ports) if (port.read && port.write) {
            std::vector<core::SemanticId> semantics;
            for (const auto& leaf : semantics_.leavesCached(memory.data)) {
                const auto semantic = findDriver(port.name, leaf.fields).semantic;
                if (semantic) semantics.push_back(semantic);
            }
            const auto operationBegin = graph_.operations().size();
            auto mode = number(0, 1, port.range);
            for (const auto& leaf : semantics_.leavesCached(memory.data)) {
                const auto& driver = findDriver(port.name, leaf.fields);
                const auto writes = memoryWrites_.find(&driver);
                if (writes == memoryWrites_.end()) continue;
                for (const auto& write : writes->second)
                    mode = op(::wolvrix::lib::dialect::grh::op::bitOr, bit, {mode, write.enable}, port.range);
            }
            const auto operations = graph_.operations();
            for (std::size_t i = operationBegin; i < operations.size(); ++i)
                if (!semantics.empty() && graph_.opSemanticIds(operations[i]).empty())
                    graph_.setOpSemanticIds(operations[i], semantics);
            writeModes.emplace(port.name, mode);
        }
        struct Port {
            const MemoryPort* source; core::SemanticId semantic = 0;
            ValueId address, clock, readEnable, writeEnable, delayedWriteMode;
            ValueId writeAddress, writeData, writeMask;
        };
        core::SemanticPathId memoryPath = 0, storagePath = 0;
        for (const auto& leaf : semantics_.leavesCached(memory.data)) {
            const auto type = logical(leaf);
            const bool scalar = canScalarize && type.width && type.shape.empty();
            const auto* tree = graph_.semanticTree();
            core::SemanticId storageSemantic = 0;
            if (scalar) storageSemantic = semanticLeaf(name, leaf.fields);
            else if (tree) {
                if (!memoryPath) memoryPath = semanticPath(tree->root(), name);
                if (leaf.fields.empty()) storageSemantic = generatedSemantic(memoryPath, "$storage");
                else {
                    if (!storagePath) {
                        std::string local = "$storage";
                        for (uint32_t suffix = 1; semanticNames_.contains({memoryPath, local}); ++suffix)
                            local = "$storage$" + std::to_string(suffix);
                        storagePath = semanticPath(memoryPath, local);
                    }
                    auto parent = storagePath;
                    for (std::size_t i = 0; i + 1 < leaf.fields.size(); ++i)
                        parent = semanticPath(parent, leaf.fields[i]);
                    storageSemantic = generatedSemantic(parent, leaf.fields.back());
                }
            }
            if (!type.width) continue;
            auto storage = type;
            if (!scalar) {
                storage.shape.insert(storage.shape.begin(), memory.depth);
                if (memory.depth > std::numeric_limits<int64_t>::max() / type.width)
                    throw Error(memory.range, "FIRRTL memory total width exceeds int64 range");
                storage.width = type.width * memory.depth;
            }
            const auto state = graph_.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl);
            const std::string symbol(graph_.getOperation(state).symbolText());
            dialect::grh::setStateLogicalType(graph_, state, storage);
            initializeState(state, storage, memory.range);
            graph_.setAttr(state, "firrtl.memory", name); graph_.setAttr(state, "firrtl.readUnderWrite", memory.readUnderWrite);
            graph_.setAttr(state, "firrtl.memoryDepth", static_cast<int64_t>(memory.depth));
            graph_.setAttr(state, "firrtl.memoryReadLatency", static_cast<int64_t>(memory.readLatency));
            graph_.setAttr(state, "firrtl.memoryWriteLatency", static_cast<int64_t>(memory.writeLatency));
            setOpSemantic(state, storageSemantic);
            ValueId scalarData;
            if (scalar) {
                SemanticScope scope(currentSemantic_, storageSemantic);
                scalarData = op(::wolvrix::lib::dialect::grh::op::registerReadPort, type, {}, memory.range);
                graph_.setAttr(graph_.valueDef(scalarData), "regSymbol", symbol);
                if (storageSemantic) graph_.setValueSemanticIds(scalarData, std::span(&storageSemantic, 1));
            }
            std::vector<Port> ports;
            for (const auto& port : memory.ports) {
                const auto field = [&](std::string_view member, bool data = false) -> Driver& {
                    std::vector<std::string> path{port.name, std::string(member)};
                    if (data) path.insert(path.end(), leaf.fields.begin(), leaf.fields.end());
                    return findDriver(name, path);
                };
                Port lowered{&port};
                if (memory.standard) {
                    std::vector<std::string> semanticPath{port.name, port.read ? (port.write ? "rdata" : "data") : "data"};
                    semanticPath.insert(semanticPath.end(), leaf.fields.begin(), leaf.fields.end());
                    lowered.semantic = findDriver(name, semanticPath).semantic;
                } else {
                    lowered.semantic = findDriver(port.name, leaf.fields).semantic;
                }
                // An ungated read from the sole row has no address or clock
                // dependency. Keep the clock exclusively on the actual writer.
                if (scalar && !port.write) {
                    ports.push_back(lowered);
                    continue;
                }
                SemanticScope scope(currentSemantic_, lowered.semantic);
                const auto setReadMode = [&](ValueId mode) {
                    // The SV wrapper has separate enable and mode flops.
                    // They power up independently before the first clock.
                    if (svRead && memory.readLatency && memory.readUnderWrite != "old")
                        lowered.delayedWriteMode = mode;
                    else
                        lowered.readEnable = both(lowered.readEnable,
                            op(dialect::grh::op::bitNot, bit, {mode}, port.range), port.range);
                };
                if (memory.standard) {
                    auto address = field("addr").value;
                    lowered.address = address ? address : number(0, 1, port.range);
                    lowered.clock = clockSource(field("clk").current ? field("clk").current : field("clk").value);
                    lowered.readEnable = lowered.writeEnable = field("en").value;
                    boundaryReference(field("addr").semantic, lowered.address);
                    boundaryReference(field("clk").semantic, lowered.clock);
                    boundaryReference(field("en").semantic, lowered.readEnable);
                    if (port.read && port.write) {
                        const auto mode = field("wmode").value;
                        boundaryReference(field("wmode").semantic, mode);
                        setReadMode(mode);
                        lowered.writeEnable = both(lowered.writeEnable, mode, port.range);
                    }
                    if (port.write) {
                        lowered.writeData = field(port.read ? "wdata" : "data", true).value;
                        const auto mask = field(port.read ? "wmask" : "mask", true).value;
                        boundaryReference(field(port.read ? "wdata" : "data", true).semantic, lowered.writeData);
                        boundaryReference(field(port.read ? "wmask" : "mask", true).semantic, mask);
                        const auto& maskType = graph_.valueLogicalType(mask);
                        if (type.shape.empty()) {
                            lowered.writeMask = type.width == 1 ? view(mask, type, port.range) : op(::wolvrix::lib::dialect::grh::op::replicate, type, {mask}, port.range);
                            if (type.width != 1) graph_.setAttr(graph_.valueDef(lowered.writeMask), "rep", int64_t(type.width));
                        } else {
                            // Repeat each mask leaf's bit across its corresponding data element.
                            std::vector<ValueId> elements; const auto count = maskType.width;
                            for (int64_t i = 0; i < count; ++i) {
                                const auto selected = slice(mask, i, 1, false, port.range);
                                const auto width = type.width / count;
                                auto expanded = selected;
                                if (width > 1) { expanded = op(::wolvrix::lib::dialect::grh::op::replicate, {core::ValueType::Logic, width, false}, {selected}, port.range); graph_.setAttr(graph_.valueDef(expanded), "rep", width); }
                                elements.insert(elements.begin(), expanded);
                            }
                            auto flat = type; flat.shape.clear(); flat.isSigned = false;
                            lowered.writeMask = view(elements.size() == 1 ? elements[0] : op(::wolvrix::lib::dialect::grh::op::concat, flat, elements, port.range), type, port.range);
                        }
                    }
                } else {
                    if (!scalar) {
                        lowered.address = index(*port.address);
                        lowered.readEnable = guard(port.guard, port.range);
                    }
                    lowered.clock = clockSource(expression(*port.clock));
                    if (!scalar && port.read && port.write) setReadMode(writeModes.at(port.name));
                }
                if (memory.standard && port.write) {
                    lowered.writeEnable = both(lowered.writeEnable, op(::wolvrix::lib::dialect::grh::op::reduceOr, bit, {lowered.writeMask}, port.range), port.range);
                    lowered.writeAddress = lowered.address;
                    for (int64_t i = 1; i < memory.writeLatency; ++i) {
                        if (!scalar) lowered.writeAddress = pipeline(lowered.writeAddress, lowered.clock, 1, port.range);
                        lowered.writeEnable = pipeline(lowered.writeEnable, lowered.clock, 1, port.range);
                    }
                    lowered.writeData = pipeline(lowered.writeData, lowered.clock, memory.writeLatency - 1, port.range);
                    lowered.writeMask = pipeline(lowered.writeMask, lowered.clock, memory.writeLatency - 1, port.range);
                }
                ports.push_back(lowered);
            }
            for (const auto& port : ports) if (port.source->write) {
                SemanticScope scope(currentSemantic_, port.semantic);
                if (scalar && storageSemantic && port.semantic && !port.source->read) {
                    auto& semanticTree = *graph_.semanticTree();
                    const auto parent = semanticTree.node(storageSemantic).parent;
                    const auto nextName = std::string(semanticTree.name(storageSemantic)) + "$NEXT";
                    // The single write-only port implements the scalar register's next state.
                    semanticTree.renameNode(port.semantic, parent, reserveGeneratedSemanticName(parent, nextName));
                }
                const auto emitWrite = [&](ValueId enable, ValueId address, std::span<const ValueId> indices,
                                           ValueId data, ValueId mask, Range range) {
                    const auto writer = graph_.createTemporaryOperation(scalar ? ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort
                                                                              : ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort);
                    graph_.addOperand(writer, enable);
                    if (!scalar) graph_.addOperand(writer, address);
                    for (const auto index : indices) graph_.addOperand(writer, index);
                    graph_.addOperand(writer, data);
                    graph_.addOperand(writer, mask);
                    const auto clockOperand = static_cast<uint32_t>(graph_.opOperands(writer).size());
                    graph_.addOperand(writer, port.clock);
                    graph_.setAttr(writer, "firrtl.clockOperand", int64_t(clockOperand));
                    graph_.setAttr(writer, "regSymbol", symbol);
                    graph_.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
                    writerOrder_.assign(graph_, writer, symbol);
                    graph_.setOpSrcLocView(writer, location(range));
                    setOpSemantic(writer);
                    bindClockReferences(port.clock, writer, clockOperand);
                    if (storageSemantic && port.semantic) graph_.addSemanticBoundaryUse({port.semantic, storageSemantic,
                        {}, writer, std::numeric_limits<uint32_t>::max(), "storage_write"});
                };
                if (memory.standard) {
                    emitWrite(port.writeEnable, port.writeAddress, {}, port.writeData, port.writeMask, port.source->range);
                    continue;
                }
                const auto& driver = findDriver(port.source->name, leaf.fields);
                const auto writes = memoryWrites_.find(&driver);
                if (writes == memoryWrites_.end()) continue;
                const auto accessed = guard(port.source->guard, port.source->range);
                for (const auto& write : writes->second) {
                    const auto dataType = graph_.valueLogicalType(write.data);
                    const auto mask = constant(dataType, std::string(dataType.width, '1'), write.range);
                    emitWrite(both(accessed, write.enable, write.range), port.address,
                              write.indices, write.data, mask, write.range);
                }
            }
            for (const auto& port : ports) {
                SemanticScope scope(currentSemantic_, port.semantic);
                ValueId data;
                if (port.source->read && scalar) {
                    data = scalarData;
                    boundaryReference(storageSemantic, data);
                } else if (port.source->read) {
                    auto address = port.address, enable = port.readEnable;
                    const bool delayAddress = memory.readUnderWrite != "old";
                    // An undefined collision policy does not make a disabled read
                    // valid. The SV wrapper samples the address and read enable
                    // unconditionally, then selects X for disabled reads.
                    const bool gateRead = svRead || memory.readUnderWrite != "undefined";
                    if (delayAddress) {
                        // Preserve the held-address two-state memory model.
                        const bool hold = !gateRead && options_.invalidPolicy == FirrtlInvalidPolicy::Firtool;
                        address = pipeline(address, port.clock, memory.readLatency, port.source->range, true,
                                           hold ? enable : ValueId{});
                        if (gateRead) enable = pipeline(enable, port.clock, memory.readLatency, port.source->range);
                        if (port.delayedWriteMode) {
                            const auto range = port.source->range;
                            const auto mode = pipeline(port.delayedWriteMode, port.clock, memory.readLatency, range);
                            enable = both(enable, op(dialect::grh::op::bitNot, bit, {mode}, range), range);
                        }
                    }
                    data = op(::wolvrix::lib::dialect::grh::op::registerReadArrayPort, type, {address}, port.source->range);
                    graph_.setAttr(graph_.valueDef(data), "regSymbol", symbol);
                    if (storageSemantic && port.semantic) graph_.addSemanticBoundaryUse({storageSemantic, port.semantic,
                        {}, graph_.valueDef(data), std::numeric_limits<uint32_t>::max(), "storage_read"});
                    if (gateRead) data = op(::wolvrix::lib::dialect::grh::op::mux, type, {enable, data, invalid(type, port.source->range)}, port.source->range);
                    if (options_.randomizeDisabledReads && !gateRead && memory.readLatency == 1) {
                        // The wrapper samples complete random words on every port clock,
                        // independently of the read enable and address register.
                        const auto range = port.source->range;
                        const auto ren = pipeline(enable, port.clock, 1, range);
                        std::vector<ValueId> words;
                        for (int64_t i = 0; i < type.width; i += 32) {
                            const auto word = op(dialect::grh::op::systemFunction,
                                {core::ValueType::Logic, 32, true}, {}, range);
                            const auto fn = graph_.valueDef(word);
                            graph_.setAttr(fn, "name", std::string("random"));
                            graph_.setAttr(fn, "hasSideEffects", true);
                            graph_.setAttr(fn, "procKind", std::string("always"));
                            graph_.setAttr(fn, "hasTiming", true);
                            words.push_back(word);
                        }
                        const LogicalType packed{core::ValueType::Logic, static_cast<int32_t>(words.size() * 32), false};
                        const auto bits = words.size() == 1 ? view(words.front(), packed, range) :
                            op(dialect::grh::op::concat, packed, words, range);
                        const auto random = pipeline(bits, port.clock, 1, range);
                        const auto fallback = view(slice(random, 0, type.width, false, range), type, range);
                        data = op(dialect::grh::op::mux, type, {ren, data, fallback}, range);
                    }
                    if (!delayAddress) data = pipeline(data, port.clock, memory.readLatency, port.source->range);
                } else data = invalid(type, port.source->range);
                std::vector<std::string> fields;
                std::string target = port.source->name;
                if (memory.standard) {
                    if (!port.source->read) continue;
                    target = name; fields = {port.source->name, port.source->write ? "rdata" : "data"};
                }
                fields.insert(fields.end(), leaf.fields.begin(), leaf.fields.end());
                // Write-only mports have no expression value. Their data is
                // consumed directly from the ordered connection driver.
                if (memory.standard || port.source->read)
                    drive(findDriver(target, fields).value, data, port.source->range, false, scalar ? storageSemantic : 0);
            }
        }
    }
}
void Lowerer::effects() {
    const LogicalType bit{core::ValueType::Logic, 1, false};
    auto record = [&](Range range, ValueId hit, std::string_view arm, ValueId clock, std::string kind) {
        const auto enabled = number(1, 1, range);
        const auto task = graph_.createOperation(::wolvrix::lib::dialect::grh::op::systemTask);
        nameCoverageSite(graph_, task);
        graph_.addOperand(task, enabled);
        graph_.addOperand(task, hit);
        graph_.setAttr(task, "name", "__grh_cov_" + kind + "\t" + std::string(sourceFile_) + ":" +
                       std::to_string(range.line) + ":" + std::to_string(range.column) + "\t" + std::string(arm));
        if (clock) {
            graph_.addOperand(task, clock);
            graph_.setAttr(task, "eventEdge", std::vector<std::string>{"posedge"});
            graph_.setAttr(task, "firrtl.clockOperand", int64_t{2});
            bindClockReferences(clock, task, 2);
        }
        graph_.setAttr(task, "procKind", std::string(clock ? "always" : "always_comb"));
        graph_.setAttr(task, "hasTiming", bool(clock));
        graph_.setOpSrcLocView(task, location(range));
        setOpSemantic(task);
    };
    for (const auto& site : semantics_.coverageSites) {
        SemanticScope scope(currentSemantic_, generatedSemantic("coverage@" + std::to_string(site.range.line)));
        record(site.range, guard(site.guard, site.range), site.arm, {},
               site.condition ? "condition" : site.arm == "-" ? "line" : "branch");
    }
    const auto decodeFormatString = [](std::string_view literal, Range range, std::size_t& placeholders) {
        if (literal.size() < 2 || (literal.front() != '"' && literal.front() != '\'') ||
            literal.back() != literal.front())
            throw Error(range, "invalid FIRRTL string literal");
        std::string result;
        result.reserve(literal.size() - 2);
        const std::size_t end = literal.size() - 1;
        for (std::size_t i = 1; i < end; ++i) {
            const char ch = literal[i];
            if (ch == '\\') {
                if (++i >= end) throw Error(range, "truncated FIRRTL string escape");
                switch (literal[i]) {
                case 'n': result.push_back('\n'); break;
                case 'r': result.push_back('\r'); break;
                case 't': result.push_back('\t'); break;
                case 'b': result.push_back('\b'); break;
                case 'f': result.push_back('\f'); break;
                case 'v': result.push_back('\v'); break;
                case '\\': result.push_back('\\'); break;
                case '"': result.push_back('"'); break;
                case '\'': result.push_back('\''); break;
                case '{':
                    if (i + 1 >= end || literal[i + 1] != '{')
                        throw Error(range, "unsupported FIRRTL string escape");
                    result.append("{{");
                    ++i;
                    break;
                default:
                    throw Error(range, "unsupported FIRRTL string escape");
                }
                continue;
            }
            if (ch == '{' && i + 1 < end && literal[i + 1] == '{') {
                const auto close = literal.find("}}", i + 2);
                if (close == std::string_view::npos || close >= end)
                    throw Error(range, "FIRRTL special format substitution is not supported yet");
                const auto token = literal.substr(i + 2, close - (i + 2));
                if (token == "HierarchicalModuleName") {
                    result.append("%m");
                    i = close + 1;
                    continue;
                }
                throw Error(range, "FIRRTL special format substitution is not supported yet");
            }
            if (ch == '%') {
                if (++i >= end) throw Error(range, "truncated FIRRTL format placeholder");
                if (literal[i] == '%') {
                    result.append("%%");
                    continue;
                }
                const std::size_t digitsStart = i;
                while (i < end && literal[i] >= '0' && literal[i] <= '9') ++i;
                if (i >= end) throw Error(range, "truncated FIRRTL format placeholder");
                const char spec = literal[i];
                if (spec == 'c') {
                    if (i != digitsStart) throw Error(range, "unsupported FIRRTL format placeholder");
                    result.append("%c");
                    ++placeholders;
                    continue;
                }
                if (spec != 'b' && spec != 'd' && spec != 'x')
                    throw Error(range, "unsupported FIRRTL format placeholder");
                result.push_back('%');
                result.append(literal.substr(digitsStart, i - digitsStart));
                result.push_back(spec == 'x' ? 'h' : spec);
                ++placeholders;
                continue;
            }
            result.push_back(ch);
        }
        return result;
    };
    const auto coverage = moduleCoverage(semantics_.body.interface.name);
    if (coverage.find("toggle") != std::string_view::npos) {
        std::set<std::string> children;
        for (const auto& child : semantics_.instances) children.insert(child.name);
        for (const auto& [key, driver] : drivers_) {
            if (!driver.value || children.contains(key.first) || semantics_.memories.contains(key.first) ||
                semantics_.memoryPorts.contains(key.first) || !driver.leaf.shape.empty()) continue;
            auto name = key.first;
            for (const auto& field : key.second) name += "." + field;
            SemanticScope scope(currentSemantic_, generatedSemantic("toggle@" + name));
            record(driver.range, driver.value, name, {}, "toggle");
        }
    }
    for (const auto& effect : semantics_.effects) {
        const auto& statement = semantics_.body.arena.statements[effect.statement];
        SemanticScope scope(currentSemantic_, generatedSemantic(
            "effect@" + std::to_string(statement.range.line)));
        auto operands = statement.operands;
        std::string_view rawLiteral;
        std::string text, name; std::vector<ValueId> arguments;
        const bool verification = statement.kind == StmtKind::Assert || statement.kind == StmtKind::Assume || statement.kind == StmtKind::Cover || statement.kind == StmtKind::Intrinsic;
        if (statement.kind == StmtKind::Intrinsic) {
            const auto& call = semantics_.body.arena.expressions[operands[0]]; operands = call.operands;
            for (const auto& parameter : call.parameters) if (parameter.name == "format") rawLiteral = parameter.value;
            for (std::size_t i = 3; i < operands.size(); ++i) arguments.push_back(expression(operands[i]));
        } else if (statement.kind != StmtKind::Stop) {
            const auto format = verification ? 3u : 2u;
            rawLiteral = semantics_.body.arena.expressions[operands[format]].literal;
            for (std::size_t i = format + 1; i < operands.size(); ++i) arguments.push_back(expression(operands[i]));
        }
        const auto clock = expression(operands[0]);
        auto enable = expression(operands[verification ? 2 : 1]);
        enable = op(::wolvrix::lib::dialect::grh::op::bitAnd, bit, {enable, guard(effect.guard, statement.range)}, statement.range);
        if (coverage.find("line") != std::string_view::npos)
            record(statement.range, enable, "-", clock, "line");
        if (verification) {
            auto predicate = expression(operands[1]);
            if (statement.kind != StmtKind::Cover) predicate = op(::wolvrix::lib::dialect::grh::op::bitNot, bit, {predicate}, statement.range);
            enable = op(::wolvrix::lib::dialect::grh::op::bitAnd, bit, {enable, predicate}, statement.range);
        }
        if (statement.kind == StmtKind::Stop) {
            name = "finish";
            const auto& code = semantics_.body.arena.expressions[operands[2]];
            arguments.push_back(number(integer64({TokenKind::Number, code.literal, code.range}), 32, code.range));
        } else {
            // FIRRTL %x is the same base as the existing SV formatter's %h, and
            // {{HierarchicalModuleName}} maps to %m so hierarchy flattening
            // resolves it per instance without splitting shared format strings.
            // Cover carries a literal comment, not a printf format string.
            if (statement.kind == StmtKind::Cover) {
                const std::string decoded = decodeString(rawLiteral);
                text.reserve(decoded.size());
                for (const char c : decoded) { text += c; if (c == '%') text += '%'; }
            } else {
                std::size_t placeholders = 0;
                text = decodeFormatString(rawLiteral, statement.range, placeholders);
                if (placeholders != arguments.size())
                    throw Error(statement.range, "FIRRTL format argument count mismatch");
            }
            const auto constant = graph_.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::constant);
            const auto value = graph_.createTemporaryValue({core::ValueType::String, 0, false});
            graph_.addResult(constant, value); graph_.setAttr(constant, "constValue", text); graph_.setOpSrcLocView(constant, location(statement.range));
            setOpSemantic(constant);
            arguments.insert(arguments.begin(), value);
            name = verification && statement.kind != StmtKind::Cover ? "fatal" : "write";
            if (name == "fatal") {
                arguments.insert(arguments.begin(), number(1, 32, statement.range));
            }
        }
        const auto task = graph_.createOperation(::wolvrix::lib::dialect::grh::op::systemTask);
        graph_.addOperand(task, enable); for (const auto value : arguments) graph_.addOperand(task, value); graph_.addOperand(task, clock);
        graph_.setAttr(task, "firrtl.clockOperand", static_cast<int64_t>(graph_.opOperands(task).size() - 1));
        graph_.setAttr(task, "name", name); graph_.setAttr(task, "eventEdge", std::vector<std::string>{"posedge"});
        graph_.setAttr(task, "procKind", std::string("always")); graph_.setAttr(task, "hasTiming", true);
        const auto effectKind = statement.kind == StmtKind::Cover ? "cover-hit" :
            statement.kind == StmtKind::Assume ? "assume" :
            verification ? "assert" : statement.kind == StmtKind::Stop ? "stop" : "printf";
        graph_.setAttr(task, "firrtl.effectKind", std::string(effectKind));
        if (statement.kind == StmtKind::Assert || statement.kind == StmtKind::Assume ||
            statement.kind == StmtKind::Cover || statement.kind == StmtKind::Intrinsic) {
            const auto statementKind = statement.kind == StmtKind::Assert ? "assert" :
                statement.kind == StmtKind::Assume ? "assume" :
                statement.kind == StmtKind::Cover ? "cover" : "intrinsic";
            graph_.setAttr(task, "firrtl.statementKind", std::string(statementKind));
        }
        graph_.setAttr(task, "firrtl.effectLabel", std::string(statement.name)); graph_.setOpSrcLocView(task, location(statement.range));
        // Keep the originating FIRRTL statement line as a stable cross-tool
        // identity. GSIM uses this same parser line for ASSERT_/PRINTF_/STOP_
        // special-node names and its serialized lineno field.
        graph_.setAttr(task, "firrtl.line", static_cast<int64_t>(statement.range.line));
        setOpSemantic(task);
        const auto taskOperands = graph_.opOperands(task);
        if (!taskOperands.empty()) {
            const auto clockOperand = static_cast<uint32_t>(taskOperands.size() - 1);
            bindClockReferences(clock, task, clockOperand);
        }
    }
}
void Lowerer::checkCycles() const {
    // All edges are local to this graph. Allow gaps in its live value IDs.
    const auto values = graph_.values();
    if (values.empty()) return;
    const auto last = std::ranges::max(values, {}, &ValueId::index).index;
    std::vector<uint8_t> colors(static_cast<std::size_t>(last) + 1);
    // Iterative DFS avoids host-stack growth on long chains of named nodes.
    struct Frame { ValueId value; std::size_t next = 0; };
    std::vector<Frame> stack;
    for (const auto value : values) {
        if (colors[value.index] == 2) continue;
        stack.push_back({value});
        colors[value.index] = 1;
        while (!stack.empty()) {
            auto& frame = stack.back(); const auto definition = graph_.valueDef(frame.value);
            if (!definition || graph_.opKind(definition) == ::wolvrix::lib::dialect::grh::op::instance || frame.next == graph_.opOperands(definition).size()) {
                colors[frame.value.index] = 2; stack.pop_back(); continue;
            }
            const auto dependency = graph_.opOperands(definition)[frame.next++];
            auto& color = colors.at(dependency.index);
            if (color == 1) {
                const auto begin = std::find_if(stack.begin(), stack.end(), [&](const auto& entry) { return entry.value == dependency; });
                const bool arrayCycle = std::any_of(begin, stack.end(), [&](const auto& entry) {
                    return !graph_.valueShape(entry.value).empty();
                });
                if (arrayCycle) {
                    // Partial connects preserve arrays. A dependency on another
                    // element can look cyclic at whole-value granularity. The
                    // linked frontend must resolve it with range analysis.
                    graph_.setMetadata("firrtl.pendingCombLoopCheck", true);
                    continue;
                }
                const auto loc = graph_.valueSrcLoc(dependency);
                Range range;
                if (loc) {
                    range.line = loc->line; range.column = loc->column;
                    for (const auto& [key, driver] : drivers_)
                        if (driver.value == dependency) { range = driver.range; break; }
                }
                throw Error(range, "combinational cycle in FIRRTL connections");
            }
            if (color != 2) { color = 1; stack.push_back({dependency}); }
        }
    }
}
void Lowerer::instances() {
    for (const auto& instance : semantics_.instances) {
        const auto operation = graph_.createOperation(::wolvrix::lib::dialect::grh::op::instance);
        graph_.setAttr(operation, "moduleName", instance.target);
        graph_.setAttr(operation, "instanceName", instance.name);
        // External-module/instance boundaries retain the FIRRTL statement
        // line so they can be matched to GSIM's boundary node lineno.
        graph_.setAttr(operation, "firrtl.line", static_cast<int64_t>(instance.range.line));
        graph_.setOpSrcLocView(operation, location(instance.range));
        std::vector<std::string> inputs, outputs;
        std::vector<std::string> semanticPorts;
        std::vector<int64_t> semanticPortNodes;
        std::vector<core::SemanticId> members;
        const auto& declaration = semantics_.declaration(instance.name);
        for (const auto& leaf : semantics_.leavesCached(declaration.type, declaration.flow)) {
            const auto& driver = findDriver(instance.name, leaf.fields);
            if (driver.semantic) members.push_back(driver.semantic);
            std::string port = leaf.fields.front();
            for (std::size_t i = 1; i < leaf.fields.size(); ++i) port += "__DOT__" + leaf.fields[i];
            if (driver.semantic) {
                semanticPorts.push_back(port);
                semanticPortNodes.push_back(driver.semantic);
            }
            if (!driver.value) continue;
            if (leaf.flow == 2) { inputs.push_back(port); graph_.addOperand(operation, driver.value); }
            else { outputs.push_back(port); graph_.addResult(operation, driver.value); }
        }
        graph_.setAttr(operation, "inputPortName", std::move(inputs));
        graph_.setAttr(operation, "outputPortName", std::move(outputs));
        graph_.setAttr(operation, "inoutPortName", std::vector<std::string>{});
        if (graph_.semanticTree()) {
            if (members.empty()) members.push_back(generatedSemantic(
                semanticPath(graph_.semanticTree()->root(), instance.name), "$instance"));
            graph_.setOpSemanticIds(operation, members);
            graph_.setAttr(operation, "semanticPortNames", std::move(semanticPorts));
            graph_.setAttr(operation, "semanticPortNodes", std::move(semanticPortNodes));
        }
    }
}
ModuleSignature Lowerer::run(const AnnotationIndex* annotations) {
    const auto& module = semantics_.body.interface;
    ModuleSignature signature; signature.language = SourceLanguage::Firrtl;
    signature.name = module.name; signature.sourceUnit = semantics_.source.unit();
    signature.location = semantics_.source.position(module.range);
    graph_.setMetadata("firrtl.version", std::string(semantics_.source.version()));
    graph_.setMetadata("firrtl.sourceUnit", std::string(semantics_.source.unit()));
    if (options_.nodeAnnotations)
        graph_.setMetadata("firrtl.nodeAnnotations", true);
    graph_.setMetadata("firrtl.invalidPolicy", std::string(
        options_.invalidPolicy == FirrtlInvalidPolicy::FirtoolSv ? "firtool-sv" :
        options_.invalidPolicy == FirrtlInvalidPolicy::Firtool ? "firtool" :
        options_.invalidPolicy == FirrtlInvalidPolicy::Unknown ? "unknown" : "zero"));
    graph_.setMetadata("firrtl.initPolicy", std::string(
        options_.initPolicy == FirrtlInitPolicy::Random ? "random" :
        options_.initPolicy == FirrtlInitPolicy::Unknown ? "unknown" : "zero"));
    graph_.setMetadata("firrtl.enabledLayers", options_.enabledLayers);
    core::SemanticTree* semanticTree = nullptr;
    if (options_.nodeAnnotations)
        semanticTree = &graph_.getOrCreateSemanticTree(std::string(semantics_.source.unit()),
            std::string(semantics_.source.circuit()), std::string(module.name));
    slang::flat_hash_set<std::string> names; std::vector<std::string> elided;
    names.reserve(semantics_.declarationOrder.size());
    const bool traceNets = core::generationOption("nets") != nullptr;
    std::vector<bool> live;
    const bool prune = annotations && !semanticTree && !traceNets && !core::generationOption("waveform") &&
        !core::generationOption("coverage") && core::generationFlag("ingest-prune-nodes");
    const auto& statements = semantics_.body.arena.statements;
    const bool hasInactive = semantics_.activeStatements.size() < statements.size();
    if (annotations && (prune || hasInactive)) {
        std::vector<std::string_view> roots;
        slang::flat_hash_set<std::string_view> targets;
        for (const auto index : moduleAnnotations(semantics_.source, semantics_.body.interface.name, *annotations)) {
            const auto& record = annotations->records[index];
            if (record.kind != "firrtl.transforms.DontTouchAnnotation") continue;
            const auto separator = record.target.find('>');
            if (separator == std::string::npos) continue;
            const auto target = std::string_view(record.target).substr(separator + 1);
            if (prune) roots.push_back(target.substr(0, target.find_first_of(".[")));
            if (hasInactive) targets.insert(target);
        }
        // Chisel keeps DontTouch annotations on nodes inside disabled blocks.
        // Resolve only actual declarations, never arbitrary missing targets.
        if (!targets.empty()) {
            for (StmtId id = 0; id < statements.size(); ++id) {
                const auto& stmt = statements[id];
                if (stmt.kind == StmtKind::Node && targets.contains(stmt.name) && !semantics_.activeStatements.contains(id))
                    elided.emplace_back(stmt.name);
            }
        }
        if (prune) {
            privateModel_ = true;
            if (const auto modIdx = semantics_.source.findModule(module.name)) {
                if (const auto* fullReset = findFullReset(semantics_.source, *modIdx); fullReset && fullReset->kind != FullResetKind::None)
                    roots.push_back(fullReset->signal);
            }
            live = semantics_.reachableExpressions(roots);
        }
    }
    const auto unused = [&](const Declaration& declaration) {
        return !live.empty() && declaration.definition && !live[*declaration.definition];
    };
    rootDrivers_.reserve(semantics_.declarationOrder.size());
    for (const auto& name : semantics_.declarationOrder) {
        const auto& declaration = semantics_.declaration(name);
        if (unused(declaration) && (declaration.type->kind == TypeKind::UInt || declaration.type->kind == TypeKind::SInt)
            && semantics_.width(declaration.type) > 0) {
            if (!names.insert(name).second) throw Error(declaration.range, "flattened FIRRTL name collision '" + name + "'");
            continue;
        }
        for (const auto& leaf : semantics_.leavesCached(declaration.type, declaration.flow)) {
            auto symbol = name; for (const auto& field : leaf.fields) symbol += "__DOT__" + field;
            if (!names.insert(symbol).second) throw Error(declaration.range, "flattened FIRRTL name collision '" + symbol + "'");
            const auto type = logical(leaf); ValueId value;
            if (type.width && unused(declaration)) continue;
            core::SemanticId semantic = 0;
            if (semanticTree)
                semantic = semanticLeaf(name, leaf.fields);
            if (type.width) {
                value = declaration.state ? graph_.createTemporaryValue(type) : graph_.createValue(graph_.internSymbol(symbol), type);
                if (traceNets && !declaration.state && !declaration.port)
                    graph_.addDeclaredSymbol(graph_.valueSymbol(value));
                graph_.setValueSrcLocView(value, location(declaration.range));
                if (semantic) graph_.setValueSemanticIds(value, std::span<const core::SemanticId>(&semantic, 1));
                if (declaration.port) {
                    if (leaf.flow == 1) graph_.bindInputPort(symbol, value);
                    else graph_.bindOutputPort(symbol, value);
                }
            } else elided.push_back(symbol);
            Driver driver{leaf, value, {}, declaration.range, {{0, 0}, {type.width, 0}}};
            driver.semantic = semantic;
            if (declaration.state && value) {
                driver.regSymbol = symbol;
                const auto state = graph_.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph_.internSymbol(symbol));
                dialect::grh::setStateLogicalType(graph_, state, type);
                if (type.shape.empty() && type.width <= 64 && leaf.fields.empty()) {
                    auto it = semantics_.fsmCodes.find(name);
                    if (it != semantics_.fsmCodes.end() && it->second.size() >= 2 &&
                        (type.width == 64 || (*it->second.rbegin() >> type.width) == 0)) {
                        std::string codes;
                        for (auto code : it->second) {
                            if (!codes.empty()) codes += ',';
                            codes += std::to_string(code);
                        }
                        graph_.setAttr(state, "grhsimFsmStates", codes);
                    }
                }
                initializeState(state, type, declaration.range);
                if (options_.invalidPolicy == FirrtlInvalidPolicy::FirtoolSv &&
                    options_.initPolicy == FirrtlInitPolicy::Random &&
                    !declaration.state->reset && !declaration.state->asyncFullReset && type.shape.empty())
                    graph_.setAttr(state, "firrtl.foldUnwritten", std::string(module.name) + "/" + symbol);
                const auto read = graph_.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::registerReadPort);
                graph_.addResult(read, value); graph_.setAttr(read, "regSymbol", symbol); graph_.setOpSrcLocView(read, location(declaration.range));
                if (semantic) {
                    graph_.setOpSemanticIds(state, std::span<const core::SemanticId>(&semantic, 1));
                    graph_.setOpSemanticIds(read, std::span<const core::SemanticId>(&semantic, 1));
                }
            }
            const auto entry = drivers_.emplace(LeafKey{name, leaf.fields}, std::move(driver)).first;
            if (leaf.fields.empty()) rootDrivers_.emplace(entry->first.first, &entry->second);
            if (declaration.port) {
                PortLeafSignature port; port.name = symbol; port.fieldPath = {name};
                port.fieldPath.insert(port.fieldPath.end(), leaf.fields.begin(), leaf.fields.end());
                port.direction = leaf.flow == 1 ? LeafDirection::Input : LeafDirection::Output;
                port.elementWidth = static_cast<int32_t>(semantics_.width(leaf.type)); port.shape = leaf.shape;
                port.shapeFieldDepths = leaf.shapeFieldDepths;
                port.isSigned = type.isSigned; port.isConst = leaf.type->constant; port.requiresTypeResolution = !type.width;
                const auto kind = semantics_.resolvedKind(leaf.type);
                port.sourceType = kind == TypeKind::SInt ? "SInt" : kind == TypeKind::Clock ? "Clock" : kind == TypeKind::AsyncReset ? "AsyncReset" : "UInt";
                if (leaf.probe != TypeKind::Unknown) {
                    port.sourceType = std::string(leaf.probe == TypeKind::Probe ? "Probe<" : "RWProbe<") + port.sourceType + ">";
                    port.requiresTypeResolution = true;
                }
                signature.ports.push_back(std::move(port));
            }
        }
    }
    if (semanticTree) {
        std::vector<std::string> names;
        std::vector<int64_t> nodes;
        names.reserve(signature.ports.size());
        nodes.reserve(signature.ports.size());
        for (const auto& port : signature.ports) {
            names.push_back(port.name);
            const auto fields = std::span<const std::string>(port.fieldPath).subspan(1);
            nodes.push_back(findDriver(port.fieldPath.front(), fields).semantic);
        }
        graph_.setMetadata("firrtl.semanticPortNames", std::move(names));
        graph_.setMetadata("firrtl.semanticPortNodes", std::move(nodes));
    }
    if (!elided.empty()) graph_.setMetadata("firrtl.elidedLeaves", std::move(elided));
    // Reserve every source path before deriving helpers. Generated endpoints
    // share the ordinary local name space and resolve collisions explicitly.
    if (semanticTree) {
        for (auto& [key, driver] : drivers_) {
            if (!semantics_.declaration(key.first).state) continue;
            driver.nextSemantic = generatedSemantic(semanticTree->node(driver.semantic).parent,
                std::string(semanticTree->name(driver.semantic)) + "$NEXT");
        }
    }
    for (const auto& name : semantics_.declarationOrder) {
        const auto& declaration = semantics_.declaration(name);
        if (!declaration.definition || unused(declaration)) continue;
        for (const auto& leaf : semantics_.leavesCached(declaration.type)) {
            auto& driver = findDriver(name, leaf.fields);
            if (!driver.value) continue;
            currentSemantic_ = driver.semantic;
            core::SemanticId directSource = 0;
            lastTemporary_ = {};
            const auto rhs = expression(*declaration.definition, leaf.fields, &directSource);
            const auto producer = privateModel_ && rhs && rhs == lastTemporary_ ? graph_.valueDef(rhs) : core::OperationId{};
            if (producer && !graph_.valueSymbol(rhs).valid() && graph_.valueUsers(rhs).empty() &&
                graph_.opKind(producer) != dialect::grh::op::constant && graph_.opResults(producer).size() == 1 &&
                graph_.sameValueType(rhs, driver.value)) {
                graph_.replaceResult(producer, 0, driver.value);
                if (!graph_.eraseValue(rhs)) throw std::logic_error("cannot remove FIRRTL node temporary");
            } else {
                drive(driver.value, rhs, declaration.range, true, directSource);
            }
            currentSemantic_ = 0;
        }
    }
    instances();
    // FIRTool removes reset on leaves whose entire initializer is invalid.
    // The ordinary coverage check below still requires every lane to be
    // driven. Any potentially valid connect disqualifies the whole leaf.
    if (firtoolRules()) {
        slang::flat_hash_map<const Driver*, bool> invalidOnly;
        for (const auto& connection : semantics_.connections) {
            if (!connection.guard) continue;
            AccessPath path;
            if (!access(connection.sink.expression, path)) continue;
            path.fields.append(connection.sink.fields);
            auto& source = findDriver(path.name, path.fields.span());
            invalidOnly.try_emplace(&source, true).first->second &= connection.invalid;
        }
        for (const auto& name : semantics_.declarationOrder) {
            const auto& declaration = semantics_.declaration(name);
            if (!declaration.state || !declaration.state->reset || !declaration.state->initial) continue;
            for (const auto& leaf : semantics_.leavesCached(declaration.type)) {
                AccessPath path;
                if (!access(*declaration.state->initial, path) || !path.indices.empty()) continue;
                path.fields.append(leaf.fields);
                const auto& source = findDriver(path.name, path.fields.span());
                const auto it = invalidOnly.find(&source);
                if (it != invalidOnly.end() && it->second && tracksInvalidation(source, path))
                    findDriver(name, leaf.fields).omitInvalidReset = true;
            }
        }
    }
    // Start tracking defined paths before any connect to a destination with
    // a conditional invalidate. Coverage checks still count every statement.
    for (const auto& connection : semantics_.connections) {
        if (!connection.invalid || !connection.guard || connection.guard == 1) continue;
        AccessPath path;
        if (!access(connection.sink.expression, path))
            throw Error(connection.range, "connect requires a component destination");
        path.fields.append(connection.sink.fields);
        auto& driver = findDriver(path.name, path.fields.span());
        if (!tracksInvalidation(driver, path)) continue;
        if (driver.leaf.shape.empty()) {
            driver.definedGuard = 0;
            continue;
        }
        bool staticInBounds = true;
        for (std::size_t i = 0; i < path.indices.size(); ++i) {
            const auto index = semantics_.staticIndex(path.indices[i]);
            if (!index || *index >= driver.leaf.shape[i]) {
                staticInBounds = false;
                break;
            }
        }
        driver.trackPieceDefinedGuards |= staticInBounds;
    }
    for (const auto& connection : semantics_.connections) connect(connection);
    for (auto& [key, driver] : drivers_) {
        if (!driver.pendingPieces) continue;
        SemanticScope scope(currentSemantic_, driver.regSymbol.empty() ? driver.semantic : driver.nextSemantic);
        materializePieces(driver);
    }
    finishUpdates();
    // Reset is a final whole-state writer barrier, independent of declaration
    // placement and ordinary connect priority. Every operand still reads old state.
    for (const auto& name : semantics_.declarationOrder) {
        const auto& declaration = semantics_.declaration(name);
        if (!declaration.state) continue;
        const auto& state = *declaration.state;
        if (!state.reset && !state.asyncFullReset) continue;
        for (const auto& leaf : semantics_.leavesCached(declaration.type)) {
            const auto& driver = findDriver(name, leaf.fields);
            if (!driver.value) continue;
            const auto asyncReset = effectiveAsyncReset(driver, state);
            const bool hasOrigReset = state.reset && !driver.omitInvalidReset;
            const bool foldedSyncUnderAsync = hasOrigReset && asyncReset && *asyncReset != *state.reset;
            if (foldedSyncUnderAsync) {
                SemanticScope scope(currentSemantic_, driver.nextSemantic);
                const LogicalType bit{core::ValueType::Logic, 1, false};
                const auto notAsync = op(::wolvrix::lib::dialect::grh::op::bitNot, bit, {expression(*asyncReset)}, declaration.range);
                if (currentSemantic_) graph_.setAttr(graph_.valueDef(notAsync), "firrtl.resetInhibit", true);
                const auto syncEnable = op(::wolvrix::lib::dialect::grh::op::bitAnd, bit, {expression(*state.reset), notAsync}, declaration.range);
                const auto syncData = adapt(expression(*state.initial, leaf.fields), logical(leaf), declaration.range);
                stateWrite(driver, state, syncEnable, {}, syncData, declaration.range, false);
            }
            if (foldedSyncUnderAsync || (asyncReset && !hasOrigReset)) {
                SemanticScope scope(currentSemantic_, driver.semantic);
                const auto data = constant(logical(leaf), "0", declaration.range);
                stateWrite(driver, state, expression(*asyncReset), {}, data, declaration.range, true);
            } else if (hasOrigReset) {
                SemanticScope scope(currentSemantic_, driver.semantic);
                const auto data = state.fullResetZero
                    ? constant(logical(leaf), "0", declaration.range)
                    : adapt(expression(*state.initial, leaf.fields), logical(leaf), declaration.range);
                stateWrite(driver, state, expression(*state.reset), {}, data, declaration.range, true);
            }
        }
    }
    memories();
    effects();
    for (auto& [key, driver] : drivers_) {
        if (!driver.value || !driver.regSymbol.empty() || !(driver.leaf.flow & 2)) continue;
        if (memorySource(key) || semantics_.memoryPorts.contains(key.first)) continue;
        const auto required = semantics_.declaration(key.first).guard;
        for (auto at = driver.coverage.begin(); std::next(at) != driver.coverage.end(); ++at)
            if (semantics_.guards.conjunction(required, semantics_.guards.negate(at->second)))
                throw Error(driver.range, "FIRRTL component '" + key.first + "' is not fully initialized on every path");
        SemanticScope scope(currentSemantic_, driver.semantic);
        drive(driver.value, driver.current ? driver.current : invalid(graph_.valueLogicalType(driver.value), driver.range),
              driver.range, false, driver.directSource);
    }
    finishGuardSemantics();
    if (semanticTree) {
        for (const auto& [key, driver] : drivers_) {
            if (!driver.nextSemantic || !driver.value) continue;
            const auto members = graph_.semanticNodeOperations(driver.nextSemantic);
            if (std::any_of(members.begin(), members.end(), [&](const auto operation) {
                return dialect::grh::isRegisterWritePortKind(graph_.opKind(operation));
            })) continue;
            // No writer is the real GRH hold operation. Keep the next leaf as
            // an alias of the current value without materializing circuitry.
            const auto current = graph_.valueSemanticIds(driver.value);
            std::vector<core::SemanticId> anchors(current.begin(), current.end());
            anchors.push_back(driver.nextSemantic);
            graph_.setValueSemanticIds(driver.value, anchors);
            graph_.addSemanticBoundaryUse({driver.semantic, driver.nextSemantic, driver.value, {},
                std::numeric_limits<uint32_t>::max(), "data"});
            graph_.addSemanticBoundaryUse({driver.nextSemantic, driver.semantic, {}, {},
                std::numeric_limits<uint32_t>::max(), "state_update"});
        }
        // Publication requires complete producer membership. This reads the
        // Graph-maintained reverse index; it never reconstructs or assigns it.
        for (const auto operation : graph_.operations()) {
            const auto owners = graph_.opSemanticIds(operation);
            if (!owners.empty() && std::all_of(owners.begin(), owners.end(), [&](const auto owner) {
                return semanticTree->contains(owner);
            })) continue;
            auto range = module.range;
            if (const auto source = graph_.opSrcLoc(operation)) {
                range.line = source->line;
                range.column = source->column;
            }
            const auto op = graph_.getOperation(operation);
            throw Error(range, "FIRRTL operation '" + std::string(op.symbolText()) + "' (" +
                std::string(core::toString(op.kind())) + ", id=" + std::to_string(operation.index) +
                ") has " + (owners.empty() ? "no SemanticTree Node membership" : "an invalid SemanticTree Node membership"));
        }
    }
    checkCycles();
    if (!semanticReadAddressNodes_.empty())
        graph_.setMetadata("firrtl.semanticReadAddressNodes", std::move(semanticReadAddressNodes_));
    if (!graph_.metadata("firrtl.pendingCombLoopCheck")) graph_.markLocalCyclesChecked();
    return signature;
}
} // namespace

ModuleSignature lowerModule(const Source& source, const ModuleBody& body,
                            core::Design& design, const FirrtlOptions& options,
                            const std::map<std::string, ModuleSignature>* interfaces) {
    if (body.interface.kind != ModuleKind::Module)
        throw Error(body.interface.range, "FIRRTL external/class lowering is not supported yet (F06/F07)");
    Semantics semantics(source, body, options, interfaces); semantics.analyze();
    auto& graph = design.createGraph(std::string(body.interface.name));
    return Lowerer(semantics, graph, options).run();
}

ModuleSignature lowerModule(const Source& source, const ModuleBody& body,
                            core::Graph& graph, const FirrtlOptions& options,
                            const std::map<std::string, ModuleSignature>* interfaces) {
    if (body.interface.kind != ModuleKind::Module)
        throw Error(body.interface.range, "FIRRTL external/class lowering is not supported yet (F06/F07)");
    Semantics semantics(source, body, options, interfaces); semantics.analyze();
    return Lowerer(semantics, graph, options).run();
}

ModuleSignature lowerModule(Semantics& semantics, core::Graph& graph,
                            const FirrtlOptions& options, const AnnotationIndex& annotations) {
    if (!semantics.analyzed()) throw std::logic_error("FIRRTL lowering requires analyzed semantics");
    return Lowerer(semantics, graph, options).run(&annotations);
}
} // namespace wolvrix::lib::ingest::firrtl::detail
