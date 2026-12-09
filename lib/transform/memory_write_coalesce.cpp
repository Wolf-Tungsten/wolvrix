#include "transform/memory_write_coalesce.hpp"

#include "core/attributes.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "input_validation.hpp"
#include "slang/numeric/SVInt.h"
#include "transform/repcut_pgo_identity.hpp"

#include <algorithm>
#include <cctype>
#include <compare>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform {
    namespace {
        using namespace wolvrix::lib::core;
        namespace grh = wolvrix::lib::dialect::grh;
        namespace ops = grh::op;
        constexpr std::size_t kMaxDepth = 256;
        constexpr std::string_view kPassId = "memory-write-coalesce";

        template <typename T> std::optional<T> attr(const Operation &op, std::string_view key)
        {
            const auto value = op.attr(key);
            if (value) {
                if (const auto *typed = std::get_if<T>(&*value)) {
                    return *typed;
                }
            }
            return std::nullopt;
        }

        bool onlyAttrs(const Operation &op, std::initializer_list<std::string_view> allowed)
        {
            for (const auto &item : op.attrs()) {
                if (item.key != core::detail::kOriginModulesKey &&
                    item.key != repcut_pgo::kOperationIdentityAttr &&
                    item.key != repcut_pgo::kValueIdentityAttr &&
                    std::find(allowed.begin(), allowed.end(), item.key) == allowed.end()) {
                    return false;
                }
            }
            return true;
        }

        struct Bit {
            ValueId value;
            int32_t index = 0;
            char constant = 0;
        };

        struct BitKey {
            ValueId value;
            int32_t index;
            bool operator==(const BitKey &) const = default;
        };

        struct BitKeyHash {
            std::size_t operator()(const BitKey &key) const
            {
                return ValueIdHash{}(key.value) ^ (static_cast<std::size_t>(key.index) * 0x9e3779b9U);
            }
        };

        // State reads are stable leaves of a sequential RHS. Everything else
        // must be an explicitly recognized combinational operation. In
        // particular, a DPI/instance/system-function result is never a leaf.
        class Analyzer {
          public:
            explicit Analyzer(const Graph &graph) : graph_(graph) {}

            bool pure(ValueId value, std::size_t depth = 0)
            {
                if (!value.valid() || depth > kMaxDepth || graph_.valueType(value) != ValueType::Logic ||
                    graph_.valueWidth(value) <= 0) {
                    return false;
                }
                if (const auto found = pure_.find(value); found != pure_.end()) {
                    return found->second;
                }
                if (!visiting_.insert(value).second) {
                    return false;
                }
                const auto def = graph_.valueDef(value);
                bool accepted = false;
                if (!def.valid()) {
                    accepted = graph_.valueIsInput(value) && !graph_.valueIsInout(value);
                } else {
                    const auto op = graph_.getOperation(def);
                    accepted = pureKind(op);
                    if (accepted && op.kind() != ops::registerReadPort && op.kind() != ops::latchReadPort) {
                        for (const auto operand : op.operands()) {
                            if (!pure(operand, depth + 1)) {
                                accepted = false;
                                break;
                            }
                        }
                    }
                }
                visiting_.erase(value);
                pure_.emplace(value, accepted);
                return accepted;
            }

            const std::vector<char> *constant(ValueId value)
            {
                if (const auto found = constants_.find(value); found != constants_.end()) {
                    return found->second ? &*found->second : nullptr;
                }
                std::optional<std::vector<char>> result;
                const auto def = graph_.valueDef(value);
                if (def.valid() && graph_.opKind(def) == ops::constant &&
                    graph_.valueType(value) == ValueType::Logic) {
                    const auto op = graph_.getOperation(def);
                    const auto literal = attr<std::string>(op, "constValue");
                    const int32_t width = graph_.valueWidth(value);
                    if (literal && width > 0 && onlyAttrs(op, {"constValue"})) {
                        std::string compact;
                        for (char ch : *literal) {
                            if (ch != '_' && !std::isspace(static_cast<unsigned char>(ch))) {
                                compact.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
                            }
                        }
                        if (compact.size() == 2 && compact.front() == '\'' &&
                            std::string_view("01xz").find(compact.back()) != std::string_view::npos) {
                            result = std::vector<char>(width, compact.back());
                        } else {
                            try {
                                auto parsed = slang::SVInt::fromString(compact);
                                // Avoid inventing a context-sizing interpretation for
                                // malformed / differently sized GRH constants.
                                if (parsed.getBitWidth() == static_cast<slang::bitwidth_t>(width)) {
                                    std::vector<char> bits;
                                    bits.reserve(width);
                                    for (int32_t bit = 0; bit < width; ++bit) {
                                        bits.push_back(parsed[bit].toChar());
                                    }
                                    result = std::move(bits);
                                }
                            } catch (const std::exception &) {
                            }
                        }
                    }
                }
                if (result && graph_.valueDomain(value) == LogicDomain::TwoState) {
                    for (auto &bit : *result) {
                        if (bit != '0' && bit != '1') {
                            bit = '0';
                        }
                    }
                }
                const auto &cached = constants_.emplace(value, std::move(result)).first->second;
                return cached ? &*cached : nullptr;
            }

            ValueId assignmentRoot(ValueId value)
            {
                for (std::size_t depth = 0; depth < kMaxDepth; ++depth) {
                    const auto def = graph_.valueDef(value);
                    if (!def.valid()) {
                        break;
                    }
                    const auto op = graph_.getOperation(def);
                    if (op.kind() != ops::assign || op.operands().size() != 1 || !onlyAttrs(op, {}) ||
                        graph_.valueWidth(op.operands()[0]) != graph_.valueWidth(value) ||
                        graph_.valueSigned(op.operands()[0]) != graph_.valueSigned(value) ||
                        graph_.valueDomain(op.operands()[0]) != graph_.valueDomain(value)) {
                        break;
                    }
                    value = op.operands()[0];
                }
                return value;
            }

            // Trace only routing operations, preserving each original four-state
            // bit. Arithmetic/boolean leaves are kept intact for the data path.
            Bit project(ValueId value, int32_t bit, std::size_t depth = 0)
            {
                const BitKey key{value, bit};
                if (const auto found = projection_.find(key); found != projection_.end()) {
                    return found->second;
                }
                Bit result{value, bit, 0};
                if (depth >= kMaxDepth || bit < 0 || bit >= graph_.valueWidth(value)) {
                    return result;
                }
                if (const auto bits = constant(value)) {
                    result = Bit{{}, 0, (*bits)[bit]};
                } else if (const auto def = graph_.valueDef(value); def.valid()) {
                    const auto op = graph_.getOperation(def);
                    const auto operands = op.operands();
                    const int32_t width = graph_.valueWidth(value);
                    const auto sameDomain = [&](ValueId operand) {
                        return graph_.valueDomain(operand) == graph_.valueDomain(value);
                    };
                    if (op.kind() == ops::assign && operands.size() == 1 && onlyAttrs(op, {}) &&
                        graph_.valueWidth(operands[0]) == width && sameDomain(operands[0])) {
                        result = project(operands[0], bit, depth + 1);
                    } else if (op.kind() == ops::sliceStatic && operands.size() == 1 &&
                               onlyAttrs(op, {"sliceStart", "sliceEnd"}) && sameDomain(operands[0])) {
                        const auto low = attr<int64_t>(op, "sliceStart");
                        const auto high = attr<int64_t>(op, "sliceEnd");
                        if (low && high && *low >= 0 && *high < graph_.valueWidth(operands[0]) &&
                            *high - *low + 1 == width) {
                            result = project(operands[0], static_cast<int32_t>(*low + bit), depth + 1);
                        }
                    } else if (op.kind() == ops::replicate && operands.size() == 1 && onlyAttrs(op, {"rep"}) &&
                               sameDomain(operands[0])) {
                        const auto count = attr<int64_t>(op, "rep");
                        const auto sourceWidth = graph_.valueWidth(operands[0]);
                        if (count && *count > 0 && sourceWidth > 0 && *count == width / sourceWidth &&
                            width % sourceWidth == 0) {
                            result = project(operands[0], bit % sourceWidth, depth + 1);
                        }
                    } else if (op.kind() == ops::concat && onlyAttrs(op, {}) &&
                               std::ranges::all_of(operands, sameDomain)) {
                        int64_t total = 0;
                        for (const auto operand : operands) {
                            total += graph_.valueWidth(operand);
                        }
                        if (total == width) {
                            int32_t offset = 0;
                            for (auto it = operands.rbegin(); it != operands.rend(); ++it) {
                                const auto sourceWidth = graph_.valueWidth(*it);
                                if (bit >= offset && bit < offset + sourceWidth) {
                                    result = project(*it, bit - offset, depth + 1);
                                    break;
                                }
                                offset += sourceWidth;
                            }
                        }
                    } else if ((op.kind() == ops::shl || op.kind() == ops::lShr) && operands.size() == 2 &&
                               onlyAttrs(op, {}) && !graph_.valueSigned(value) && !graph_.valueSigned(operands[0]) &&
                               !graph_.valueSigned(operands[1]) && graph_.valueWidth(operands[0]) <= width &&
                               sameDomain(operands[0])) {
                        const auto amountBits = constant(operands[1]);
                        if (amountBits) {
                            uint64_t amount = 0;
                            bool known = true;
                            for (std::size_t i = 0; i < amountBits->size(); ++i) {
                                const char digit = (*amountBits)[i];
                                if (digit != '0' && digit != '1') {
                                    known = false;
                                    break;
                                }
                                if (digit == '1') {
                                    amount = i >= 63 ? UINT64_MAX : amount | (uint64_t{1} << i);
                                }
                            }
                            if (known) {
                                const uint64_t sourceWidth = graph_.valueWidth(operands[0]);
                                if (amount >= static_cast<uint64_t>(width)) {
                                    result = Bit{{}, 0, '0'};
                                } else if (op.kind() == ops::shl) {
                                    result = static_cast<uint64_t>(bit) < amount ||
                                                     static_cast<uint64_t>(bit) - amount >= sourceWidth
                                                 ? Bit{{}, 0, '0'}
                                                 : project(operands[0], static_cast<int32_t>(bit - amount), depth + 1);
                                } else {
                                    result = static_cast<uint64_t>(bit) + amount >= sourceWidth
                                                 ? Bit{{}, 0, '0'}
                                                 : project(operands[0], static_cast<int32_t>(bit + amount), depth + 1);
                                }
                            }
                        }
                    }
                }
                projection_.emplace(key, result);
                return result;
            }

            uint32_t guard(ValueId value, int32_t bit = 0, std::size_t depth = 0)
            {
                const Bit routed = project(value, bit);
                if (routed.constant) {
                    return intern(std::string("c:") + routed.constant);
                }
                const BitKey key{routed.value, routed.index};
                if (const auto found = guards_.find(key); found != guards_.end()) {
                    return found->second;
                }
                const auto def = graph_.valueDef(routed.value);
                std::string signature = "v:" + std::to_string(routed.value.index) + ":" + std::to_string(routed.index);
                if (depth < kMaxDepth && def.valid()) {
                    const auto op = graph_.getOperation(def);
                    const auto operands = op.operands();
                    const auto kind = op.kind();
                    const bool unary = kind == ops::bitNot || kind == ops::logicNot;
                    const bool binary = kind == ops::bitAnd || kind == ops::bitOr || kind == ops::bitXor ||
                                        kind == ops::bitXnor || kind == ops::logicAnd || kind == ops::logicOr;
                    const bool scalarOperands = std::all_of(operands.begin(), operands.end(), [&](ValueId operand) {
                        return graph_.valueWidth(operand) == 1 &&
                               graph_.valueDomain(operand) == graph_.valueDomain(routed.value);
                    });
                    if (graph_.valueWidth(routed.value) == 1 && onlyAttrs(op, {}) && scalarOperands &&
                        ((unary && operands.size() == 1) || (binary && operands.size() == 2))) {
                        signature = "op:" + std::to_string(static_cast<int>(kind));
                        for (const auto operand : operands) {
                            signature += ":" + std::to_string(guard(operand, 0, depth + 1));
                        }
                    }
                }
                const uint32_t result = intern(signature);
                guards_.emplace(key, result);
                return result;
            }

          private:
            static bool pureKind(const Operation &op)
            {
                switch (op.kind()) {
                case ops::constant:
                    return onlyAttrs(op, {"constValue"});
                case ops::registerReadPort:
                    return op.operands().empty() && onlyAttrs(op, {"regSymbol"});
                case ops::latchReadPort:
                    return op.operands().empty() && onlyAttrs(op, {"latchSymbol"});
                case ops::registerReadArrayPort:
                    return onlyAttrs(op, {"regSymbol"});
                case ops::sliceStatic:
                    return onlyAttrs(op, {"sliceStart", "sliceEnd"});
                case ops::sliceDynamic:
                    return onlyAttrs(op, {"sliceWidth"});
                case ops::sliceArray:
                case ops::arrayCreate:
                    return onlyAttrs(op, {});
                case ops::replicate:
                    return onlyAttrs(op, {"rep"});
                // Ingest annotates packed-array concatenations for storage
                // backends. These keys describe layout, not side effects. Keep
                // this operation intact; only its purity is relevant here.
                case ops::concat:
                    return onlyAttrs(op,
                                     {"svPackedArray.version", "svPackedArray.elementWidth",
                                      "svPackedArray.elementCount", "svPackedArray.indexLow", "svPackedArray.indexHigh",
                                      "svPackedArray.indexDirection", "svPackedArray.laneOrder",
                                      "svPackedArray.concat.operand0Index", "svPackedArray.concat.operandStride"});
                case ops::add:
                case ops::sub:
                case ops::mul:
                case ops::div:
                case ops::mod:
                case ops::eq:
                case ops::ne:
                case ops::caseEq:
                case ops::caseNe:
                case ops::wildcardEq:
                case ops::wildcardNe:
                case ops::lt:
                case ops::le:
                case ops::gt:
                case ops::ge:
                case ops::bitAnd:
                case ops::bitOr:
                case ops::bitXor:
                case ops::bitXnor:
                case ops::bitNot:
                case ops::logicAnd:
                case ops::logicOr:
                case ops::logicNot:
                case ops::reduceAnd:
                case ops::reduceOr:
                case ops::reduceXor:
                case ops::reduceNor:
                case ops::reduceNand:
                case ops::reduceXnor:
                case ops::shl:
                case ops::lShr:
                case ops::aShr:
                case ops::mux:
                case ops::assign:
                    return onlyAttrs(op, {});
                default:
                    return false;
                }
            }

            uint32_t intern(const std::string &signature)
            {
                const auto next = static_cast<uint32_t>(interned_.size() + 1);
                return interned_.try_emplace(signature, next).first->second;
            }

            const Graph &graph_;
            std::unordered_map<ValueId, bool, ValueIdHash> pure_;
            std::unordered_set<ValueId, ValueIdHash> visiting_;
            std::unordered_map<ValueId, std::optional<std::vector<char>>, ValueIdHash> constants_;
            std::unordered_map<BitKey, Bit, BitKeyHash> projection_;
            std::unordered_map<BitKey, uint32_t, BitKeyHash> guards_;
            std::unordered_map<std::string, uint32_t> interned_;
        };

        ValueId makeValue(Graph &graph, OperationKind kind, const LogicalType &type, std::span<const ValueId> operands,
                          std::string_view note)
        {
            const auto value = graph.createTemporaryValue(type);
            const auto op = graph.createTemporaryOperation(kind);
            for (const auto operand : operands) {
                graph.addOperand(op, operand);
            }
            graph.addResult(op, value);
            const auto location = core::detail::makeTransformSrcLoc(kPassId, note);
            graph.setOpSrcLoc(op, location);
            graph.setValueSrcLoc(value, location);
            return value;
        }

        ValueId makeConstant(Graph &graph, std::span<const char> bits, const LogicalType &type)
        {
            std::string literal = std::to_string(bits.size()) + "'b";
            for (auto it = bits.rbegin(); it != bits.rend(); ++it) {
                literal.push_back(*it);
            }
            const auto value = makeValue(graph, ops::constant, type, {}, "mask-or-padding");
            graph.setAttr(graph.valueDef(value), "constValue", std::move(literal));
            return value;
        }

        ValueId materializeData(Graph &graph, const std::vector<Bit> &bits, const LogicalType &type)
        {
            std::vector<ValueId> lowToHigh;
            for (std::size_t low = 0; low < bits.size();) {
                std::size_t end = low + 1;
                if (bits[low].constant) {
                    while (end < bits.size() && bits[end].constant) {
                        ++end;
                    }
                    std::vector<char> literal;
                    for (std::size_t bit = low; bit < end; ++bit) {
                        literal.push_back(bits[bit].constant);
                    }
                    const LogicalType part{
                        ValueType::Logic, static_cast<int32_t>(literal.size()), false, type.domain, {}};
                    lowToHigh.push_back(makeConstant(graph, literal, part));
                } else {
                    while (end < bits.size() && !bits[end].constant && bits[end].value == bits[low].value &&
                           bits[end].index == bits[low].index + static_cast<int32_t>(end - low)) {
                        ++end;
                    }
                    const auto source = bits[low].value;
                    const auto width = static_cast<int32_t>(end - low);
                    if (bits[low].index == 0 && width == graph.valueWidth(source)) {
                        lowToHigh.push_back(source);
                    } else {
                        const ValueId operands[] = {source};
                        const LogicalType part{ValueType::Logic, width, false, type.domain, {}};
                        const auto sliced = makeValue(graph, ops::sliceStatic, part, operands, "selected-data");
                        const auto sliceOp = graph.valueDef(sliced);
                        graph.setAttr(sliceOp, "sliceStart", static_cast<int64_t>(bits[low].index));
                        graph.setAttr(sliceOp, "sliceEnd", static_cast<int64_t>(bits[low].index + width - 1));
                        lowToHigh.push_back(sliced);
                    }
                }
                low = end;
            }
            if (lowToHigh.size() == 1 && graph.valueLogicalType(lowToHigh.front()) == type) {
                return lowToHigh.front();
            }
            std::reverse(lowToHigh.begin(), lowToHigh.end());
            return makeValue(graph, ops::concat, type, lowToHigh, "joined-data");
        }

        struct Write {
            OperationId operation;
            ValueId data;
            const std::vector<char> *mask;
            std::size_t dataSlot;
            int64_t writerOrder;
        };

        struct WriteKey {
            uint32_t guard;
            std::vector<uint32_t> indices;
            std::vector<std::pair<uint32_t, std::string>> events;
            auto operator<=>(const WriteKey &) const = default;
        };

        std::string_view collectWrites(const Graph &graph, const LogicalType &state, Analyzer &analyzer,
                                       std::span<const OperationId> operations, std::vector<Write> &writes)
        {
            std::optional<std::size_t> prefix;
            std::optional<LogicalType> dataType;
            std::vector<uint8_t> occupied;
            std::unordered_set<int64_t> orders;
            for (const auto id : operations) {
                const auto op = graph.getOperation(id);
                if (op.kind() != ops::registerWriteArrayMaskPort) {
                    return "other_writer";
                }
                if (!onlyAttrs(op, {"regSymbol", "eventEdge", "writerOrder"})) {
                    return "attributes";
                }
                const auto order = attr<int64_t>(op, "writerOrder");
                if (!order || *order < 0 || !orders.insert(*order).second) {
                    return "writer_order";
                }
                const auto edges = attr<std::vector<std::string>>(op, "eventEdge");
                const auto eventStart = grh::firstEventOperandIndex(op);
                const auto indexCount = grh::arrayPortIndexCount(op);
                const auto operands = op.operands();
                if (!indexCount || *indexCount > state.shape.size() || !edges || edges->empty() || !eventStart ||
                    *eventStart + edges->size() != operands.size() || !op.results().empty() ||
                    !std::ranges::all_of(operands, [](ValueId value) { return value.valid(); })) {
                    return "shape";
                }
                if (graph.valueWidth(operands.front()) != 1 ||
                    std::ranges::any_of(operands.subspan(*eventStart),
                                        [&](ValueId event) { return graph.valueWidth(event) != 1; })) {
                    return "shape";
                }
                if (prefix && *prefix != *indexCount) {
                    return "mixed_prefix";
                }
                const std::size_t dataSlot = *eventStart - 2;
                const auto data = operands[dataSlot];
                const auto maskValue = operands[dataSlot + 1];
                const auto type = graph.valueLogicalType(data);
                if (!prefix) {
                    int32_t width = state.width;
                    for (std::size_t axis = 0; axis < *indexCount; ++axis) {
                        width /= state.shape[axis];
                    }
                    if (type.width != width) {
                        return "width";
                    }
                    prefix = *indexCount;
                    dataType = type;
                    occupied.assign(width, 0);
                }
                if (type != *dataType || graph.valueWidth(maskValue) != type.width) {
                    return "data_type";
                }
                const auto *mask = analyzer.constant(maskValue);
                if (!mask || std::ranges::any_of(*mask, [](char bit) { return bit != '0' && bit != '1'; })) {
                    return "mask";
                }
                // Matching bit offsets can overlap whenever the indices alias.
                for (std::size_t bit = 0; bit < mask->size(); ++bit) {
                    if ((*mask)[bit] == '1') {
                        if (occupied[bit]) {
                            return "overlap";
                        }
                        occupied[bit] = 1;
                    }
                }
                if (!std::ranges::all_of(operands, [&](ValueId value) { return analyzer.pure(value); })) {
                    return "dependency";
                }
                writes.push_back({id, data, mask, dataSlot, *order});
            }
            return {};
        }
    } // namespace

    MemoryWriteCoalescePass::MemoryWriteCoalescePass()
        : core::Pass(std::string(kPassId), std::string(kPassId),
                     "Coalesce disjoint constant-mask array writes with equivalent guards",
                     [](const core::Graph &graph) {
                         if (graph.semanticTree()) {
                             return std::string("SemanticTree Node membership is not supported");
                         }
                         return detail::validateRtlInput(graph);
                     })
    {
    }

    core::PassResult MemoryWriteCoalescePass::run()
    {
        core::PassResult result;
        for (auto *graphPtr : graphs()) {
            auto &graph = *graphPtr;
            Analyzer analyzer(graph);
            std::map<std::string, std::vector<OperationId>> byState;
            std::size_t before = 0, removed = 0, groups = 0;
            std::map<std::string_view, std::size_t> skipped;
            for (const auto id : graph.operations()) {
                const auto kind = graph.opKind(id);
                if (!grh::isRegisterWritePortKind(kind)) {
                    continue;
                }
                const auto name = core::readAttribute<std::string>(graph, id, "regSymbol");
                if (name) {
                    byState[*name].push_back(id);
                    before += kind == ops::registerWriteArrayMaskPort;
                }
            }

            for (const auto &[name, operations] : byState) {
                if (operations.size() < 2 || std::ranges::none_of(operations, [&](OperationId id) {
                        return graph.opKind(id) == ops::registerWriteArrayMaskPort;
                    })) {
                    continue;
                }
                const auto declaration = graph.findOperation(name);
                if (!declaration || graph.opKind(declaration) != ops::registerDecl) {
                    ++skipped["declaration"];
                    continue;
                }
                const auto state = grh::stateLogicalType(graph, declaration);
                if (state.kind != ValueType::Logic || state.shape.empty()) {
                    ++skipped["shape"];
                    continue;
                }
                std::vector<Write> writes;
                if (const auto reason = collectWrites(graph, state, analyzer, operations, writes); !reason.empty()) {
                    ++skipped[reason];
                    continue;
                }

                std::map<WriteKey, std::vector<Write>> byKey;
                for (const auto &write : writes) {
                    const auto op = graph.getOperation(write.operation);
                    if (keepDeclaredSymbols() && graph.isDeclaredSymbol(op.symbol())) {
                        ++skipped["declared_port"];
                        continue;
                    }
                    const auto operands = op.operands();
                    WriteKey key{analyzer.guard(operands.front()), {}, {}};
                    for (const auto index : operands.subspan(1, write.dataSlot - 1)) {
                        key.indices.push_back(analyzer.assignmentRoot(index).index);
                    }
                    const auto edges = attr<std::vector<std::string>>(op, "eventEdge").value();
                    for (std::size_t event = 0; event < edges.size(); ++event) {
                        key.events.emplace_back(operands[write.dataSlot + 2 + event].index, edges[event]);
                    }
                    byKey[std::move(key)].push_back(write);
                }

                for (const auto &[_, members] : byKey) {
                    if (members.size() < 2) {
                        continue;
                    }
                    // The surviving priority is unique. All other writers
                    // touch bits outside the merged mask.
                    const auto &anchor = *std::ranges::max_element(members, {}, &Write::writerOrder);
                    const auto dataType = graph.valueLogicalType(anchor.data);
                    const auto width = static_cast<std::size_t>(dataType.width);
                    std::vector<Bit> data(width, Bit{{}, 0, '0'});
                    std::vector<char> mask(width, '0');
                    for (const auto &write : members) {
                        for (std::size_t bit = 0; bit < width; ++bit) {
                            if ((*write.mask)[bit] == '1') {
                                mask[bit] = '1';
                                data[bit] = analyzer.project(write.data, static_cast<int32_t>(bit));
                            }
                        }
                    }
                    const auto maskType =
                        graph.valueLogicalType(graph.opOperands(anchor.operation)[anchor.dataSlot + 1]);
                    const auto newData = materializeData(graph, data, dataType);
                    const auto newMask = makeConstant(graph, mask, maskType);
                    graph.replaceOperand(anchor.operation, anchor.dataSlot, newData);
                    graph.replaceOperand(anchor.operation, anchor.dataSlot + 1, newMask);
                    for (const auto &write : members) {
                        if (write.operation == anchor.operation) {
                            continue;
                        }
                        if (const auto origins = core::detail::getOriginModules(graph, write.operation)) {
                            core::detail::mergeOriginModules(graph, anchor.operation, *origins);
                        }
                        if (!graph.eraseOp(write.operation)) {
                            error(graph, "failed to erase a coalesced memory write");
                            result.failed = true;
                            return result;
                        }
                    }
                    ++groups;
                    removed += members.size() - 1;
                    result.changed = true;
                }
            }
            std::string summary = "memory-write-coalesce ports_before=" + std::to_string(before) +
                                  " ports_after=" + std::to_string(before - removed) +
                                  " groups=" + std::to_string(groups) + " removed=" + std::to_string(removed);
            for (const auto &[reason, count] : skipped) {
                summary += " skipped_" + std::string(reason) + "=" + std::to_string(count);
            }
            info(graph, summary);
        }
        return result;
    }
} // namespace wolvrix::lib::transform
