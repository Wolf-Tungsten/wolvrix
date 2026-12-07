#include "transform/grhsim-emit/shape.hpp"

#include "core/attributes.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include "slang/numeric/SVInt.h"

#include <array>
#include <bit>
#include <charconv>
#include <cctype>
#include <map>
#include <optional>
#include <stdexcept>

namespace wolvrix::lib::transform::emit {
namespace {
using namespace core;
namespace grh = dialect::grh;
namespace sim = dialect::grhsim;

enum class Phase { Compute, Event, Output, FixedPoint };

using ValueNames = std::unordered_map<ValueId, std::string, ValueIdHash>;
using ValueSet = std::unordered_set<ValueId, ValueIdHash>;
using OperationPositions = std::unordered_map<OperationId, std::size_t, OperationIdHash>;
using ElementWidths = std::unordered_map<ValueId, int32_t, ValueIdHash>;

struct OutputPublication {
    std::string direct;
    std::vector<std::string> mirrors;
    std::size_t dirty = partition::noNode;
};
using OutputPublications = std::unordered_map<ValueId, OutputPublication, ValueIdHash>;

LogicalType storageType(const Graph& graph, ValueId value, const ElementWidths* elements) {
    auto type = graph.valueLogicalType(value);
    if (elements) {
        if (const auto found = elements->find(value); found != elements->end()) {
            type.shape = {type.width / found->second};
        }
    }
    return type;
}

class ElementPlanner {
public:
    explicit ElementPlanner(const Graph& graph)
        : graph_(graph), ports_(simplify::externalPortValues(graph)) {}

    ElementWidths run() {
        for (const auto op : graph_.operations()) {
            const auto kind = graph_.opKind(op);
            if (kind != grh::op::concat && kind != grh::op::assign) continue;
            const auto result = graph_.opResults(op).front();
            if (graph_.valueWidth(result) > 64)
                width(result);
        }
        std::erase_if(widths_, [](const auto& entry) { return entry.second == 0; });
        return std::move(widths_);
    }

private:
    // A packed result may take on an element representation only when all of
    // its consumers can preserve it. Encapsulated fixed-point graphs are
    // opaque. Their operations do not occur in this analysis.
    int32_t width(ValueId value) {
        if (const auto found = widths_.find(value); found != widths_.end()) return found->second;
        const auto type = graph_.valueLogicalType(value);
        if (type.kind != ValueType::Logic) return 0;
        if (!type.shape.empty()) return type.leafWidth();
        if (type.width <= 64) return 0;
        const auto def = graph_.valueDef(value);
        if (!def || graph_.valueIsOutput(value) || graph_.valueIsInout(value) ||
            ports_.contains(value))
            return 0;
        const auto kind = graph_.opKind(def);
        if (kind != grh::op::concat && kind != grh::op::assign) return 0;
        if (kind == grh::op::assign) {
            const auto source = graph_.valueLogicalType(graph_.opOperands(def).front());
            if (source.kind != ValueType::Logic || source.width != type.width) return 0;
        }

        const auto users = graph_.valueUsers(value);
        if (users.empty()) return 0;
        int32_t leaf = 0;
        for (const auto& user : users) {
            const auto consumer = graph_.opKind(user.operation);
            if (consumer != grh::op::assign && consumer != grh::op::concat) {
                leaf = 0;
                break;
            }
            const auto result = graph_.opResults(user.operation).front();
            if (consumer == grh::op::assign && graph_.valueWidth(result) != type.width) {
                leaf = 0;
                break;
            }
            const auto next = width(result);
            if (!next || (leaf && leaf != next) || type.width % next != 0) {
                leaf = 0;
                break;
            }
            leaf = next;
        }
        widths_.emplace(value, leaf);
        return leaf;
    }

    const Graph& graph_;
    ValueSet ports_;
    ElementWidths widths_;
};

constexpr std::string_view largeBitsType = "f54_types::LargeBits";

bool largeWidth(int32_t width) { return width > nativeWidthLimit; }

std::string number(std::uint64_t value) {
    return std::to_string(value);
}

std::string hexWord(std::uint64_t value) {
    std::array<char, 16> digits{};
    const auto end = std::to_chars(digits.data(), digits.data() + digits.size(), value, 16).ptr;
    return "0x" + std::string(digits.data(), end) + "ULL";
}

std::string identifier(std::string_view text) {
    std::string result;
    for (const unsigned char ch : text)
        result += std::isalnum(ch) || ch == '_' ? char(ch) : '_';
    if (result.empty() || std::isdigit(static_cast<unsigned char>(result.front())))
        result.insert(0, "n_");
    return result;
}

std::string quoteCpp(std::string_view text) {
    std::string result = "\"";
    for (const unsigned char ch : text) {
        if (ch == '"' || ch == '\\') result += '\\';
        if (ch >= 32 && ch < 127) result += static_cast<char>(ch);
        else {
            result += '\\';
            result += static_cast<char>('0' + ((ch >> 6) & 7));
            result += static_cast<char>('0' + ((ch >> 3) & 7));
            result += static_cast<char>('0' + (ch & 7));
        }
    }
    return result + '"';
}

std::string stringView(std::string_view text) {
    return "std::string_view{" + quoteCpp(text) + ", " + number(text.size()) + "}";
}

std::string uintType(int32_t width, bool arithmetic = false) {
    if (largeWidth(width)) return std::string(largeBitsType);
    if (width > 64) return "unsigned _BitInt(" + number(width) + ")";
    if (width > 32) return "std::uint64_t";
    if (arithmetic || width > 16) return "std::uint32_t";
    if (width > 8) return "std::uint16_t";
    return "std::uint8_t";
}

std::string portableScalarType(const LogicalType& type) {
    if (type.kind == ValueType::Real) return "double";
    if (type.kind == ValueType::String) return "std::string";
    const auto width = type.leafWidth();
    if (largeWidth(width)) return std::string(largeBitsType);
    if (width > 64) return uintType((width + 63) / 64 * 64);
    if (!type.isSigned) return width == 1 ? "bool" : uintType(width);
    return "std::int" + number(width <= 8 ? 8 : width <= 16 ? 16 : width <= 32 ? 32 : 64) + "_t";
}

std::string publicType(const LogicalType& type) {
    auto result = portableScalarType(type);
    for (auto axis = type.shape.rbegin(); axis != type.shape.rend(); ++axis)
        result = "std::array<" + result + ", " + number(*axis) + ">";
    return result;
}

std::string privateType(const LogicalType& type) {
    if (type.kind == ValueType::Real) return "double";
    if (type.kind == ValueType::String) return "std::string";
    if (!type.shape.empty())
        return "std::array<" + uintType(type.leafWidth()) + ", " +
               number(type.width / type.leafWidth()) + ">";
    return uintType(type.width);
}

std::string cast(std::string_view type, std::string_view expr) {
    return "static_cast<" + std::string(type) + ">(" + std::string(expr) + ")";
}

std::string mask(int32_t width) {
    if (largeWidth(width)) return "((" + std::string(largeBitsType) + "(1) << " + number(width) + ") - 1)";
    if (width > 64) return "(~" + cast(uintType(width), "0") + ")";
    return hexWord(width == 64 ? UINT64_MAX : (std::uint64_t{1} << width) - 1);
}

std::string clean(std::string_view expr, int32_t width) {
    if (largeWidth(width))
        return "f54_types::modulo(" + std::string(expr) + ", " + number(width) + ")";
    return cast(uintType(width), width < 64 ? "((" + std::string(expr) + ") & " + mask(width) + ")" : expr);
}

std::string clean(std::string_view expr, const LogicalType& type) {
    if (!type.shape.empty()) return std::string(expr);
    return type.kind == ValueType::Logic ? clean(expr, type.width) : cast(privateType(type), expr);
}

std::string outputCode(const std::string& port, const std::string& source, const LogicalType& type);

std::string mirrorOutputs(const OutputPublication& publication, const std::string& source,
                          const LogicalType& type) {
    std::string code;
    for (const auto& port : publication.mirrors)
        code += outputCode(port, source, type);
    return code;
}

std::string publishOutputs(const OutputPublication& publication, const std::string& source,
                           const LogicalType& type) {
    if (publication.dirty == partition::noNode) return mirrorOutputs(publication, source, type);
    const auto word = publication.dirty / activityWordBits;
    const auto bit = std::uint64_t{1} << (publication.dirty % activityWordBits);
    return "f54_output_dirty_[" + number(word) + "] |= " + hexWord(bit) + ";\n";
}

std::string signedValue(std::string_view expr, int32_t width) {
    if (largeWidth(width))
        return "f54_types::signedBits(" + std::string(expr) + ", " + number(width) + ")";
    if (width == 1) return "(-" + cast("int", expr) + ")";
    return cast("signed _BitInt(" + number(width) + ")", expr);
}

std::string asLarge(std::string_view expr, int32_t sourceWidth) {
    if (largeWidth(sourceWidth)) return std::string(expr);
    return "f54_types::fromNative(" + std::string(expr) + ", " + number(sourceWidth) + ")";
}

std::string narrowLarge(std::string_view expr, int32_t targetWidth) {
    if (largeWidth(targetWidth)) return std::string(expr);
    return "f54_types::toNative<" + uintType(targetWidth) + ">(" +
        std::string(expr) + ", " + number(targetWidth) + ")";
}

std::string logicValue(std::string_view expr, const LogicalType& source, int32_t width, bool sign) {
    if (largeWidth(width)) {
        const auto bits = asLarge(expr, source.width);
        return sign ? "f54_types::signedBits(" + bits + ", " + number(source.width) + ")" : bits;
    }
    if (sign) return cast("signed _BitInt(" + number(std::max(2, width)) + ")",
                          signedValue(expr, source.width));
    return cast(uintType(width, true), expr);
}

std::string condition(std::string_view expr) {
    return "(" + std::string(expr) + " != 0)";
}

std::string displayArgument(std::string_view value, const LogicalType& type) {
    std::string args(value);
    if (type.kind == ValueType::Logic)
        args += ", " + number(type.width) + ", " + (type.isSigned ? "true" : "false");
    return "f54_runtime::arg(" + args + ")";
}

slang::SVInt parseBits(std::string_view text, int32_t width, bool sign) {
    const slang::SVInt zero(width, 0, sign);
    if (text == "'1") return ~zero;
    if (text == "'0" || text == "x" || text == "X" || text == "z" || text == "Z" ||
        text == "?" || text == "'x" || text == "'X" || text == "'z" || text == "'Z")
        return zero;
    auto value = slang::SVInt::fromString(text);
    value.setSigned(sign);
    value = value.resize(width);
    value.flattenUnknowns();
    return value;
}

std::string literal(const slang::SVInt& bits) {
    const auto width = bits.getBitWidth();
    if (width <= 64) return hexWord(bits.getRawPtr()[0]);
    if (largeWidth(width)) {
        auto unsignedBits = bits;
        unsignedBits.setSigned(false);
        auto hex = unsignedBits.toString(slang::LiteralBase::Hex, false, width);
        hex.erase(std::remove(hex.begin(), hex.end(), '_'), hex.end());
        return std::string(largeBitsType) + "(\"0x" + hex + "\")";
    }
    std::string expr;
    const auto type = uintType(width);
    for (uint32_t shift = 0; shift < width; shift += 64) {
        const auto word = bits.getRawPtr()[shift / 64];
        if (!word) continue;
        if (!expr.empty()) expr += " | ";
        expr += "(" + cast(type, hexWord(word)) + " << " + number(shift) + ")";
    }
    return expr.empty() ? cast(type, "0") : "(" + expr + ")";
}

std::string literal(std::string_view text, const LogicalType& type) {
    if (type.kind == ValueType::String) return "std::string{" + stringView(text) + "}";
    if (type.kind == ValueType::Real) {
        double value;
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size())
            throw std::invalid_argument("Unsupported real literal " + std::string(text));
        return std::string(text);
    }
    const auto bits = parseBits(text, type.width, type.isSigned);
    if (type.shape.empty()) return literal(bits);
    const auto leaf = type.leafWidth();
    const auto count = type.width / leaf;
    if (bits == slang::SVInt(type.width, 0, type.isSigned))
        return privateType(type) + "{}";
    const auto first = bits.slice(leaf - 1, 0);
    bool uniform = true;
    for (auto i = 1; i < count && uniform; ++i)
        uniform = bool(bits.slice((i + 1) * leaf - 1, i * leaf) == first);
    if (uniform)
        return "[] { " + privateType(type) + " data; data.fill(" + clean(literal(first), leaf) +
               "); return data; }()";
    std::string expr = privateType(type) + "{";
    for (auto i = 0; i < count; ++i) {
        if (i) expr += ", ";
        expr += clean(literal(bits.slice((i + 1) * leaf - 1, i * leaf)), leaf);
    }
    return expr + "}";
}

LogicalType leafType(LogicalType type) {
    type.width = type.leafWidth();
    type.shape.clear();
    return type;
}

std::string portCell(std::string_view port, std::span<const int64_t> dimensions,
                     std::string_view index) {
    std::string result(port);
    int64_t stride = 1;
    for (const auto size : dimensions) stride *= size;
    for (const auto size : dimensions) {
        stride /= size;
        result += "[(" + std::string(index) + " / " + number(stride) + ") % " + number(size) + "]";
    }
    return result;
}

struct StateShape {
    LogicalType type;
    std::string member;
    std::size_t index;
};
using States = std::unordered_map<OperationId, StateShape, OperationIdHash>;
using Boundaries = std::unordered_map<ValueId, std::size_t, ValueIdHash>;

class Storage {
public:
    explicit Storage(std::string prefix) : prefix_(std::move(prefix)) {}

    std::string add(const std::string& type) {
        const auto [entry, inserted] = byType_.try_emplace(type, pools_.size());
        if (inserted) pools_.push_back({type, 0});
        auto& pool = pools_[entry->second];
        return prefix_ + number(entry->second) + "[" + number(pool.cells++) + "]";
    }

    void declare(Shape& shape) const {
        for (std::size_t i = 0; i < pools_.size(); ++i) {
            const auto& pool = pools_[i];
            const auto name = prefix_ + number(i);
            shape.members.push_back("std::array<" + pool.type + ", " + number(pool.cells) +
                                    "> " + name + "{};");
            shape.initialize.push_back({{}, name + ".fill({});\n"});
        }
    }

private:
    std::string prefix_;
    struct Pool {
        std::string type;
        std::size_t cells;
    };
    std::unordered_map<std::string, std::size_t> byType_;
    std::vector<Pool> pools_;
};

std::string activation(const ActivityPlan& activity, const Boundaries& boundaries, ValueId value) {
    const auto found = boundaries.find(value);
    if (found == boundaries.end()) return {};
    return activity.valueChanged(found->second);
}

std::string guarded(std::string_view guard, std::string_view body) {
    return "if (" + std::string(guard) + ") {\n" + std::string(body) + "}\n";
}

std::string scoped(std::string_view guard, std::string_view body) {
    return guard.empty() ? "{\n" + std::string(body) + "}\n" : guarded(guard, body);
}

using PublicationRows = std::map<std::size_t, bool>; // Row index to whether it occurs more than once.

void planPublication(PublicationRows& rows, std::size_t row) {
    const auto [entry, inserted] = rows.try_emplace(row, false);
    if (!inserted) entry->second = true;
}

bool coalescesPublication(const PublicationRows* rows, std::size_t row) {
    if (!rows) return false;
    const auto entry = rows->find(row);
    return entry != rows->end() && entry->second;
}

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

struct Assembly {
    std::string type;
    std::string initial;
    std::vector<std::string> steps;
};

Address address(std::span<const int64_t> shape, std::span<const std::string> indexes) {
    Address result;
    for (std::size_t axis = 0; axis < indexes.size(); ++axis) {
        const auto limit = number(shape[axis]);
        result.valid += " && (" + indexes[axis] + " < " + limit + ")";
        result.offset = "(" + result.offset + " * " + limit + " + " + cast("std::size_t", indexes[axis]) + ")";
    }
    return result;
}

struct ReadIndex {
    std::string expression;
    int64_t constant;
    bool inBounds;
    int32_t signedWidth;
};

void appendReadIndexes(const Graph& graph, OperationId op, std::span<const std::string> indexes,
                       std::vector<ReadIndex>& result) {
    const auto constants = readAttribute<std::vector<int64_t>>(graph, op, simplify::readConstantIndicesAttr);
    const auto bounds = readAttribute<std::vector<int64_t>>(graph, op, simplify::readInBoundsAttr);
    const auto operands = graph.opOperands(op);
    const bool stateRead = graph.opKind(op) == grh::op::registerReadArrayPort;
    for (std::size_t i = 0; i < indexes.size(); ++i) {
        const auto signedWidth = stateRead && graph.valueSigned(operands[i])
            ? graph.valueWidth(operands[i]) : 0;
        result.push_back({indexes[i], constants && i < constants->size() ? (*constants)[i] : -1,
                          bounds && i < bounds->size() && (*bounds)[i] == 1, signedWidth});
    }
}

Address readAddress(std::span<const int64_t> shape, std::span<const ReadIndex> indexes) {
    Address result;
    result.valid.clear();
    result.offset.clear();
    uint64_t offset = 0;
    int64_t cells = 1;
    for (const auto size : shape) cells *= size;
    for (std::size_t axis = 0; axis < indexes.size(); ++axis) {
        const auto extent = shape[axis];
        const auto& index = indexes[axis];
        // Private storage holds unsigned bits. The sign bit is the lowest
        // stored value of a negative index.
        const auto limit = index.signedWidth > 0 && index.signedWidth <= 63
            ? std::min(extent, int64_t{1} << (index.signedWidth - 1)) : extent;
        cells /= extent;
        if (index.constant >= 0 && index.constant < limit) {
            offset += static_cast<uint64_t>(index.constant) * cells;
            continue;
        }
        if (!index.inBounds) {
            if (!result.valid.empty()) result.valid += " && ";
            result.valid += "(" + index.expression + " < " + number(limit) + ")";
        }
        if (!result.offset.empty()) result.offset += " + ";
        result.offset += cast("std::size_t", index.expression);
        if (cells != 1) result.offset += " * " + number(cells);
    }
    if (offset) {
        if (!result.offset.empty()) result.offset += " + ";
        result.offset += number(offset);
    }
    if (result.offset.empty()) result.offset = "0";
    return result;
}

std::string readOrZero(const Address& access, std::string expression, const LogicalType& type) {
    if (access.valid.empty()) return expression;
    const auto zero = type.shape.empty() && !largeWidth(type.width) ? "0" : privateType(type) + "{}";
    return "(" + access.valid + " ? " + expression + " : " + zero + ")";
}

std::string cellAt(std::string_view array, std::string_view base, int64_t lane) {
    const auto offset = base == "0" ? number(lane) :
        std::string(base) + (lane ? " + " + number(lane) : "");
    return std::string(array) + "[" + offset + "]";
}

std::string projectNative(int32_t leaf, const LogicalType& dest, int64_t from, int64_t into,
                          int64_t count, const auto& cell) {
    const auto destLeaf = dest.leafWidth();
    const auto laneType = uintType(destLeaf, true);
    std::string result = dest.shape.empty() ? "" : privateType(dest) + "{";
    for (int64_t lane = 0; lane < dest.width / destLeaf; ++lane) {
        if (lane) result += ", ";
        const auto laneStart = lane * destLeaf;
        auto start = std::max(laneStart, into);
        const auto end = std::min(laneStart + destLeaf, into + count);
        std::string bits;
        while (start < end) {
            const auto sourceOffset = from + start - into;
            const auto sourceShift = sourceOffset % leaf;
            const auto take = std::min(end - start, leaf - sourceShift);
            auto item = cell(sourceOffset / leaf);
            if (sourceShift) item = "(" + item + " >> " + number(sourceShift) + ")";
            if (take < leaf - sourceShift) item = clean(item, static_cast<int32_t>(take));
            item = cast(laneType, item);
            if (start > laneStart) item = "(" + item + " << " + number(start - laneStart) + ")";
            if (!bits.empty()) bits += " | ";
            bits += item;
            start += take;
        }
        if (bits.empty()) bits = "0";
        result += dest.shape.empty() ? bits : cast(uintType(destLeaf), bits);
    }
    return dest.shape.empty() ? result : result + "}";
}

bool inlineProjection(const LogicalType& source, const LogicalType& dest,
                      int64_t from, int64_t count) {
    return source.kind == ValueType::Logic && dest.kind == ValueType::Logic &&
           !largeWidth(source.leafWidth()) && !largeWidth(dest.leafWidth()) &&
           dest.width / dest.leafWidth() <= inlineReadLanes &&
           (from % source.leafWidth() + count + source.leafWidth() - 1) /
               source.leafWidth() <= inlineReadLanes;
}

class Lowering {
public:
    Lowering(const Graph& graph, Phase phase, const ValueNames& primary, const ValueNames& compute,
             const States& states, const Boundaries& boundaries, const ActivityPlan& activity,
             std::size_t node = partition::noNode,
             bool eventGated = false, const ValueNames* locals = nullptr,
             const ElementWidths* elements = nullptr,
             std::span<const std::size_t> aggregatedWords = {},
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

    std::string value(ValueId id) const {
        if (localPlan_) id = localPlan_->canonical(id);
        if (loads_)
            if (const auto found = loads_->find(id); found != loads_->end()) return found->second;
        return storage(id);
    }

    std::string storage(ValueId id) const {
        if (locals_)
            if (const auto found = locals_->find(id); found != locals_->end()) return found->second;
        if (const auto found = primary_.find(id); found != primary_.end()) return found->second;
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
                        bool borrowedArray = false) const {
        const auto destination = storage(id);
        const auto type = storageType(graph_, id, elements_);
        const auto external = compute_.find(id);
        const auto* publication = outputPublication(id);
        const bool observed = publication && external != compute_.end() && external->second == destination;
        const bool inRange = expressionWidth >= 0 && expressionWidth <= type.width &&
                             type.kind == ValueType::Logic && type.shape.empty() && type.width <= 64;
        const auto normalized = inRange ? cast(uintType(type.width), expr) : clean(expr, type);
        const auto difference = [&] {
            if (observed && type.kind == ValueType::Real)
                return "std::bit_cast<std::uint64_t>(next) != std::bit_cast<std::uint64_t>(" + destination + ")";
            return borrowedArray
                ? "!std::equal(next, next + " + destination + ".size(), " + destination + ".begin())"
                : "next != " + destination;
        };
        const auto store = [&] {
            auto code = borrowedArray
                ? "std::copy(next, next + " + destination + ".size(), " + destination + ".begin());\n"
                : destination + " = next;\n";
            if (observed) code += publishOutputs(*publication, "next", type);
            return code;
        };
        if (phase_ == Phase::FixedPoint) {
            return "{\nauto next = " + normalized + ";\n"
                   "changed |= " + difference() + ";\n" + store() + "}\n";
        }
        const auto boundary = boundaries_.find(id);
        const bool countChange = activity_.dynamicCounts && phase_ == Phase::Compute &&
            node_ != partition::noNode && external != compute_.end() && external->second == destination;
        const auto plainStore = [&]() {
            if (observed)
                return "{\nconst auto& next = " + normalized + ";\n" +
                       guarded(difference(), (countChange ? std::string("f54_count_changed = true;\n") :
                                              std::string{}) + store()) + "}\n";
            if (countChange)
                return "{\nconst auto& next = " + normalized + ";\n"
                       "f54_count_changed |= " + difference() + ";\n" + store() + "}\n";
            if (borrowedArray)
                return "{\nconst auto* next = " + normalized + ";\n" + store() + "}\n";
            return destination + " = " + normalized + ";\n";
        };
        if (boundary == boundaries_.end() || phase_ == Phase::Output ||
            (phase_ == Phase::Event && (external == compute_.end() || external->second != destination)))
            return plainStore();
        const auto& valueRow = activity_.values[boundary->second];
        if (valueRow.fallback == partition::noNode && valueRow.words.empty() && !valueRow.eventResample)
            return plainStore();
        if (phase_ == Phase::Compute && node_ != partition::noNode) {
            const auto scalar = !observed && type.shape.empty() && type.kind == ValueType::Logic && type.width <= 64;
            std::string updates;
            std::string fullMask;
            if (valueRow.fallback != partition::noNode) {
                const auto row = valueRow.fallback;
                const auto flag = "f54_value_changed_" + number(row);
                if (coalescesPublication(valuePublications_, row)) {
                    updates = frame_ + flag + (scalar ? " |= change_mask != 0;\n" : " = true;\n");
                } else {
                    updates = activity_.valueTableChanged(row);
                    if (scalar) updates = guarded("change_mask != 0", updates);
                }
            } else {
                fullMask = "const auto change_mask = ~std::uint64_t{0};\n";
                for (const auto& row : valueRow.words) {
                    if (!valueRow.readsProducer &&
                        std::ranges::find(aggregatedWords_, row.word) != aggregatedWords_.end()) {
                        updates += frame_ + "f54_active_mask_" + number(node_) + "_" + number(row.word) +
                                   " |= change_mask & " + number(row.mask) + "ULL;\n";
                    } else {
                        updates += activity_.markComputeActive(row.word,
                            "change_mask & " + number(row.mask) + "ULL", row.backward,
                            node_ / activityWordBits) + "\n";
                    }
                }
            }
            if (valueRow.eventResample)
                updates += scalar ? "changed |= change_mask != 0;\n" : "changed = true;\n";
            if (scalar) {
                return "{\nauto next = " + normalized + ";\nconst auto change_mask = " +
                    "-static_cast<std::uint64_t>(next != " + destination + ")" +
                    ";\n" + (countChange ? "f54_count_changed |= change_mask != 0;\n" : "") +
                    destination + " = next;\n" + updates + "}\n";
            }
            return "{\nconst auto& next = " + normalized + ";\nif (" + difference() + ") {\n" +
                   (countChange ? std::string("f54_count_changed = true;\n") : std::string{}) +
                   store() + fullMask + updates + "}\n}\n";
        }
        return "{\n" + std::string(type.shape.empty() ? "auto" : "const auto&") +
               " next = " + normalized + ";\n" +
               guarded(difference(), store() + activity_.valueChanged(boundary->second)) + "}\n";
    }

    Statement make(OperationId operation, bool nba = false, const partition::LocalMember* local = nullptr) const;
    bool arrayWrite(OperationId operation) const;
    std::vector<Statement> arrayWrites(std::span<const OperationId> operations,
                                       bool nba, std::size_t maxFunctionOps,
                                       bool sharedEnable = false,
                                       std::span<const partition::LocalMember> rewrites = {}) const;
    std::optional<Assembly> assembly(OperationId operation, std::string_view accumulator) const;
    std::string systemTask(OperationId operation, const Lowering& output) const;
    std::pair<std::string, std::string> dpi(OperationId operation) const;
    Statement guardedWrite(OperationId operation, std::string_view preparation, bool direct) const;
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
    Lowering withSegmentFrame(bool split) const {
        auto scope = *this;
        if (split) scope.frame_ = "frame.";
        return scope;
    }
    Statement groupWrite(OperationId operation, bool direct) const;

private:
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
    std::string write(OperationId operation, bool nba,
                      std::span<const std::string> operands = {}, std::string_view preparation = {},
                      bool sharedEnable = false, bool direct = false) const;
    std::string systemFunction(OperationId operation, ValueId result) const;
    std::string argument(ValueId id) const {
        return displayArgument(value(id), graph_.valueLogicalType(id));
    }
    std::string taskArgumentTable(std::span<const ValueId> args,
                                  const std::optional<std::string>& format,
                                  std::string_view name, bool monitor) const;
    std::string rearm() const {
        if (!eventGated_) return "";
        if (!activity_.activityWordRegisters &&
            (!activity_.preciseRoundContinuation || activity_.observableEventPulses))
            return "setActive(" + number(node_) + ");\n";
        const auto self = std::uint64_t{1} << (node_ % activityWordBits);
        const auto backward = activity_.preciseRoundContinuation && !activity_.observableEventPulses ? self : 0;
        const auto word = node_ / activityWordBits;
        return activity_.markComputeActive(word, number(self) + "ULL", backward, word) + "\n";
    }

    const Graph& graph_;
    Phase phase_;
    const ValueNames& primary_;
    const ValueNames& compute_;
    const States& states_;
    const Boundaries& boundaries_;
    const ActivityPlan& activity_;
    std::size_t node_;
    bool eventGated_;
    const ValueNames* locals_;
    const ElementWidths* elements_;
    std::span<const std::size_t> aggregatedWords_;
    const PublicationRows* valuePublications_;
    const PublicationRows* statePublications_;
    const partition::LocalNode* localPlan_;
    const ValueNames* loads_;
    const ValueNames* conditions_;
    ReadShapeStats* readStats_ = nullptr;
    const OutputPublications* outputPublications_ = nullptr;
    std::string frame_;
};

std::string Lowering::arrayRead(ValueId result, const LogicalType& type, const Address& access,
                                std::string_view array, int32_t expressionWidth) const {
    if (type.shape.empty()) {
        if (readStats_) ++readStats_->directElementReads;
        return publish(result, readOrZero(access, cellAt(array, access.offset, 0), type), expressionWidth);
    }
    const auto cells = type.width / type.leafWidth();
    if (cells > inlineReadLanes) {
        if (readStats_) ++readStats_->borrowedRowReads;
        auto row = std::string(array) + ".data() + (" + access.offset + ")";
        if (!access.valid.empty()) {
            const auto zero = "[] { static const " + privateType(type) + " zero{}; return zero.data(); }()";
            row = "(" + access.valid + " ? " + row + " : " + zero + ")";
        }
        return publish(result, row, expressionWidth, true);
    }
    if (readStats_) ++readStats_->inlineRowReads;
    auto expression = privateType(type) + "{";
    for (int32_t lane = 0; lane < cells; ++lane) {
        if (lane) expression += ", ";
        expression += cellAt(array, access.offset, lane);
    }
    return publish(result, readOrZero(access, expression + "}", type), expressionWidth);
}

std::string Lowering::projectedRead(OperationId op, ValueId result, const LogicalType& type,
                                    const partition::LocalExpression& expression, int32_t expressionWidth) const {
    const auto read = expression.rowRead;
    const auto& source = expression.state ? states_.at(expression.state).type
        : graph_.valueLogicalType(expression.array);
    const auto array = expression.state ? states_.at(expression.state).member : value(expression.array);
    const auto rowIndices = graph_.opOperands(read).size() - (expression.state ? 0 : 1);
    std::vector<std::string> indices;
    for (const auto& part : expression.parts) indices.push_back(value(part.value));
    std::vector<ReadIndex> accesses;
    appendReadIndexes(graph_, read, std::span(indices).first(rowIndices), accesses);
    appendReadIndexes(graph_, op, std::span(indices).subspan(rowIndices), accesses);
    const auto access = readAddress(source.shape, accesses);
    if (expression.kind == grh::op::sliceArray)
        return arrayRead(result, type, access, array, expressionWidth);
    if (readStats_) {
        if (expression.kind == grh::op::assign) ++readStats_->nativePack;
        else ++readStats_->nativeArraySlices;
    }
    auto bits = projectNative(source.leafWidth(), type, expression.readLow, 0, type.width,
        [&](int64_t lane) { return source.shape.empty() ? array : cellAt(array, access.offset, lane); });
    return publish(result, readOrZero(access, std::move(bits), type), expressionWidth);
}

std::string Lowering::pure(OperationId op, ValueId result, const partition::LocalMember* local) const {
    const auto kind = graph_.opKind(op);
    const auto args = graph_.opOperands(op);
    const auto type = storageType(graph_, result, elements_);
    const auto operand = [&](std::size_t i) { return value(args[i]); };
    const auto operandType = [&](std::size_t i) { return storageType(graph_, args[i], elements_); };
    const auto publishResult = [&](std::string expr) {
        return publish(result, expr, local ? local->expressionWidth : -1);
    };
    if (local && local->replacement)
        return publishResult(value(local->replacement));
    if (const auto* expression = local && localPlan_ ? localPlan_->expression(*local) : nullptr) {
        if (expression->rowRead)
            return projectedRead(op, result, type, *expression, local->expressionWidth);
        if (expression->kind == grh::op::constant)
            return publishResult(literal(expression->literal, type));
        if (expression->kind == grh::op::sliceArray) {
            const auto& state = states_.at(expression->state);
            std::vector<std::string> indices;
            for (const auto& part : expression->parts) indices.push_back(value(part.value));
            std::vector<ReadIndex> indexes;
            appendReadIndexes(graph_, op, indices, indexes);
            return arrayRead(result, type, readAddress(state.type.shape, indexes), state.member,
                             local->expressionWidth);
        }
        const auto project = [&](std::size_t index) {
            const auto& part = expression->parts[index];
            auto bits = value(part.value);
            if (part.low != 0)
                bits = "(" + bits + " >> " + number(part.low) + ")";
            if (largeWidth(graph_.valueWidth(part.value)))
                bits = narrowLarge(bits, part.width);
            return cast(uintType(part.width, true), bits);
        };
        switch (expression->kind) {
        case grh::op::concat: return publishResult(project(0));
        case grh::op::bitNot: return publishResult("~" + project(0));
        case grh::op::bitAnd: return publishResult("(" + project(0) + " & " + project(1) + ")");
        case grh::op::bitOr: return publishResult("(" + project(0) + " | " + project(1) + ")");
        case grh::op::bitXor: return publishResult("(" + project(0) + " ^ " + project(1) + ")");
        case grh::op::bitXnor: return publishResult("~(" + project(0) + " ^ " + project(1) + ")");
        case grh::op::mux:
            return publishResult("(" + predicate(expression->condition) + " ? " + project(0) + " : " + project(1) + ")");
        default: throw std::invalid_argument("Invalid stage-three projected expression");
        }
    }
    const auto unary = [&](std::string_view symbol) {
        return publishResult(std::string(symbol) + "(" + operand(0) + ")");
    };
    const auto shortCircuit = [&](std::string_view symbol) {
        return publishResult(condition(operand(0)) + " " + std::string(symbol) + " " + condition(operand(1)));
    };
    const auto binary = [&](std::string_view symbol, bool compare = false, bool divide = false) {
        const auto aType = operandType(0);
        const auto bType = operandType(1);
        if (aType.kind != ValueType::Logic)
            return publishResult("(" + operand(0) + " " + std::string(symbol) + " " + operand(1) + ")");
        const auto sign = aType.isSigned && bType.isSigned;
        const auto width = std::max({aType.width, bType.width, compare ? 1 : type.width}) + (divide && sign);
        const auto read = [&](std::size_t i, const LogicalType& source) {
            auto bits = logicValue(operand(i), source, width, sign);
            if (sign && !compare && !divide) bits = cast(uintType(width, true), bits);
            return bits;
        };
        const auto left = read(0, aType);
        const auto right = read(1, bType);
        auto expression = "(" + left + " " + std::string(symbol) + " " + right + ")";
        if (divide) expression = "(" + right + " == 0 ? 0 : " + expression + ")";
        if (kind == grh::op::bitXnor) expression = "~" + expression;
        if (largeWidth(width) && !compare) expression = narrowLarge(expression, type.width);
        return publishResult(std::move(expression));
    };
    const auto indexed = [&](std::size_t first, std::span<const int64_t> dims) {
        std::vector<std::string> indexes;
        for (std::size_t index = first; index < args.size(); ++index)
            indexes.push_back(operand(index));
        std::vector<ReadIndex> accesses;
        appendReadIndexes(graph_, op, indexes, accesses);
        return readAddress(dims, accesses);
    };
    switch (kind) {
    case grh::op::constant:
        return publishResult(literal(readAttribute<std::string>(graph_, op, "constValue").value(), type));
    case grh::op::assign: {
        const auto source = operandType(0);
        auto expr = operand(0);
        if (source.shape != type.shape) {
            if (!source.shape.empty() && !type.shape.empty() &&
                source.width == type.width && source.leafWidth() == type.leafWidth())
                return publishResult(std::move(expr));
            const auto count = std::min(source.width, type.width);
            if (inlineProjection(source, type, 0, count)) {
                if (readStats_) {
                    if (type.shape.empty()) ++readStats_->nativePack;
                    else if (source.shape.empty()) ++readStats_->nativeUnpack;
                }
                return publishResult(projectNative(source.leafWidth(), type, 0, 0, count,
                    [&](int64_t lane) { return source.shape.empty() ? expr : cellAt(expr, "0", lane); }));
            }
            return "{\n" + privateType(type) + " converted{};\n"
                   "f54_runtime::copyBits(converted, " + number(type.leafWidth()) + ", 0, " + expr +
                   ", " + number(source.leafWidth()) + ", 0, " + number(type.width) + ");\n" +
                   publishResult("converted") + "}\n";
        }
        if (source.kind == ValueType::Logic && source.shape.empty() && source.isSigned && type.width > source.width) {
            if (largeWidth(type.width))
                expr = logicValue(expr, source, type.width, true);
            else
                expr = cast(uintType(type.width, true), signedValue(expr, source.width));
        }
        return publishResult(std::move(expr));
    }
    case grh::op::add: return binary("+");
    case grh::op::sub: return binary("-");
    case grh::op::mul: return binary("*");
    case grh::op::div: return binary("/", false, true);
    case grh::op::mod: return binary("%", false, true);
    case grh::op::eq:
    case grh::op::caseEq:
    case grh::op::wildcardEq: return binary("==", true);
    case grh::op::ne:
    case grh::op::caseNe:
    case grh::op::wildcardNe: return binary("!=", true);
    case grh::op::lt: return binary("<", true);
    case grh::op::le: return binary("<=", true);
    case grh::op::gt: return binary(">", true);
    case grh::op::ge: return binary(">=", true);
    case grh::op::bitAnd: return binary("&");
    case grh::op::bitOr: return binary("|");
    case grh::op::bitXor:
    case grh::op::bitXnor: return binary("^");
    case grh::op::bitNot: return unary("~");
    case grh::op::logicNot: return unary("!");
    case grh::op::logicAnd: return shortCircuit("&&");
    case grh::op::logicOr: return shortCircuit("||");
    case grh::op::reduceAnd: return publishResult(operand(0) + " == " + mask(operandType(0).width));
    case grh::op::reduceNand: return publishResult(operand(0) + " != " + mask(operandType(0).width));
    case grh::op::reduceOr:
    case grh::op::reduceNor: {
        const auto test = operandType(0).shape.empty() ? condition(operand(0)) : "f54_runtime::any(" + operand(0) + ")";
        return publishResult(kind == grh::op::reduceOr ? test : "!(" + test + ")");
    }
    case grh::op::reduceXor:
    case grh::op::reduceXnor: {
        const auto width = operandType(0).width;
        auto code = "{\nauto bits = " + operand(0) + ";\n";
        code += "for (unsigned shift = 1; shift < " + number(width) + "; shift *= 2) bits ^= bits >> shift;\n";
        const auto invert = kind == grh::op::reduceXnor ? " ^ 1u" : "";
        return code + publishResult(std::string("(bits & 1u)") + invert) + "}\n";
    }
    case grh::op::shl:
    case grh::op::lShr:
    case grh::op::aShr:
    case grh::op::sliceDynamic: {
        const auto source = operandType(0);
        const auto shift = operand(1);
        const auto shiftWidth = operandType(1).width;
        const auto amount = largeWidth(shiftWidth) ? narrowLarge(shift, 32) : cast("unsigned", shift);
        const bool arithmetic = kind == grh::op::aShr && source.isSigned;
        const auto sign = arithmetic ? "(" + signedValue(operand(0), source.width) + " < 0)" : "";
        const auto overflow = arithmetic ? "(" + sign + " ? " + mask(type.width) + " : 0)" : "0";
        const auto width = kind == grh::op::shl ? std::max(source.width, type.width) : source.width;
        auto bits = arithmetic ? signedValue(operand(0), source.width)
                               : logicValue(operand(0), source, width, false);
        auto shifted = "(" + bits + (kind == grh::op::shl ? " << " : " >> ") + amount + ")";
        if (largeWidth(width)) shifted = narrowLarge(shifted, type.width);
        else if (largeWidth(type.width)) {
            shifted = asLarge(clean(shifted, source.width), source.width);
            if (arithmetic) shifted = "f54_types::signedBits(" + shifted + ", " + number(source.width) + ")";
        }
        if (shiftWidth < 32 && (std::uint64_t{1} << shiftWidth) <= static_cast<std::uint64_t>(width))
            return publishResult(shifted);
        return publishResult("(" + shift + " < " + number(width) + " ? " + clean(shifted, type) + " : " + overflow + ")");
    }
    case grh::op::mux: {
        const auto test = predicate(args[0]);
        const auto onTrue = [&] { return local && local->selectTrue ? value(local->selectTrue) : operand(1); };
        const auto onFalse = [&] { return local && local->selectFalse ? value(local->selectFalse) : operand(2); };
        switch (local ? local->select : partition::LocalSelect::None) {
        case partition::LocalSelect::And: return publishResult("(" + test + " & " + onTrue() + ")");
        case partition::LocalSelect::Or: return publishResult("(" + test + " | " + onTrue() + ")");
        case partition::LocalSelect::AndNot: return publishResult("(!" + test + " & " + onTrue() + ")");
        case partition::LocalSelect::OrNot: return publishResult("(!" + test + " | " + onTrue() + ")");
        case partition::LocalSelect::Condition: return publishResult(test);
        case partition::LocalSelect::NotCondition: return publishResult("!" + test);
        case partition::LocalSelect::None: return publishResult("(" + test + " ? " + onTrue() + " : " + onFalse() + ")");
        }
        throw std::invalid_argument("Invalid stage-three local selection");
    }
    case grh::op::replicate: {
        const auto repeats = readAttribute<int64_t>(graph_, op, "rep").value();
        const auto width = operandType(0).width;
        const auto wide = uintType(type.width, true);
        const auto item = largeWidth(type.width) ? asLarge(operand(0), width) : cast(wide, operand(0));
        return "{\n" + wide + " bits = 0;\n"
               "for (unsigned i = 0; i < " + number(repeats) + "; ++i) bits |= " +
               item + " << (i * " + number(width) + ");\n" +
               publishResult("bits") + "}\n";
    }
    case grh::op::sliceStatic: {
        const auto low = readAttribute<int64_t>(graph_, op, "sliceStart").value();
        const auto source = operandType(0);
        if (low >= source.width || low <= -static_cast<int64_t>(type.width))
            return publishResult(type.shape.empty() ? "0" : privateType(type) + "{}");
        if (!source.shape.empty() || !type.shape.empty()) {
            const auto from = std::max<int64_t>(0, low);
            const auto into = std::max<int64_t>(0, -low);
            const auto count = std::min(source.width - from, type.width - into);
            if (inlineProjection(source, type, from, count)) {
                if (readStats_) ++readStats_->nativeArraySlices;
                const auto expr = operand(0);
                return publishResult(projectNative(source.leafWidth(), type, from, into, count,
                    [&](int64_t lane) { return source.shape.empty() ? expr : cellAt(expr, "0", lane); }));
            }
            return "{\n" + privateType(type) + " sliced{};\n"
                   "f54_runtime::copyBits(sliced, " + number(type.leafWidth()) + ", " + number(into) +
                   ", " + operand(0) + ", " + number(source.leafWidth()) + ", " + number(from) +
                   ", " + number(count) + ");\n" + publishResult("sliced") + "}\n";
        }
        if (low >= 0) {
            auto shifted = "(" + operand(0) + " >> " + number(low) + ")";
            if (largeWidth(source.width)) shifted = narrowLarge(shifted, type.width);
            else if (largeWidth(type.width)) shifted = asLarge(shifted, source.width);
            return publishResult(std::move(shifted));
        }
        const auto width = std::max(source.width, type.width);
        const auto bits = logicValue(operand(0), source, width, false);
        auto shifted = "(" + bits + " << " + number(-low) + ")";
        if (largeWidth(width)) shifted = narrowLarge(shifted, type.width);
        return publishResult(std::move(shifted));
    }
    case grh::op::sliceArray: {
        const auto source = operandType(0);
        return arrayRead(result, type, indexed(1, source.shape), operand(0),
                         local ? local->expressionWidth : -1);
    }
    case grh::op::registerReadPort:
    case grh::op::latchReadPort:
    case grh::op::registerReadArrayPort: {
        const auto& state = states_.at(partition::stateDeclaration(graph_, op));
        if (state.type.shape.empty()) return publishResult(state.member);
        if (args.empty()) return publishResult(state.member);
        const auto access = indexed(0, state.type.shape);
        const auto leaf = state.type.leafWidth();
        if (type.kind == ValueType::Logic && type.shape.empty() && type.width > leaf) {
            if (inlineProjection(state.type, type, 0, type.width)) {
                if (readStats_) ++readStats_->nativePack;
                auto bits = projectNative(leaf, type, 0, 0, type.width,
                    [&](int64_t lane) { return cellAt(state.member, access.offset, lane); });
                return publishResult(readOrZero(access, std::move(bits), type));
            }
            const auto copy = "f54_runtime::copyBits(packed, " + number(type.width) + ", 0, " +
                state.member + ", " + number(leaf) + ", (" + access.offset + ") * " +
                number(leaf) + ", " + number(type.width) + ");\n";
            return "{\n" + privateType(type) + " packed{};\n" +
                   (access.valid.empty() ? copy : guarded(access.valid, copy)) +
                   publishResult("packed") + "}\n";
        }
        return arrayRead(result, type, access, state.member,
                         local ? local->expressionWidth : -1);
    }
    default: throw std::invalid_argument("Unsupported stage-three operation " + std::string(toString(kind)));
    }
}

std::optional<Assembly> Lowering::assembly(OperationId op, std::string_view accumulator) const {
    const auto kind = graph_.opKind(op);
    if (kind != grh::op::concat && kind != grh::op::arrayCreate && kind != grh::op::combArrayUpdate)
        return std::nullopt;
    const auto type = storageType(graph_, graph_.opResults(op).front(), elements_);
    const auto wide = type.shape.empty() ? uintType(type.width, true) : privateType(type);
    const std::string bits(accumulator);
    Assembly assembly{wide, type.shape.empty() ? "0" : wide + "{}", {}};
    if (kind == grh::op::combArrayUpdate) {
        const grh::CombArrayUpdateView updates(graph_, op);
        assembly.initial = value(updates.base());
        for (const auto& update : updates) {
            std::vector<std::string> indices;
            for (const auto index : update.indices) indices.push_back(value(index));
            const auto access = address(type.shape, indices);
            const auto updateType = graph_.valueLogicalType(update.data);
            const auto patch = value(update.data);
            const auto copy = updateType.shape.empty() ? bits + "[" + access.offset + "] = " + patch + ";\n"
                : "std::copy(" + patch + ".begin(), " + patch + ".end(), " + bits + ".data() + (" +
                    access.offset + " * " + number(updateType.width / updateType.leafWidth()) + "));\n";
            assembly.steps.push_back(guarded(condition(value(update.enable)) + " && " + access.valid, copy));
        }
    } else {
        const auto args = graph_.opOperands(op);
        constexpr int32_t wordWidth = 64;
        if (kind == grh::op::concat && type.shape.empty() && type.width > 4096 &&
            !largeWidth(type.width) && std::ranges::all_of(args, [&](ValueId arg) {
                return storageType(graph_, arg, elements_).shape.empty();
            })) {
            // Build at the width of each pair. A flat chain would shift and
            // OR a full-width value for every input, stressing the optimizer.
            struct Part {
                std::string expression;
                int32_t width;
            };
            std::vector<Part> parts;
            parts.reserve(args.size());
            for (const auto arg : args)
                parts.push_back({value(arg), graph_.valueWidth(arg)});
            std::size_t next = 0;
            while (parts.size() > 1) {
                std::vector<Part> pairs;
                pairs.reserve((parts.size() + 1) / 2);
                for (std::size_t i = 0; i + 1 < parts.size(); i += 2) {
                    const auto& high = parts[i];
                    const auto& low = parts[i + 1];
                    const auto width = high.width + low.width;
                    const auto partType = uintType(width, true);
                    const auto expression = bits + "_part_" + number(next++);
                    assembly.steps.push_back("const " + partType + " " + expression + " = (" +
                        cast(partType, high.expression) + " << " + number(low.width) + ") | " +
                        cast(partType, low.expression) + ";\n");
                    pairs.push_back({expression, width});
                }
                if (parts.size() % 2)
                    pairs.push_back(std::move(parts.back()));
                parts = std::move(pairs);
            }
            if (!parts.empty())
                assembly.steps.push_back(bits + " = " + parts.front().expression + ";\n");
            return assembly;
        }
        if (!type.shape.empty() && !args.empty() &&
            std::ranges::all_of(args, [&](ValueId arg) { return arg == args.front(); })) {
            const auto source = storageType(graph_, args.front(), elements_);
            if (source.shape.empty() && source.width == type.leafWidth() &&
                type.width / source.width == static_cast<int64_t>(args.size())) {
                assembly.steps.push_back(bits + ".fill(" + value(args.front()) + ");\n");
                return assembly;
            }
        }
        if (kind == grh::op::concat && type.shape.empty() && type.width > wordWidth &&
            !largeWidth(type.width) && args.size() >= wordWidth &&
            std::ranges::all_of(args, [&](ValueId arg) {
                const auto source = storageType(graph_, arg, elements_);
                return source.shape.empty() && source.width <= wordWidth;
            })) {
            // Keep the native wide operations proportional to the number of words.
            const auto word = bits + "_word";
            assembly.steps.push_back("std::uint64_t " + word + " = 0;\n");
            const auto appendWord = [&](int32_t offset) {
                assembly.steps.push_back(bits + " |= " + cast(wide, word) + " << " + number(offset) + ";\n");
            };
            int32_t offset = 0;
            for (auto arg = args.rbegin(); arg != args.rend(); ++arg) {
                const auto width = graph_.valueWidth(*arg);
                const auto shift = offset % wordWidth;
                const auto item = cast("std::uint64_t", value(*arg));
                assembly.steps.push_back(word + " |= " + item + " << " + number(shift) + ";\n");
                offset += width;
                if (shift + width < wordWidth) continue;
                appendWord(offset - shift - width);
                if (offset < type.width || offset % wordWidth != 0) {
                    const auto carry = shift + width == wordWidth ? "0" : item + " >> " + number(wordWidth - shift);
                    assembly.steps.push_back(word + " = " + carry + ";\n");
                }
            }
            if (offset % wordWidth != 0) appendWord(offset - offset % wordWidth);
            return assembly;
        }
        int32_t offset = 0;
        for (std::size_t i = 0; i < args.size(); ++i) {
            const auto slot = kind == grh::op::concat ? args.size() - i - 1 : i;
            const auto arg = value(args[slot]);
            if (kind == grh::op::concat) {
                const auto source = storageType(graph_, args[slot], elements_);
                if (type.shape.empty() && source.shape.empty()) {
                    const auto item = largeWidth(type.width) ? asLarge(arg, source.width) : cast(wide, arg);
                    assembly.steps.push_back(bits + " |= " + item + " << " + number(offset) + ";\n");
                }
                else if (type.shape.empty() && !largeWidth(type.width) && source.width / source.leafWidth() <= inlineReadLanes &&
                         !largeWidth(source.leafWidth())) {
                    if (readStats_) ++readStats_->nativePack;
                    auto packed = source;
                    packed.shape.clear();
                    const auto item = projectNative(source.leafWidth(), packed, 0, 0, source.width,
                        [&](int64_t lane) { return cellAt(arg, "0", lane); });
                    assembly.steps.push_back(bits + " |= " + cast(wide, item) + " << " + number(offset) + ";\n");
                }
                else if (!type.shape.empty() && offset % type.leafWidth() == 0 &&
                         source.leafWidth() == type.leafWidth()) {
                    const auto destination = bits + ".data() + " + number(offset / type.leafWidth());
                    if (source.shape.empty())
                        assembly.steps.push_back(bits + "[" + number(offset / type.leafWidth()) +
                                                 "] = " + arg + ";\n");
                    else
                        assembly.steps.push_back("std::copy(" + arg + ".begin(), " + arg +
                                                 ".end(), " + destination + ");\n");
                } else
                    assembly.steps.push_back("f54_runtime::copyBits(" + bits + ", " +
                        number(type.leafWidth()) + ", " + number(offset) + ", " + arg + ", " +
                        number(source.leafWidth()) + ", 0, " + number(source.width) + ");\n");
            } else if (graph_.valueLogicalType(args[slot]).shape.empty()) {
                assembly.steps.push_back(bits + "[" + number(slot) + "] = " + arg + ";\n");
            } else {
                assembly.steps.push_back("std::copy(" + arg + ".begin(), " + arg + ".end(), " +
                    bits + ".data() + " + number(offset / type.leafWidth()) + ");\n");
            }
            offset += graph_.valueWidth(args[slot]);
        }
    }
    return assembly;
}

std::size_t dataOperand(const Graph& graph, OperationId op) {
    const auto kind = graph.opKind(op);
    const bool masked = kind == sim::op::latchWritePort || kind == sim::op::registerWriteMaskPort ||
                        kind == sim::op::registerWriteArrayMaskPort;
    return graph.opOperands(op).size() - (masked ? 2 : 1);
}

ValueId writeEnable(const Graph& graph, OperationId op) {
    const auto slot = graph.opKind(op) == sim::op::latchWritePort ? 0 : 1;
    return graph.opOperands(op)[slot];
}

std::string Lowering::write(OperationId op, bool nba, std::span<const std::string> operands,
                            std::string_view preparation, bool sharedEnable, bool direct) const {
    const auto kind = graph_.opKind(op);
    const auto args = graph_.opOperands(op);
    const auto declaration = partition::stateDeclaration(graph_, op);
    const auto& state = states_.at(declaration);
    const bool latch = kind == sim::op::latchWritePort;
    const bool indexed = kind == sim::op::registerWriteArrayPort || kind == sim::op::registerWriteArrayMaskPort;
    const bool masked = latch || kind == sim::op::registerWriteMaskPort || kind == sim::op::registerWriteArrayMaskPort;
    const bool fill = kind == sim::op::registerFillPort;
    const std::size_t dataSlot = dataOperand(graph_, op);
    const auto operand = [&](std::size_t slot) {
        return operands.empty() ? value(args[slot]) : operands[slot];
    };
    const auto data = operand(dataSlot);
    const auto leaf = leafType(state.type);
    const auto maskValue = masked ? operand(args.size() - 1) : std::string{};
    const auto changedWriter = nba ? partition::noNode : node_;
    const bool repeated = coalescesPublication(statePublications_, state.index);
    const auto notify = std::string(activity_.dynamicCounts && changedWriter != partition::noNode
        ? "f54_count_changed = true;\n" : "") +
        (activity_.preciseRoundContinuation ? "" : "changed = true;\n") +
        (activity_.perfCounters ? "++perf_.touchedWriteCount;\n" : "") +
        (repeated ? frame_ + "f54_state_changed_" + number(state.index) + " = true;\n"
                  : activity_.stateChanged(state.index, changedWriter));
    std::string guard;
    const auto appendGuard = [&](std::string predicate) {
        if (!guard.empty()) guard += " && ";
        guard += predicate;
    };
    if (nba && !latch) appendGuard(condition(operand(0)));
    if (!sharedEnable) appendGuard(condition(operand(latch ? 0 : 1)));
    if (masked)
        appendGuard(graph_.valueLogicalType(args.back()).shape.empty() ? condition(maskValue)
                         : "f54_runtime::any(" + maskValue + ")");
    const auto dataStorage = storageType(graph_, args[dataSlot], elements_);
    const auto maskStorage = masked ? storageType(graph_, args.back(), elements_) : LogicalType{};
    const auto difference = [&](const std::string& destination, const std::string& dataOffset,
                                const std::string& maskOffset) {
        auto call = "f54_runtime::stateDiffers<" + number(leaf.width) + ", " + number(dataStorage.leafWidth());
        if (masked) call += ", " + number(maskStorage.leafWidth());
        call += ">(" + destination + ", " + data + ", " + dataOffset;
        if (masked) call += ", " + maskValue + ", " + maskOffset;
        return call + ")";
    };
    if (state.type.shape.empty()) {
        const auto scalarNotify = activity_.perfCounters ? "++perf_.touchedScalarStateCount;\n" + notify : notify;
        const auto replacement = masked
            ? "((" + state.member + " & ~" + maskValue + ") | (" + data + " & " + maskValue + "))"
            : data;
        if (leaf.kind == ValueType::Logic && leaf.width > 64) {
            const auto next = masked ? clean(replacement, leaf) : data;
            return scoped(guard, std::string(preparation) +
                guarded(difference(state.member, "0", "0"), state.member + " = " + next + ";\n" + scalarNotify));
        }
        return scoped(guard, std::string(preparation) + "const auto next = " + clean(replacement, leaf) + ";\n" +
            guarded("next != " + state.member, state.member + " = next;\n" + scalarNotify));
    }

    std::vector<std::string> indices;
    if (indexed)
        for (std::size_t slot = 2; slot < dataSlot; ++slot)
            indices.push_back(operand(slot));
    const auto access = address(state.type.shape, indices);
    if (!sharedEnable || !indices.empty()) appendGuard(access.valid);
    auto cells = state.type.width / leaf.width;
    for (std::size_t axis = 0; axis < indices.size(); ++axis)
        cells /= state.type.shape[axis];
    if (direct) {
        const auto next = masked ? clean("((cell & ~(" + maskValue + ")) | (" + data + " & " +
                                          maskValue + "))", leaf) : data;
        return scoped(guard, std::string(preparation) +
            "auto& cell = " + state.member + "[" + access.offset + "];\n" +
            "const auto& next = " + next + ";\n" + guarded("next != cell", "cell = next;\n" + notify));
    }
    const auto destination = std::string("cell");
    const auto dataOffset = (cells == 1 || (fill && dataStorage.width == leaf.width))
        ? "0" : "i * " + number(leaf.width);
    const auto maskOffset = cells == 1 ? "0" : "i * " + number(leaf.width);
    auto source = data;
    if (!dataStorage.shape.empty())
        source += fill && dataStorage.width == leaf.width ? "[0]" : "[i]";
    else if (dataOffset != "0")
        source = "(" + data + " >> (" + dataOffset + "))";
    if (dataStorage.shape.empty() && largeWidth(dataStorage.width) && !largeWidth(leaf.width))
        source = narrowLarge(source, leaf.width);
    auto replacement = clean(source, leaf);
    if (masked) {
        auto bits = maskValue;
        if (!maskStorage.shape.empty()) bits += "[i]";
        else if (maskOffset != "0") bits = "(" + maskValue + " >> (" + maskOffset + "))";
        if (maskStorage.shape.empty() && largeWidth(maskStorage.width) && !largeWidth(leaf.width))
            bits = narrowLarge(bits, leaf.width);
        replacement = clean("((" + destination + " & ~(" + bits + ")) | (" + source + " & " + bits + "))", leaf);
    }
    const auto withChangeCheck = [&](const std::string& onChange) {
        if (leaf.width > 64) {
            if (!masked && dataStorage.leafWidth() == leaf.width) replacement = source;
            return guarded(difference(destination, dataOffset, maskOffset),
                           destination + " = " + replacement + ";\n" + onChange);
        }
        return "const auto next = " + replacement + ";\n" +
            guarded("next != " + destination, destination + " = next;\n" + onChange);
    };
    if (cells == 1) {
        if (!dataStorage.shape.empty() || (masked && !maskStorage.shape.empty()))
            return scoped(guard, std::string(preparation) + "constexpr std::size_t i = 0;\n" +
                "auto& cell = " + state.member + "[" + access.offset + "];\n" + withChangeCheck(notify));
        return scoped(guard, std::string(preparation) +
            "auto& cell = " + state.member + "[" + access.offset + "];\n" + withChangeCheck(notify));
    }
    return scoped(guard, std::string(preparation) + "bool write_changed = false;\n" +
        "const std::size_t base = " + access.offset + " * " + number(cells) + ";\n"
        "for (std::size_t i = 0; i < " + number(cells) + "; ++i) {\n" +
        "auto& cell = " + state.member + "[base + i];\n" +
        withChangeCheck("write_changed = true;\n") + "}\n" +
        guarded("write_changed", notify));
}

Statement Lowering::groupWrite(OperationId op, bool direct) const {
    return {op, write(op, false, {}, {}, true, direct)};
}

Statement Lowering::guardedWrite(OperationId op, std::string_view preparation, bool direct) const {
    return {op, write(op, false, {}, preparation, false, direct)};
}

// The value-name map is populated by Storage::add. Recover the pool and cell
// of one of these references so a sequence can share its typed access code.
struct StorageCell {
    std::string pool;
    std::size_t index;
};

std::optional<StorageCell> storageCell(std::string_view name) {
    if (!name.starts_with("f54_storage_") || !name.ends_with(']')) return std::nullopt;
    const auto bracket = name.find('[');
    if (bracket == std::string_view::npos) return std::nullopt;
    std::size_t index = 0;
    const auto parsed = std::from_chars(name.data() + bracket + 1, name.data() + name.size() - 1, index);
    if (parsed.ec != std::errc{} || parsed.ptr != name.data() + name.size() - 1) return std::nullopt;
    return StorageCell{std::string(name.substr(0, bracket)), index};
}

DecodeShape planDecoder(const simplify::DecodeFamily& family, partition::NodeId node,
                        const ValueNames& names, const Boundaries& boundaries,
                        const ActivityPlan& activity) {
    DecodeShape result;
    result.node = node;
    result.input = names.at(family.input);
    result.rows.reserve(family.rows.size());
    for (const auto& item : family.rows) {
        const auto cell = storageCell(names.at(item.result));
        if (!cell)
            throw std::logic_error("Decoder result has no persistent storage slot");
        if (result.rows.empty()) {
            result.resultPool = cell->pool;
            result.resultBase = cell->index;
        }
        if (cell->pool != result.resultPool || cell->index != result.resultBase + result.rows.size())
            throw std::logic_error("Decoder result storage is not contiguous");
        bool eventResample = false;
        if (const auto boundary = boundaries.find(item.result); boundary != boundaries.end()) {
            const auto masks = activity.valueMasks(boundary->second);
            result.words.insert(result.words.end(), masks.begin(), masks.end());
            eventResample = activity.values[boundary->second].eventResample;
        }
        result.rows.push_back({cell->index, result.words.size(), eventResample});
    }
    return result;
}

std::string decoderLookup(const simplify::DecodeFamily& family) {
    const auto& rows = family.rows;
    const auto first = rows.front().constant;
    const auto span = rows.back().constant - first;
    // Zero is reserved for values that select no result. Dense families do
    // not need a table for the translation from the input to an ordinal.
    if (span < rows.size() * 2) {
        std::string code = "const auto offset = input - " + hexWord(first) + ";\n";
        if (span + 1 == rows.size())
            return code + "const auto selected = offset <= " + hexWord(span) + " ? offset + 1 : 0;\n";
        code += "static constexpr std::uint32_t slots[] = {\n";
        std::size_t row = 0;
        for (std::uint64_t offset = 0; offset <= span; ++offset) {
            const auto match = row < rows.size() && rows[row].constant - first == offset;
            code += number(match ? ++row : 0) + ", ";
            if (offset % 16 == 15) code += '\n';
        }
        return code + "\n};\nconst auto selected = offset <= " + hexWord(span) + " ? slots[offset] : 0;\n";
    }

    // A compressed binary trie tests a strictly descending bit on each
    // branch. Sparse lookup is bounded by the width of the input.
    struct Branch { std::uint64_t bit; std::size_t zero, one; };
    std::vector<Branch> branches;
    const auto leafBase = rows.size() - 1;
    branches.reserve(leafBase);
    const auto build = [&](const auto& self, std::size_t begin, std::size_t end) -> std::size_t {
        if (end - begin == 1) return leafBase + begin;
        const auto bit = std::bit_floor(rows[begin].constant ^ rows[end - 1].constant);
        const auto middle = std::partition_point(rows.begin() + begin, rows.begin() + end,
            [bit](const simplify::DecodeRow& row) { return (row.constant & bit) == 0; }) - rows.begin();
        const auto branch = branches.size();
        branches.push_back({bit, 0, 0});
        const auto zero = self(self, begin, middle);
        const auto one = self(self, middle, end);
        branches[branch] = {bit, zero, one};
        return branch;
    };
    build(build, 0, rows.size());
    std::string code = "struct Branch { std::uint64_t bit; std::size_t zero, one; };\n"
                       "static constexpr Branch branches[] = {\n";
    for (const auto& branch : branches)
        code += "{" + hexWord(branch.bit) + ", " + number(branch.zero) + ", " + number(branch.one) + "},\n";
    code += "};\nstatic constexpr std::uint64_t constants[] = {\n";
    for (const auto& row : rows) code += hexWord(row.constant) + ",\n";
    return code + "};\nstd::size_t cursor = 0;\n"
        "while (cursor < " + number(leafBase) + ") {\n"
        "const auto& branch = branches[cursor];\n"
        "cursor = (input & branch.bit) ? branch.one : branch.zero;\n}\n"
        "const auto row = cursor - " + number(leafBase) + ";\n"
        "const auto selected = constants[row] == input ? row + 1 : 0;\n";
}

Statement lowerDecoder(const simplify::DecodeFamily& family, const partition::Node& node,
                       const DecodeShape& layout, const ActivityPlan& activity,
                       const Graph& graph, const OutputPublications& publications) {
    const auto backward = std::ranges::any_of(layout.words, [](const auto& word) { return word.backward != 0; });
    const auto resample = std::ranges::any_of(layout.rows, &DecodeShape::Row::eventResample);
    std::string code = "{\nconst auto input = static_cast<std::uint64_t>(" + layout.input + ");\n";
    code += decoderLookup(family);
    if (!layout.words.empty()) {
        code += "static constexpr std::size_t wordOffsets[] = {0,\n";
        for (const auto& row : layout.rows) code += number(row.wordEnd) + ",\n";
        code += "};\nstruct ActivityWord { std::size_t index; std::uint64_t mask;";
        if (backward) code += " std::uint64_t backward;";
        code += " };\nstatic constexpr ActivityWord readers[] = {\n";
        for (const auto& word : layout.words) {
            code += "{" + number(word.word) + ", " + hexWord(word.mask);
            if (backward) code += ", " + hexWord(word.backward);
            code += "},\n";
        }
        code += "};\n";
    }
    if (resample) {
        code += "static constexpr bool resample[] = {\n";
        for (const auto& row : layout.rows) code += row.eventResample ? "true,\n" : "false,\n";
        code += "};\n";
    }
    code += "auto& previous = f54_decode_selected_[" + number(*node.decodeFamily) + "];\n"
        "if (previous != selected) {\n"
        "const auto publish = [&](std::size_t row, std::uint8_t value) {\n" +
        layout.resultPool + "[" + number(layout.resultBase) + " + row] = value;\n";
    std::string outputCases;
    if (!publications.empty()) {
        for (std::size_t row = 0; row < family.rows.size(); ++row) {
            const auto id = family.rows[row].result;
            const auto port = publications.find(id);
            if (port != publications.end())
                outputCases += "case " + number(row) + ":\n" +
                    publishOutputs(port->second, "value", graph.valueLogicalType(id)) + "break;\n";
        }
    }
    if (!outputCases.empty()) code += "switch (row) {\n" + outputCases + "}\n";
    if (!layout.words.empty()) {
        code += "for (auto i = wordOffsets[row]; i < wordOffsets[row + 1]; ++i) {\n"
                "const auto& word = readers[i];\n";
        code += backward ? "changed |= activateBackward(word.index, word.mask, word.backward);\n"
                         : activity.markActive("word.index", "word.mask") + "\n";
        code += "}\n";
    }
    if (resample) code += "changed |= resample[row];\n";
    code += "};\nif (previous != 0) publish(previous - 1, 0);\n"
            "if (selected != 0) publish(selected - 1, 1);\nprevious = selected;\n";
    if (activity.dynamicCounts) code += "f54_count_changed = true;\n";
    code += "}\n}\n";
    return {node.members.front(), std::move(code), {node.members.begin() + 1, node.members.end()}};
}

bool Lowering::arrayWrite(OperationId op) const {
    return partition::isWrite(graph_.opKind(op)) &&
        !states_.at(partition::stateDeclaration(graph_, op)).type.shape.empty();
}

std::vector<Statement> Lowering::arrayWrites(std::span<const OperationId> operations,
                                             bool nba, std::size_t maxFunctionOps,
                                             bool sharedEnable,
                                             std::span<const partition::LocalMember> rewrites) const {
    struct Row {
        std::vector<std::string> names;
        std::vector<std::size_t> indices;
        std::string body;
    };
    const auto direct = [&](std::size_t index) {
        return !rewrites.empty() && rewrites[index].directArrayWrite;
    };
    const auto plan = [&](std::size_t index) {
        const auto op = operations[index];
        Row row;
        const auto args = graph_.opOperands(op);
        const bool latch = graph_.opKind(op) == sim::op::latchWritePort;
        const bool skipFire = !nba && !latch;
        row.names.reserve(args.size());
        row.indices.resize(args.size());
        for (std::size_t slot = 0; slot < args.size(); ++slot) {
            if ((skipFire && slot == 0) || (sharedEnable && slot == (latch ? 0 : 1))) {
                row.names.emplace_back();
                continue;
            }
            auto name = value(args[slot]);
            if (const auto cell = storageCell(name)) {
                row.names.push_back(cell->pool + "[row[" + number(slot) + "]]");
                row.indices[slot] = cell->index;
            } else {
                row.names.push_back(std::move(name));
            }
        }
        row.body = write(op, nba, row.names, {}, sharedEnable, direct(index));
        return row;
    };
    const auto noinline = [](std::string body) {
        // Captures reference existing storage, including automatic variables.
        return "([&]() __attribute__((noinline)) {\n" + body + "})();\n";
    };
    std::vector<Statement> statements;
    const auto appendBatch = [&](std::span<const OperationId> batch, std::string body) {
        statements.push_back({batch.front(), noinline(std::move(body)),
                              {batch.begin() + 1, batch.end()}});
    };
    std::size_t irregularBegin = 0;
    const auto flushIrregular = [&](std::size_t end) {
        while (irregularBegin < end) {
            const auto count = std::min(maxFunctionOps, end - irregularBegin);
            const auto batch = operations.subspan(irregularBegin, count);
            std::string body;
            for (std::size_t j = 0; j < count; ++j)
                body += write(batch[j], nba, {}, {}, sharedEnable, direct(irregularBegin + j));
            appendBatch(batch, std::move(body));
            irregularBegin += count;
        }
    };
    // An enclosing enable splits otherwise regular tables into shorter runs.
    const std::size_t minRows = sharedEnable ? 2 : 8;
    for (std::size_t begin = 0; begin < operations.size();) {
        std::vector<Row> rows;
        rows.push_back(plan(begin));
        std::size_t end = begin + 1;
        for (; end < operations.size(); ++end) {
            auto next = plan(end);
            if (next.names != rows.front().names || next.body != rows.front().body) break;
            rows.push_back(std::move(next));
        }
        if (rows.size() >= minRows) {
            flushIrregular(begin);
            // Hoist invariant slots out of the table. Other slots read the
            // indicated typed storage cells in the original write order.
            std::vector<std::size_t> columns;
            auto names = rows.front().names;
            const auto args = graph_.opOperands(operations[begin]);
            for (std::size_t slot = 0; slot < names.size(); ++slot) {
                if (names[slot].empty()) continue; // The node or enclosing group handles this predicate.
                const auto first = rows.front().indices[slot];
                if (std::ranges::all_of(rows, [&](const Row& row) { return row.indices[slot] == first; })) {
                    names[slot] = value(args[slot]);
                } else {
                    const auto cell = storageCell(value(args[slot]));
                    names[slot] = cell->pool + "[row[" + number(columns.size()) + "]]";
                    columns.push_back(slot);
                }
            }
            std::string body;
            if (columns.empty()) {
                body = "for (std::size_t repeat = 0; repeat < " + number(rows.size()) + "; ++repeat) {\n";
            } else {
                body = "static constexpr std::size_t write_rows[][" + number(columns.size()) + "] = {\n";
                for (const auto& row : rows) {
                    body += "{";
                    for (const auto col : columns) body += number(row.indices[col]) + ",";
                    body += "},\n";
                }
                body += "};\nfor (const auto& row : write_rows) {\n";
            }
            body += write(operations[begin], nba, names, {}, sharedEnable, direct(begin)) + "}\n";
            appendBatch(operations.subspan(begin, rows.size()), std::move(body));
            irregularBegin = end;
        }
        begin = end;
    }
    flushIrregular(operations.size());
    return statements;
}

std::string sampleEpoch(OperationId op) {
    return "f54_sample_" + number(op.index);
}

std::string initialSite(OperationId op) {
    return "f54_initial_" + number(op.index);
}

std::string edgeHistory(OperationId op) {
    return "f54_edge_history_" + number(op.index);
}

std::string fixedName(OperationId op, Phase phase) {
    const auto prefix = phase == Phase::Compute ? "c" : phase == Phase::Event ? "e" : "o";
    return std::string("f54_fixed_") + prefix + "_" + number(op.index);
}

std::string Lowering::systemFunction(OperationId op, ValueId result) const {
    const auto args = graph_.opOperands(op);
    auto name = readAttribute<std::string>(graph_, op, "name").value();
    if (name.starts_with('$')) name.erase(0, 1);
    const auto a = [&](std::size_t i) { return value(args[i]); };
    const auto effect = grh::systemFunctionEffect(graph_, op);
    std::string body;
    if (name == "clog2" || name == "countones" || name == "onehot" || name == "onehot0") {
        body = "{\nauto bits = " + a(0) + ";\n";
        if (name == "clog2") {
            body += "std::uint32_t count = 0;\n"
                    "if (bits != 0) --bits;\n"
                    "while (bits != 0) { ++count; bits >>= 1; }\n";
        } else {
            body += "std::uint32_t count = 0;\n"
                    "while (bits != 0) { ++count; bits &= bits - 1; }\n";
        }
        const std::string resultExpr = name == "onehot" ? "(count == 1)" :
                                       name == "onehot0" ? "(count <= 1)" : "count";
        body += publish(result, resultExpr) + "}\n";
    } else if (name == "isunknown") body = publish(result, "0");
    else if (name == "bits") body = publish(result, number(graph_.valueWidth(args[0])));
    else if (name == "signed" || name == "unsigned") body = publish(result, a(0));
    else if (name == "time") body = publish(result, "runtime_.evaluationCount()");
    else if (name == "realtime") body = publish(result, "static_cast<double>(runtime_.evaluationCount())");
    else if (name == "urandom" || name == "random") body = publish(result, "runtime_.random()");
    else if (name == "fopen") body = publish(result, "runtime_.open(" + a(0) +
        (args.size() > 1 ? ", " + a(1) : "") + ")");
    else throw std::invalid_argument("Unsupported stage-three system function $" + name);
    if (effect != "sample") return body;
    const auto epoch = sampleEpoch(op);
    return guarded(epoch + " != runtime_.evaluationCount()",
        epoch + " = runtime_.evaluationCount();\n" + body);
}

std::string Lowering::taskArgumentTable(std::span<const ValueId> args,
                                        const std::optional<std::string>& format,
                                        std::string_view name, bool monitor) const {
    // The pool bases are the only addresses collected at the call site.
    // Scalar local values can also be represented as a one-element pool.
    std::vector<std::string> bases;
    std::unordered_map<std::string, std::size_t> baseIndices;
    std::string rows;
    const auto addRow = [&](std::string base, std::string_view index, int32_t width,
                            bool isSigned, std::string_view load) {
        const auto [entry, inserted] = baseIndices.try_emplace(base, bases.size());
        if (inserted) bases.push_back(std::move(base));
        rows += "    {" + number(entry->second) + ", " + std::string(index) + ", " +
            number(width) + ", " + (isSigned ? "true" : "false") + ", " + std::string(load) + "},\n";
    };
    std::string code = "{\n";
    if (format) {
        code += "static constexpr auto task_format = " + stringView(*format) + ";\n";
        addRow("&task_format", "0", 0, false, "f54_runtime::loadStringArgument<std::string_view>");
    }
    for (const auto id : args) {
        const auto source = value(id);
        const auto type = graph_.valueLogicalType(id);
        std::string base = "&" + source;
        std::string_view index = "0";
        // Storage::add names cells of a typed std::array by constant index.
        if (source.starts_with("f54_storage_")) {
            const auto bracket = source.find('[');
            if (bracket == std::string::npos || !source.ends_with(']'))
                throw std::logic_error("Malformed stage-three storage name");
            base = source.substr(0, bracket) + ".data()";
            index = std::string_view(source).substr(bracket + 1, source.size() - bracket - 2);
        }
        if (type.kind == ValueType::Logic) {
            addRow(std::move(base), index, type.width, type.isSigned,
                   "f54_runtime::loadBitArgument<" + privateType(type) + ">");
        } else if (type.kind == ValueType::String) {
            addRow(std::move(base), index, 0, false, "f54_runtime::loadStringArgument<std::string>");
        } else {
            addRow(std::move(base), index, 0, false, "f54_runtime::loadRealArgument");
        }
    }
    code += "static constexpr f54_runtime::ArgumentSource task_sources[] = {\n" + rows + "};\n";
    code += "const void* const task_bases[] = {";
    for (std::size_t i = 0; i < bases.size(); ++i) {
        if (i) code += ", ";
        code += bases[i];
    }
    code += "};\n";
    const auto count = number(args.size() + format.has_value());
    code += "f54_runtime::Argument task_values[" + count + "];\n"
        "f54_runtime::collectArguments(task_values, task_bases, task_sources, " + count + ");\n"
        "runtime_." + std::string(monitor ? "showMonitorArguments" : "taskArguments") +
        "(" + quoteCpp(name) + ", task_values);\n}\n";
    return code;
}

std::string Lowering::systemTask(OperationId op, const Lowering& output) const {
    const auto args = graph_.opOperands(op);
    auto name = readAttribute<std::string>(graph_, op, "name").value();
    if (name.starts_with('$')) name.erase(0, 1);
    const auto process = readAttribute<std::string>(graph_, op, "procKind").value();
    constexpr std::string_view supported[] = {
        "display", "write", "strobe", "monitor", "fdisplay", "fwrite", "fstrobe", "fmonitor",
        "info", "warning", "error", "fatal", "finish", "stop", "fclose", "monitoroff", "monitoron"
    };
    if (process == "final" || std::ranges::find(supported, name) == std::end(supported))
        throw std::invalid_argument("Unsupported stage-three system task $" + name);
    const bool monitor = name == "monitor" || name == "fmonitor";
    const bool strobe = name == "strobe" || name == "fstrobe";
    const auto& scope = (monitor || strobe) ? output : *this;
    const auto format = readAttribute<std::string>(graph_, op, sim::kLiteralFormat);
    const auto taskArgs = args.subspan(2);
    constexpr std::size_t tableThreshold = 128;
    std::string call;
    if (taskArgs.size() + format.has_value() >= tableThreshold) {
        call = scope.taskArgumentTable(taskArgs, format, name, monitor);
    } else {
        std::string arguments;
        if (format) arguments = "f54_runtime::arg(" + stringView(*format) + ")";
        for (const auto arg : taskArgs) {
            if (!arguments.empty()) arguments += ", ";
            arguments += scope.argument(arg);
        }
        call = "runtime_." + std::string(monitor ? "showMonitor" : "task") +
            "(" + quoteCpp(name) + ", {" + arguments + "});\n";
    }
    std::string body = call;
    if (monitor || strobe) {
        const auto function = monitor ? "monitor" : "strobe";
        body = "runtime_." + std::string(function) + "([this] {\n" + call + "});\n";
    }
    auto guard = condition(value(args[1]));
    if (process == "initial") {
        const auto once = initialSite(op);
        guard += " && !" + once;
        body = once + " = true;\n" + body;
    } else body += rearm();
    return guarded(guard, body);
}

std::pair<std::string, std::string> Lowering::dpi(OperationId op) const {
    const auto imported = graph_.findOperation(readAttribute<std::string>(graph_, op, "targetImportSymbol").value());
    const auto directions = readAttribute<std::vector<std::string>>(graph_, imported, "argsDirection").value();
    const auto widths = readAttribute<std::vector<int64_t>>(graph_, imported, "argsWidth").value();
    const auto signs = readAttribute<std::vector<bool>>(graph_, imported, "argsSigned").value();
    auto kinds = readAttribute<std::vector<std::string>>(graph_, imported, "argsType").value_or(std::vector<std::string>{});
    if (kinds.empty()) kinds.resize(directions.size(), "logic");
    const auto returned = readAttribute<bool>(graph_, imported, "hasReturn").value_or(false);
    const auto args = graph_.opOperands(op);
    const auto results = graph_.opResults(op);
    const auto symbol = identifier(graph_.getOperation(imported).symbolText());
    // The frozen difftest bridge declares these SV integer imports as
    // unsigned C types. Their bit widths and directions agree with the RTL.
    const bool unsignedHost = symbol.starts_with("v_difftest_") ||
        symbol == "difftest_ram_read" || symbol == "difftest_ram_write" ||
        symbol == "sd_setaddr" || symbol == "sd_read";
    const auto typeName = [unsignedHost](LogicalType type, std::string_view kind) {
        if (type.kind == ValueType::Logic) {
            if (type.width == 1) return std::string("std::uint8_t");
            if (unsignedHost) type.isSigned = false;
        }
        if (type.kind == ValueType::String) return std::string("const char*");
        if (kind == "shortreal") return std::string("float");
        return portableScalarType(type);
    };
    const auto convert = [&](ValueId id, const LogicalType& type, const std::string& base) {
        auto expr = value(id);
        if (type.kind == ValueType::Logic && type.isSigned && !unsignedHost)
            expr = signedValue(expr, type.width);
        if (type.kind == ValueType::String) return expr + ".c_str()";
        return cast(base, expr);
    };
    std::string returnType = "void";
    if (returned) {
        const auto kind = readAttribute<std::string>(graph_, imported, "returnType").value_or("logic");
        const auto type = graph_.valueLogicalType(results[0]);
        if (type.kind == ValueType::Logic && type.width > 64)
            throw std::invalid_argument("DPI packed vectors require output arguments");
        returnType = typeName(type, kind);
    }
    std::string declaration = "extern \"C\" " +
        returnType + " " + symbol + "(";
    std::string call = "::" + symbol + "(";
    std::string body;
    std::string publishResults;
    std::size_t read = 2;
    std::size_t readInout = 2 + std::ranges::count(directions, "input");
    std::size_t write = returned;
    std::size_t writeInout = returned + std::ranges::count(directions, "output");
    for (std::size_t slot = 0; slot < directions.size(); ++slot) {
        if (slot) {
            declaration += ", ";
            call += ", ";
        }
        const LogicalType type{sim::parseDpiValueType(kinds[slot]).value(), static_cast<int32_t>(widths[slot]),
                               signs[slot], LogicDomain::TwoState, {}};
        const auto local = "arg_" + number(slot);
        const bool input = directions[slot] == "input";
        const bool inout = directions[slot] == "inout";
        const auto source = input ? args[read++] : inout ? args[readInout++] : ValueId{};
        const auto result = input ? ValueId{} : results[inout ? writeInout++ : write++];
        const auto& kind = kinds[slot];
        const bool packed = !unsignedHost && type.kind == ValueType::Logic && type.width > 1 &&
            (kind == "bit" || (kind == "logic" && type.width > 64));
        if (packed) {
            const auto word = kind == "bit" ? "std::uint32_t" : "struct t_vpi_vecval";
            if (input) declaration += "const ";
            declaration += std::string(word) + "*";
            body += "std::array<" + std::string(word) + ", " +
                number((static_cast<std::uint64_t>(type.width) + 31) / 32) + "> " + local + "{};\n";
            if (source) body += "f54_runtime::dpiPack(" + local + ", " + value(source) + ");\n";
            if (result) publishResults += publish(result, "f54_runtime::dpiUnpack<" +
                privateType(type) + ">(" + local + ")");
            call += local + ".data()";
        } else {
            const auto base = typeName(type, kind);
            declaration += base;
            if (!input) declaration += "*";
            const auto init = source ? convert(source, type, base) : std::string{};
            body += base + " " + local + "{" + init + "};\n";
            call += input ? local : "&" + local;
            if (result) publishResults += publish(result,
                type.kind == ValueType::String ? "(" + local + " ? " + local + " : \"\")" : local);
        }
    }
    declaration += ");";
    call += ")";
    if (returned) {
        body += "const auto return_value = " + call + ";\n";
        body += publish(results[0], "return_value");
    } else body += call + ";\n";
    body += publishResults + rearm();
    auto guard = condition(value(args[1]));
    if (readAttribute<std::string>(graph_, op, "procKind") == "initial") {
        guard += " && !" + initialSite(op);
        body = initialSite(op) + " = true;\n" + body;
    }
    return {std::move(declaration), guarded(guard, body)};
}

Statement Lowering::make(OperationId op, bool nba, const partition::LocalMember* local) const {
    try {
        const auto kind = graph_.opKind(op);
        if (partition::isWrite(kind)) return {op, write(op, nba, {}, {}, false, local && local->directArrayWrite)};
        const auto results = graph_.opResults(op);
        if (results.size() != 1)
            throw std::invalid_argument("Expected one result for " + std::string(toString(kind)));
        const auto result = results.front();
        if (kind == sim::op::systemFunction) return {op, systemFunction(op, result)};
        if (kind == sim::op::edgeDetect) {
            const auto current = value(graph_.opOperands(op).front());
            const auto history = edgeHistory(op);
            const auto mode = readAttribute<std::string>(graph_, op, "edge").value();
            auto pulse = history + " != current";
            if (mode == "posedge") pulse = "!" + history + " && current";
            else if (mode == "negedge") pulse = history + " && !current";
            return {op, "{\nconst bool current = " + condition(current) + ";\n" +
                publish(result, pulse) + history + " = current;\n}\n"};
        }
        return {op, pure(op, result, local)};
    } catch (const std::exception& error) {
        throw std::invalid_argument(graph_.operationDisplayName(op) + ": " + error.what());
    }
}

void addField(Shape& shape, const std::string& type, const std::string& name) {
    shape.members.push_back(type + " " + name + "{};");
    shape.initialize.push_back({{}, name + " = {};\n"});
}

void requireTwoState(const LogicalType& type, std::string_view where) {
    if (type.kind == ValueType::Logic && type.domain == LogicDomain::FourState)
        throw std::invalid_argument("Four-state Logic is unsupported by event-staged at " + std::string(where));
}

void addState(Shape& shape, const Graph& graph, OperationId op, const StateShape& state) {
    const auto name = graph.operationDisplayName(op);
    requireTwoState(state.type, name);
    const auto leaf = leafType(state.type);
    const bool scalar = state.type.shape.empty();
    const auto rows = scalar ? 1 : state.type.width / leaf.width;
    const auto elementType = privateType(leaf);
    // State storage is allocated in typed pools. Declaration identity remains in
    // the state dump and initialization records.
    for (const auto& init : grh::stateInitSpec(graph, op)) {
        const auto first = init.start.value_or(0);
        const auto count = init.count.value_or(rows - first);
        if (first > rows || count > rows - first)
            throw std::invalid_argument(name + ": initializer extends past the declared state");
        const auto cell = scalar ? state.member : state.member + "[i]";
        auto expr = std::string{};
        std::string prefix;
        std::string code;
        switch (init.kind) {
        case grh::InitKind::Constant: {
            code = state.member + " = " + clean(literal(init.value, state.type), state.type) + ";\n";
            break;
        }
        case grh::InitKind::Readmem:
            if (count != 0) {
                code = "f54_runtime::readmem(" + state.member + ".data(), " + state.member + ".size(), " +
                    quoteCpp(init.file) + ", " + (init.format == "hex" ? "16" : "2") + ", 0, " +
                    number(first) + ", " + number(first + count - 1) + ");\n";
                code += "for (auto& cell : " + state.member + ") cell = " + clean("cell", leaf) + ";\n";
            }
            break;
        case grh::InitKind::Fill:
        case grh::InitKind::Random: {
            const bool random = init.random || init.kind == grh::InitKind::Random;
            if (init.seed)
                prefix = "std::uint64_t rng = " + hexWord(static_cast<uint64_t>(*init.seed)) + ";\n";
            if (random) {
                const auto generator = init.seed ? "f54_runtime::nextRandom(rng)" : "runtime_.random()";
                if (leaf.width > 64) {
                    expr = "{\n" + elementType + " bits = 0;\n"
                        "for (unsigned shift = 0; shift < " + number(leaf.width) + "; shift += 64) bits |= " +
                        cast(elementType, generator) + " << shift;\n" + cell + " = bits;\n}\n";
                } else expr = cell + " = " + clean(generator, leaf) + ";\n";
            } else expr = cell + " = " + clean(literal(init.value, leaf), leaf) + ";\n";
            if (scalar) code = "{\n" + prefix + expr + "}\n";
            else code = "{\n" + prefix + "for (std::size_t i = " + number(first) + "; i < " +
                number(first + count) + "; ++i) {\n" + expr + "}\n}\n";
            break;
        }
        }
        if (!code.empty()) shape.initialize.push_back({op, std::move(code)});
    }
    const auto dump = scalar
        ? "f54_runtime::dump(stream, " + quoteCpp(name) + ", " +
            displayArgument(state.member, state.type) + ");\n"
        : "f54_runtime::dumpArray(stream, " + quoteCpp(name) + ", " + state.member + ", " +
            number(leaf.width) + ");\n";
    shape.dumpState.push_back({op, std::move(dump)});
}

void addScopedValues(Shape& shape, const Graph& graph, std::span<const OperationId> operations,
                     std::string_view prefix, ValueNames& names) {
    for (const auto op : operations) {
        for (const auto id : graph.opResults(op)) {
            auto name = std::string(prefix) + number(id.index);
            if (names.emplace(id, name).second)
                addField(shape, privateType(graph.valueLogicalType(id)), name);
        }
    }
}

void addConeFields(Storage& storage, const Graph& graph, std::span<const OperationId> operations,
                   const ValueSet& externallyRead, const Boundaries& boundaries,
                   std::size_t blockSize, ValueNames& names, const ElementWidths& elements)
{
    OperationPositions positions;
    positions.reserve(operations.size());
    for (std::size_t i = 0; i < operations.size(); ++i)
        positions.emplace(operations[i], i / blockSize);
    for (std::size_t i = 0; i < operations.size(); ++i) {
        const auto block = i / blockSize;
        for (const auto value : graph.opResults(operations[i])) {
            bool persist = externallyRead.contains(value) || boundaries.contains(value);
            if (!persist) {
                for (const auto& user : graph.valueUsers(value)) {
                    const auto found = positions.find(user.operation);
                    if (found != positions.end() && found->second != block) {
                        persist = true;
                        break;
                    }
                }
            }
            if (persist && !names.contains(value))
                names.emplace(value, storage.add(privateType(storageType(graph, value, &elements))));
        }
    }
}

ValueNames localValues(const Graph& graph, std::span<const OperationId> operations,
                       const ValueNames& persistent, std::string_view prefix,
                       std::vector<Statement>& statements, const ElementWidths& elements,
                       const ValueSet& deferred = {}, const partition::LocalNode* local = nullptr,
                       std::size_t* removedDeclarations = nullptr)
{
    ValueNames names;
    for (std::size_t i = 0; i < operations.size(); ++i) {
        const auto operation = operations[i];
        for (const auto value : graph.opResults(operation)) {
            if (persistent.contains(value)) continue;
            if (local && local->members[i].omit) {
                *removedDeclarations += !deferred.contains(value);
                continue;
            }
            auto name = std::string(prefix) + number(value.index);
            if (!deferred.contains(value))
                statements.push_back({{}, privateType(storageType(graph, value, &elements)) + " " + name + "{};\n"});
            names.emplace(value, std::move(name));
        }
    }
    return names;
}

std::string inputCode(const std::string& port, const std::string& destination,
                      const LogicalType& type, std::string notify,
                      const OutputPublication* publication = nullptr) {
    if (type.shape.empty()) {
        auto body = destination + " = next;\n";
        if (publication) body += publishOutputs(*publication, "next", type);
        return "{\nconst auto next = " + clean(port, type) + ";\n" +
            guarded("next != " + destination, body + notify) + "}\n";
    }
    const auto width = type.leafWidth();
    const auto cell = destination + "[i]";
    const auto copy = publication && !publication->direct.empty()
        ? guarded(cell + " != next", cell + " = next;\ninput_changed = true;\n")
        : "input_changed |= " + cell + " != next;\n" + cell + " = next;\n";
    return "{\nbool input_changed = false;\n"
        "for (std::size_t i = 0; i < " + number(type.width / width) + "; ++i) {\n" +
        "const auto next = " + clean(portCell(port, type.shape, "i"), width) + ";\n" +
        copy + "}\n" +
        guarded("input_changed", (publication ? publishOutputs(*publication, destination, type) : std::string{}) +
                                 notify) + "}\n";
}

std::string outputCode(const std::string& port, const std::string& source, const LogicalType& type) {
    if (type.shape.empty()) {
        const auto expr = type.kind == ValueType::Logic && type.isSigned && type.width <= 64
            ? signedValue(source, type.width) : source;
        return port + " = " + cast(portableScalarType(type), expr) + ";\n";
    }
    const auto width = type.leafWidth();
    const auto bits = clean(source + "[i]", width);
    const auto expr = type.isSigned && width <= 64 ? signedValue(bits, width) : bits;
    return "for (std::size_t i = 0; i < " + number(type.width / width) + "; ++i) {\n" +
        portCell(port, type.shape, "i") + " = " + cast(portableScalarType(type), expr) + ";\n}\n";
}

bool externallyObservesOutputs(const Graph& graph, OperationId op) {
    const auto kind = graph.opKind(op);
    if (kind == sim::op::dpicCall) return true;
    if (kind != sim::op::systemTask) return false;
    const auto name = readAttribute<std::string>(graph, op, "name").value_or("");
    auto task = std::string_view(name);
    if (task.starts_with('$')) task.remove_prefix(1);
    return task == "finish" || task == "stop" || task == "fatal";
}

void lowerDeferredOutputs(Shape& shape, const Graph& graph, const Lowering& output,
                          const OutputPublications& publications, std::size_t count) {
    const auto words = (count + activityWordBits - 1) / activityWordBits;
    if (!words) return;
    addField(shape, "std::array<std::uint64_t, " + number(words) + ">", "f54_output_dirty_");
    std::vector<ValueId> ordered(count);
    for (const auto& [value, publication] : publications) ordered[publication.dirty] = value;
    const bool provenance = core::detail::firrtlProvenanceEnabled();
    for (std::size_t word = 0; word < words; ++word) {
        Statement statement{{}, "{\nauto dirty = std::exchange(f54_output_dirty_[" + number(word) + "], 0);\n"
            "while (dirty) {\nswitch (std::countr_zero(dirty)) {\n"};
        auto& code = statement.code;
        std::size_t line = 4;
        const auto begin = word * activityWordBits;
        const auto end = std::min(begin + activityWordBits, count);
        for (auto i = begin; i < end; ++i) {
            const auto value = ordered[i];
            code += "case " + number(i - begin) + ":\n";
            const auto mirror = mirrorOutputs(publications.at(value), output.value(value), graph.valueLogicalType(value));
            if (provenance && !mirror.empty()) {
                statement.valueSites.push_back({line + 1, value});
                line += std::ranges::count(mirror, '\n');
                statement.valueSites.push_back({line + 1, {}});
            }
            code += mirror;
            code += "break;\n";
            line += 2;
        }
        code += "}\ndirty &= dirty - 1;\n}\n}\n";
        shape.afterOutput.push_back(std::move(statement));
    }
}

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
    std::size_t groupedWrites = 0;
    ReadShapeStats reads;
    std::vector<int64_t> writeGroupIds;
};

// Mark references as they are lowered so segmentation can find the exact
// live values, including the operands introduced by local rewrites.
class SegmentLocals {
public:
    std::string add(std::string type, std::string name) {
        const auto slot = values_.size();
        values_.push_back({std::move(type), std::move(name)});
        return "\x1f" + number(slot) + "\x1f";
    }

    struct Value {
        std::string type;
        std::string name;
        std::size_t first = partition::noNode;
        bool shared = false;
    };

    void visit(std::string_view code, const auto& reference) {
        constexpr char marker = '\x1f';
        for (std::size_t offset = 0; (offset = code.find(marker, offset)) != std::string_view::npos;) {
            const auto end = code.find(marker, offset + 1);
            if (end == std::string_view::npos) break;
            std::size_t index;
            const auto parsed = std::from_chars(code.data() + offset + 1, code.data() + end, index);
            if (parsed.ec == std::errc{} && parsed.ptr == code.data() + end && index < values_.size())
                reference(offset, end + 1, values_[index]);
            offset = end + 1;
        }
    }

    void finish(std::vector<Statement>& statements, std::vector<std::size_t> ends,
                Shape::NodeSegments& segments) {
        std::vector<std::string> declarations(ends.size());
        std::size_t begin = 0;
        for (std::size_t segment = 0; segment < ends.size(); ++segment) {
            for (; begin < ends[segment]; ++begin) {
                visit(statements[begin].code, [&](auto, auto, Value& value) {
                    if (value.first == partition::noNode) value.first = segment;
                    else value.shared |= value.first != segment;
                });
            }
        }
        for (const auto& value : values_) {
            if (value.first == partition::noNode) continue;
            const auto declaration = value.type + " " + value.name;
            if (value.shared) segments.fields.push_back(declaration + ";");
            else declarations[value.first] += declaration + "{};\n";
        }
        for (auto& statement : statements) {
            std::string code;
            std::size_t copied = 0;
            visit(statement.code, [&](std::size_t offset, std::size_t end, const Value& value) {
                code.append(statement.code, copied, offset - copied);
                if (value.shared) code += "frame.";
                code += value.name;
                copied = end;
            });
            if (copied != 0) statement.code = code + statement.code.substr(copied);
        }
        begin = 0;
        for (std::size_t segment = 0; segment < ends.size(); ++segment) {
            statements[begin].code.insert(0, declarations[segment]);
            begin = ends[segment];
        }
        if (ends.size() > 1 || !segments.fields.empty()) segments.ends = std::move(ends);
    }

private:
    std::vector<Value> values_;
};

ValueNames segmentValues(const Graph& graph, std::span<const OperationId> operations,
                         const ValueNames& persistent, const ElementWidths& elements,
                         const partition::GuardedWrites& guards, const partition::LocalNode* local, SegmentLocals& slots)
{
    ValueSet privateWrites;
    for (const auto& [write, producers] : guards.producers)
        for (const auto member : producers)
            privateWrites.insert(graph.opResults(operations[member]).front());
    ValueNames names;
    for (std::size_t i = 0; i < operations.size(); ++i) {
        if (local && local->members[i].omit) continue;
        for (const auto value : graph.opResults(operations[i])) {
            if (persistent.contains(value)) continue;
            auto name = "f54_l_" + number(value.index);
            if (!privateWrites.contains(value))
                name = slots.add(privateType(storageType(graph, value, &elements)), std::move(name));
            names.emplace(value, std::move(name));
        }
    }
    return names;
}

std::optional<int64_t> writeGroupId(const Graph& graph, OperationId op) {
    if (!partition::isWrite(graph.opKind(op))) return std::nullopt;
    return readAttribute<int64_t>(graph, op, simplify::writeGroupAttr);
}

} // namespace

partition::GuardedWrites planGuardedWrites(const Graph& graph, const partition::Node& node,
                               const partition::LocalValues& persistent) {
    partition::GuardedWrites plan;
    if (node.kind != partition::NodeKind::Write) return plan;
    OperationPositions positions;
    positions.reserve(node.members.size());
    for (std::size_t i = 0; i < node.members.size(); ++i)
        positions.emplace(node.members[i], i);

    std::vector<std::size_t> runForMember;
    for (std::size_t i = 0; i < node.members.size();) {
        const auto begin = i++;
        const auto id = writeGroupId(graph, node.members[begin]);
        if (!id) continue;
        const auto enable = writeEnable(graph, node.members[begin]);
        while (i < node.members.size() && writeGroupId(graph, node.members[i]) == id &&
               writeEnable(graph, node.members[i]) == enable)
            ++i;
        if (i - begin < 2) continue;
        if (runForMember.empty()) runForMember.resize(node.members.size(), partition::noNode);
        std::fill(runForMember.begin() + begin, runForMember.begin() + i, plan.runs.size());
        plan.runs.push_back({begin, i, *id, enable, {}});
    }

    if (!plan.runs.empty()) {
        std::unordered_map<OperationId, std::size_t, OperationIdHash> firstWrites;
        for (std::size_t i = 0; i < node.members.size(); ++i) {
            const auto op = node.members[i];
            if (partition::isWrite(graph.opKind(op)))
                firstWrites.try_emplace(partition::stateDeclaration(graph, op), i);
        }
        // Propagate ownership backwards through the local data cone. A value
        // is eligible only when every use is already inside the same guard.
        for (std::size_t i = node.members.size(); i-- > 0;) {
            if (runForMember[i] != partition::noNode) continue;
            const auto op = node.members[i];
            const auto kind = graph.opKind(op);
            const auto results = graph.opResults(op);
            if (results.size() != 1 || persistent.contains(results.front()) || kind == simplify::fixedPoint)
                continue;
            const auto value = results.front();
            auto run = partition::noNode;
            bool privateToRun = true;
            const auto users = graph.valueUsers(value);
            for (const auto& use : users) {
                const auto user = positions.find(use.operation);
                if (user == positions.end()) {
                    privateToRun = false;
                    break;
                }
                const auto useRun = runForMember[user->second];
                if (user->second <= i || useRun == partition::noNode ||
                    (run != partition::noNode && useRun != run) || value == plan.runs[useRun].enable) {
                    privateToRun = false;
                    break;
                }
                run = useRun;
            }
            if (!privateToRun || run == partition::noNode) continue;
            if (partition::isRead(kind)) {
                // Reads inside the guard must still see the round-entry
                // state. Any earlier write in this node forbids the move.
                const auto state = partition::stateDeclaration(graph, op);
                const auto first = firstWrites.find(state);
                if (first != firstWrites.end() && first->second < plan.runs[run].begin) continue;
            } else if (operationEffect(graph, op) != OpEffect::Pure) {
                continue;
            }
            runForMember[i] = run;
            plan.runs[run].producers.push_back(i);
            plan.deferred.insert(value);
        }
        for (auto& run : plan.runs) std::ranges::reverse(run.producers);
    }

    for (std::size_t i = 0; i < node.members.size(); ++i) {
        const auto write = node.members[i];
        if (!partition::isWrite(graph.opKind(write)) ||
            (!runForMember.empty() && runForMember[i] != partition::noNode)) continue;
        auto consumer = write;
        auto slot = dataOperand(graph, write);
        auto candidate = graph.opOperands(write)[slot];
        std::vector<std::size_t> producers;
        while (graph.valueWidth(candidate) >= 128 && !persistent.contains(candidate)) {
            const auto users = graph.valueUsers(candidate);
            const auto def = graph.valueDef(candidate);
            if (users.size() != 1 || users.front().operation != consumer ||
                users.front().operandIndex != slot || !positions.contains(def) ||
                positions.at(def) >= positions.at(consumer))
                break;
            const auto kind = graph.opKind(def);
            if (kind != grh::op::assign && kind != grh::op::concat &&
                kind != grh::op::arrayCreate && kind != grh::op::combArrayUpdate &&
                kind != grh::op::replicate && kind != grh::op::mux)
                break;
            // These pure producers consume already sampled values. In
            // particular, their state reads stay in the original position.
            producers.push_back(positions.at(def));
            plan.deferred.insert(candidate);
            if (kind != grh::op::assign) break;
            consumer = def;
            slot = 0;
            candidate = graph.opOperands(def).front();
        }
        if (!producers.empty()) {
            std::ranges::reverse(producers);
            plan.producers.emplace(write, std::move(producers));
        }
    }
    return plan;
}

namespace {

bool addAssembly(OperationShape& result, const Graph& graph, const Lowering& lowering,
                 OperationId op, const std::string& prefix) {
    const auto member = prefix + "_assembly_" + number(op.index);
    auto assembly = lowering.assembly(op, member);
    if (!assembly) return false;
    const auto publish = lowering.publish(graph.opResults(op).front(), member);
    auto code = "{\n" + assembly->type + " " + member + " = " + assembly->initial + ";\n";
    for (const auto& step : assembly->steps) code += step;
    result.statements.push_back({op, code + publish + "}\n"});
    return true;
}

OperationShape makeOperation(const Design& design, const Graph& graph, const Lowering& lowering,
                             const Lowering& output, OperationId op, Phase phase, bool nba = false,
                             const partition::LocalMember* local = nullptr) {
    OperationShape result;
    const auto kind = graph.opKind(op);
    const std::string prefix = phase == Phase::Compute ? "f54_c" : phase == Phase::Event ? "f54_e" : "f54_o";
    if ((!local || (!local->replacement && local->expression < 0)) &&
        addAssembly(result, graph, lowering, op, prefix)) return result;
    if (kind == simplify::fixedPoint) {
        const auto bodyName = readAttribute<std::string>(graph, op, "bodyGraph").value();
        const auto* bodyGraph = design.findGraph(bodyName);
        if (!bodyGraph)
            throw std::invalid_argument("Missing fixed-point body " + bodyName);
        const auto name = fixedName(op, phase);
        Shape bodyShape;
        ValueNames names;
        const auto args = graph.opOperands(op);
        const auto inputs = bodyGraph->inputPorts();
        for (std::size_t slot = 0; slot < inputs.size(); ++slot) {
            const auto input = inputs[slot].value;
            const auto type = bodyGraph->valueLogicalType(input);
            auto member = name + "_v_" + number(input.index);
            requireTwoState(type, bodyGraph->valueDisplayName(input));
            names.emplace(input, member);
            addField(bodyShape, privateType(type), member);
            result.statements.push_back({op, member + " = " + lowering.value(args[slot]) + ";\n"});
        }
        for (const auto id : bodyGraph->values())
            requireTwoState(bodyGraph->valueLogicalType(id), bodyGraph->valueDisplayName(id));

        const auto operations = bodyGraph->operations();
        addScopedValues(bodyShape, *bodyGraph, operations, name + "_v_", names);
        const States noStates;
        const Boundaries noBoundaries;
        const ActivityPlan noActivity;
        const Lowering body(*bodyGraph, Phase::FixedPoint, names, names, noStates, noBoundaries, noActivity);
        FixedPointShape fixed{op, name, quoteCpp(graph.operationDisplayName(op) + " (" + bodyName + ")"), {}};
        for (const auto member : operations) {
            OperationShape fragments;
            if (!addAssembly(fragments, *bodyGraph, body, member, name)) {
                fixed.body.push_back(body.make(member));
                continue;
            }
            for (auto& field : fragments.members) bodyShape.members.push_back(std::move(field));
            for (auto& step : fragments.statements) fixed.body.push_back(std::move(step));
        }
        result.statements.push_back({op, name + "();\n"});
        const auto outputs = bodyGraph->outputPorts();
        const auto results = graph.opResults(op);
        for (std::size_t slot = 0; slot < outputs.size(); ++slot)
            result.statements.push_back({op, lowering.publish(results[slot], body.value(outputs[slot].value))});
        result.members = std::move(bodyShape.members);
        result.initialize = std::move(bodyShape.initialize);
        result.fixedPoints.push_back(std::move(fixed));
    } else if (kind == sim::op::systemTask || kind == sim::op::dpicCall) {
        if (readAttribute<std::string>(graph, op, "procKind") == "initial") {
            const auto site = initialSite(op);
            result.members.push_back("bool " + site + "{};");
            result.initialize.push_back({{}, site + " = false;\n"});
        }
        if (kind == sim::op::systemTask) result.statements.push_back({op, lowering.systemTask(op, output)});
        else {
            auto [declaration, body] = lowering.dpi(op);
            result.globalDeclaration = std::move(declaration);
            result.statements.push_back({op, std::move(body)});
        }
    } else {
        if (kind == sim::op::edgeDetect) {
            const auto history = edgeHistory(op);
            result.members.push_back("bool " + history + "{};");
            const auto text = readAttribute<std::string>(graph, op, "prevInit").value();
            const auto initial = parseBits(text, 1, false).getRawPtr()[0];
            result.initialize.push_back({{}, history + " = " + (initial ? "true" : "false") + ";\n"});
        } else if (kind == sim::op::systemFunction && grh::systemFunctionEffect(graph, op) == "sample") {
            const auto epoch = sampleEpoch(op);
            result.members.push_back("std::uint64_t " + epoch + "{};");
            result.initialize.push_back({{}, epoch + " = 0;\n"});
        }
        result.statements.push_back(lowering.make(op, nba, local));
    }
    return result;
}

void append(ShapeBatch& batch, OperationShape&& operation) {
    for (auto& member : operation.members) batch.members.push_back(std::move(member));
    for (auto& init : operation.initialize) batch.initialize.push_back(std::move(init));
    for (auto& fixed : operation.fixedPoints) batch.fixedPoints.push_back(std::move(fixed));
    if (!operation.globalDeclaration.empty())
        batch.declarations.push_back(std::move(operation.globalDeclaration));
    for (auto& statement : operation.statements) batch.statements.push_back(std::move(statement));
}

void finishBatch(Shape& shape, ShapeBatch& batch, std::unordered_set<std::string>& declarations) {
    shape.rewrites.guardedValues += batch.guardedValues;
    shape.rewrites.writeGroupRuns += batch.writeGroupIds.size();
    shape.rewrites.groupedWrites += batch.groupedWrites;
    auto& reads = shape.rewrites.reads;
    reads.directElementReads += batch.reads.directElementReads;
    reads.inlineRowReads += batch.reads.inlineRowReads;
    reads.borrowedRowReads += batch.reads.borrowedRowReads;
    reads.nativePack += batch.reads.nativePack;
    reads.nativeUnpack += batch.reads.nativeUnpack;
    reads.nativeArraySlices += batch.reads.nativeArraySlices;
    for (auto& member : batch.members) shape.members.push_back(std::move(member));
    for (auto& init : batch.initialize) shape.initialize.push_back(std::move(init));
    for (auto& fixed : batch.fixedPoints) shape.fixedPoints.push_back(std::move(fixed));
    for (auto& declaration : batch.declarations)
        if (declarations.emplace(declaration).second)
            shape.declarations.push_back(std::move(declaration));
}

void mergeCone(Shape& shape, std::vector<Statement>& statements, std::vector<std::size_t>& blockEnds,
               std::vector<ShapeBatch>& batches, std::unordered_set<std::string>& declarations) {
    std::size_t total = 0;
    for (const auto& batch : batches) total += batch.statements.size();
    statements.reserve(total);
    blockEnds.reserve(batches.size());
    for (auto& batch : batches) {
        finishBatch(shape, batch, declarations);
        for (auto& statement : batch.statements)
            statements.push_back(std::move(statement));
        blockEnds.push_back(statements.size());
        batch = {};
    }
}

std::string gate(const Graph& graph, const Lowering& event, const partition::Gate& detectors) {
    if (detectors.empty()) return "true";
    std::string predicate;
    for (const auto detector : detectors) {
        if (!predicate.empty()) predicate += " || ";
        predicate += condition(event.value(graph.opResults(detector).front()));
    }
    return predicate;
}

} // namespace

Shape buildShape(const Design& design, const Graph& graph, const partition::Schedule& schedule,
                 std::size_t threads, std::size_t maxFunctionOps, bool dynamicCounts,
                 const partition::LocalPlan* localPlan, bool preciseRoundContinuation,
                 bool activityWordRegisters, bool elidePerfCounters, bool segmentLargeSupernodes) {
    if (maxFunctionOps == 0) throw std::invalid_argument("F54 function operation limit must be positive");
    Shape shape;
    shape.activity = buildActivityPlan(graph, schedule, threads, preciseRoundContinuation);
    shape.activity.dynamicCounts = dynamicCounts;
    shape.activity.activityWordRegisters = activityWordRegisters && !dynamicCounts;
    shape.activity.perfCounters = !elidePerfCounters || dynamicCounts;
    const auto elements = ElementPlanner(graph).run();
    for (const auto& [value, width] : elements) {
        if (graph.opKind(graph.valueDef(value)) == grh::op::concat)
            ++shape.rewrites.elementConcats;
        else
            ++shape.rewrites.elementConversions;
    }
    const auto root = identifier(graph.symbol());
    shape.className = "GrhSIM_" + root;
    shape.fileStem = "grhsim_" + root;
    for (const auto& name : design.graphOrder()) {
        const auto& scope = *design.findGraph(name);
        for (const auto id : scope.values()) {
            const auto detail = scope.valueLogicalType(id);
            if (&scope == &graph && detail.domain == LogicDomain::FourState)
                requireTwoState(detail, scope.valueDisplayName(id));
            if (detail.kind == ValueType::Logic && detail.leafWidth() > 64) {
                const auto width = detail.leafWidth();
                if (largeWidth(width))
                    shape.usesLargeBits = true;
                else
                    shape.maxNativeWidth = std::max(shape.maxNativeWidth, (width + 63) / 64 * 64);
            }
        }
    }

    States states;
    Storage stateStorage("f54_state_");
    for (std::size_t i = 0; i < schedule.states.size(); ++i) {
        const auto declaration = schedule.states[i].declaration;
        const auto type = grh::stateLogicalType(graph, declaration);
        if (type.kind == ValueType::Logic && type.leafWidth() > 64) {
            const auto width = type.leafWidth();
            if (largeWidth(width))
                shape.usesLargeBits = true;
            else
                shape.maxNativeWidth = std::max(shape.maxNativeWidth, width);
        }
        StateShape state{type, stateStorage.add(privateType(type)), i};
        states.emplace(declaration, std::move(state));
        addState(shape, graph, declaration, states.at(declaration));
    }
    for (const auto op : graph.operations()) {
        if (!partition::isWrite(graph.opKind(op))) continue;
        const auto& state = states.at(partition::stateDeclaration(graph, op));
        if (state.type.shape.empty())
            ++shape.rewrites.scalarChangeCheckedWrites;
        else
            ++shape.rewrites.arrayChangeCheckedWrites;
    }
    // Clear the pools before applying per-declaration initializers.
    Shape statePools;
    stateStorage.declare(statePools);
    shape.members = std::move(statePools.members);
    shape.initialize.insert(shape.initialize.begin(),
                            std::make_move_iterator(statePools.initialize.begin()),
                            std::make_move_iterator(statePools.initialize.end()));
    Boundaries boundaries;
    shape.boundaryValues.reserve(schedule.boundaries.size());
    boundaries.reserve(schedule.boundaries.size());
    for (std::size_t i = 0; i < schedule.boundaries.size(); ++i) {
        const auto value = schedule.boundaries[i].value;
        shape.boundaryValues.push_back(value);
        boundaries.emplace(value, i);
    }

    std::vector<Port> inputs(graph.inputPorts().begin(), graph.inputPorts().end());
    std::vector<Port> outputs(graph.outputPorts().begin(), graph.outputPorts().end());
    for (const auto& port : graph.inoutPorts()) {
        inputs.push_back({port.name + "_in", port.in});
        outputs.push_back({port.name + "_out", port.out});
        outputs.push_back({port.name + "_oe", port.oe});
    }
    std::unordered_set<std::string> ports;
    const auto addPort = [&](const Port& port) {
        const auto member = identifier(port.name);
        if (!ports.emplace(member).second)
            throw std::invalid_argument("Event-staged port names collide after C++ sanitization: " + member);
        const auto type = graph.valueLogicalType(port.value);
        shape.publicMembers.push_back(publicType(type) + " " + member + "{};");
        shape.initialize.push_back({{}, "model_." + member + " = {};\n"});
        return "model_." + member;
    };
    ValueNames computeNames, eventNames, outputNames;
    Storage persistent("f54_storage_");
    std::vector<std::string> inputMembers;
    inputMembers.reserve(inputs.size());
    for (const auto& port : inputs) inputMembers.push_back(addPort(port));

    OutputPublications publications;
    std::size_t dirtyOutputs = 0;
    if (schedule.cones.activityDrivenOutputs) {
        // A terminating task or DPI callback can observe the public model
        // before eval has published this evaluation's outputs.
        shape.deferredOutputs = std::ranges::any_of(graph.operations(), [&](OperationId op) {
            return externallyObservesOutputs(graph, op);
        });
        ValueSet decoded;
        for (const auto& family : schedule.decodeFamilies)
            for (const auto& row : family.rows)
                decoded.insert(row.result);
        shape.outputPorts.reserve(outputs.size());
        publications.reserve(outputs.size());
        for (const auto& port : outputs) {
            using Source = Shape::OutputPort::Source;
            const auto member = addPort(port);
            const auto def = graph.valueDef(port.value);
            const auto source = !def ? Source::Input :
                schedule.cones.operations.at(def) == partition::Cone::Event ? Source::Event : Source::Compute;
            const auto type = graph.valueLogicalType(port.value);
            auto [entry, inserted] = publications.try_emplace(port.value);
            auto& publication = entry->second;
            if (inserted && shape.deferredOutputs) publication.dirty = dirtyOutputs++;
            const bool direct = !shape.deferredOutputs && publication.direct.empty() && !decoded.contains(port.value) &&
                                publicType(type) == privateType(storageType(graph, port.value, &elements));
            if (direct) {
                publication.direct = member;
                (source == Source::Event ? eventNames : computeNames).emplace(port.value, member);
            } else {
                publication.mirrors.push_back(member);
            }
            shape.outputPorts.push_back({port.value, member, source, direct});
        }
    }

    for (std::size_t i = 0; i < inputs.size(); ++i) {
        const auto& port = inputs[i];
        const auto type = graph.valueLogicalType(port.value);
        auto [entry, inserted] = computeNames.try_emplace(port.value);
        if (inserted) entry->second = persistent.add(privateType(type));
        const auto publication = publications.find(port.value);
        shape.input.push_back({{}, inputCode(inputMembers[i], entry->second, type,
            activation(shape.activity, boundaries, port.value),
            publication == publications.end() ? nullptr : &publication->second), {}, port.value});
    }
    for (const auto& node : schedule.nodes) {
        if (node.decodeFamily) {
            const auto& family = schedule.decodeFamilies.at(*node.decodeFamily);
            for (const auto& row : family.rows) {
                const auto [entry, inserted] = computeNames.try_emplace(row.result);
                if (!inserted)
                    throw std::logic_error("Decoder result already has a Compute storage slot");
                entry->second = persistent.add("std::uint8_t");
            }
            ++shape.rewrites.decodeFamilies;
            shape.rewrites.decodeComparisons += family.rows.size();
            continue;
        }
        for (const auto op : node.members) {
            const auto kind = graph.opKind(op);
            const bool held = kind == sim::op::dpicCall ||
                (kind == sim::op::systemFunction && grh::systemFunctionEffect(graph, op) == "sample");
            for (const auto value : graph.opResults(op)) {
                if (!held && !boundaries.contains(value))
                    continue;
                auto [entry, inserted] = computeNames.try_emplace(value);
                if (inserted) entry->second = persistent.add(privateType(storageType(graph, value, &elements)));
            }
        }
    }
    ValueSet gateResults;
    for (const auto& node : schedule.nodes)
        for (const auto detector : node.gate)
            gateResults.insert(graph.opResults(detector).front());
    for (const auto& state : schedule.states)
        for (const auto op : state.nba) {
            const auto operands = graph.opOperands(op);
            gateResults.insert(operands.begin(), operands.end());
        }
    ValueSet outputReads;
    for (const auto& port : outputs) outputReads.insert(port.value);
    for (const auto operation : graph.operations()) {
        if (partition::isDelayedDisplay(graph, operation)) {
            const auto args = graph.opOperands(operation).subspan(2);
            outputReads.insert(args.begin(), args.end());
        }
    }
    if (schedule.cones.activityDrivenOutputs) gateResults.insert(outputReads.begin(), outputReads.end());
    addConeFields(persistent, graph, schedule.cones.event, gateResults, boundaries,
                  maxFunctionOps, eventNames, elements);
    addConeFields(persistent, graph, schedule.cones.output, outputReads, {}, maxFunctionOps, outputNames, elements);
    persistent.declare(shape);
    if (!schedule.decodeFamilies.empty())
        addField(shape, "std::array<std::size_t, " + number(schedule.decodeFamilies.size()) + ">",
                 "f54_decode_selected_");
    for (const auto& [id, name] : eventNames) computeNames.try_emplace(id, name);
    // Only actual Event-only values use Event storage from within Compute.
    // Shared Event and Compute operations own two independently sampled values.
    const auto event = Lowering(graph, Phase::Event, eventNames, computeNames, states, boundaries, shape.activity,
                                partition::noNode, false, nullptr, &elements).withOutputPublications(publications);
    const auto output = Lowering(graph, Phase::Output, outputNames, computeNames, states, boundaries, shape.activity,
                                 partition::noNode, false, nullptr, &elements).withOutputPublications(publications);
    lowerDeferredOutputs(shape, graph, output, publications, dirtyOutputs);
    const Lowering nba(graph, Phase::Compute, computeNames, computeNames, states, boundaries, shape.activity,
                       partition::noNode, false, nullptr, &elements);
    partition::LocalValues persistentValues;
    for (const auto& [value, name] : computeNames)
        persistentValues.emplace(value);

    const auto lower = [&](const Lowering& scope, OperationId op, Phase phase, bool peeled = false,
                           const partition::LocalMember* local = nullptr) {
        try {
            return makeOperation(design, graph, scope, output, op, phase, peeled, local);
        } catch (const std::exception& error) {
            throw std::invalid_argument(graph.operationDisplayName(op) + " [" +
                std::string(toString(graph.opKind(op))) + "]: " + error.what());
        }
    };
    const auto lowerWrites = [&](const Lowering& scope, std::span<const OperationId> operations,
                                 ShapeBatch& batch, bool peeled, const partition::GuardedWrites& guards,
                                 const partition::LocalNode* local = nullptr, ValueNames* loads = nullptr,
                                 ValueNames* conditions = nullptr, std::size_t* omitted = nullptr,
                                 SegmentLocals* slots = nullptr, std::vector<std::size_t>* ends = nullptr) {
        const auto emitCache = [&](const Lowering& reader, const partition::LocalCache& cache, bool predicate,
                                   ValueNames& names) {
            auto name = std::string(predicate ? "f54_condition_" : "f54_load_") + number(cache.value.index);
            const auto expression = predicate ? condition(reader.value(cache.value)) : reader.storage(cache.value);
            const bool scoped = slots && (cache.guard == partition::noNode ||
                std::ranges::any_of(guards.runs, [&](const auto& run) { return run.begin == cache.guard; }));
            std::string prefix = predicate ? "const bool " : "const auto ";
            if (scoped) {
                // A guarded cache and an outer cache of the same value may
                // both be live in a segment.
                if (cache.guard != partition::noNode) name += "_" + number(cache.guard);
                const auto type = predicate ? "bool" : privateType(storageType(graph, cache.value, &elements));
                name = slots->add(type, std::move(name));
                prefix.clear();
            }
            const auto code = prefix + name + " = " + expression + ";\n";
            names.insert_or_assign(cache.value, std::move(name));
            return code;
        };
        const auto outerCache = [&](const partition::LocalCache& cache, bool predicate, ValueNames& names) {
            Statement statement{{}, emitCache(scope, cache, predicate, names)};
            statement.provenanceOperations = cache.consumers;
            batch.statements.push_back(std::move(statement));
        };
        std::unordered_multimap<std::size_t, const partition::LocalCache*> guardedLoads, guardedConditions;
        std::vector<const partition::LocalCache*> outerLoads, outerConditions;
        const auto rewrites = local ? std::span<const partition::LocalMember>(local->members) : std::span<const partition::LocalMember>{};
        const auto direct = [&](std::size_t index) {
            return local && rewrites[index].directArrayWrite;
        };
        const auto rewriteRange = [&](std::size_t begin, std::size_t count) {
            return local ? rewrites.subspan(begin, count) : rewrites;
        };
        if (local) {
            const auto split = [](const std::vector<partition::LocalCache>& caches, auto& outer, auto& inner) {
                for (const auto& cache : caches) {
                    if (cache.guard == partition::noNode) outer.push_back(&cache);
                    else inner.emplace(cache.member, &cache);
                }
            };
            split(local->loads, outerLoads, guardedLoads);
            split(local->conditions, outerConditions, guardedConditions);
        }
        const auto emitGuardCaches = [&](const Lowering& reader, std::size_t member,
                                         ValueNames& privateLoads, ValueNames& privateConditions) {
            std::string code;
            const auto [loadBegin, loadEnd] = guardedLoads.equal_range(member);
            for (auto it = loadBegin; it != loadEnd; ++it)
                code += emitCache(reader, *it->second, false, privateLoads);
            const auto [conditionBegin, conditionEnd] = guardedConditions.equal_range(member);
            for (auto it = conditionBegin; it != conditionEnd; ++it)
                code += emitCache(reader, *it->second, true, privateConditions);
            return code;
        };
        const auto emitProducer = [&](const Lowering& reader, std::size_t member, bool assembly,
                                      bool declare = true) {
            const auto* rewrite = local ? &local->members[member] : nullptr;
            if (rewrite && rewrite->omit) return std::string{};
            const auto producer = operations[member];
            const auto result = graph.opResults(producer).front();
            const auto name = reader.storage(result);
            if (assembly && (!rewrite || (!rewrite->replacement && rewrite->expression < 0))) {
                if (auto construction = reader.assembly(producer, name)) {
                    auto code = construction->type + " " + name + " = " + construction->initial + ";\n";
                    for (const auto& step : construction->steps) code += step;
                    return code;
                }
            }
            auto code = declare ? privateType(storageType(graph, result, &elements)) + " " + name + "{};\n"
                                : std::string{};
            auto lowered = lower(reader, producer, Phase::Compute, false, rewrite);
            for (const auto& statement : lowered.statements) code += statement.code;
            return code;
        };
        ValueNames privateLoads, privateConditions;
        auto inside = scope.withCaches(privateLoads, privateConditions);
        std::size_t cacheStatements = 0;
        std::size_t loadIndex = 0, conditionIndex = 0, runIndex = 0;
        std::string runEnabled;
        const auto endSegment = [&] {
            const auto size = batch.statements.size();
            if (size != 0 && (ends->empty() || ends->back() != size))
                ends->push_back(size);
        };
        for (std::size_t i = 0; i < operations.size();) {
            const auto begin = i++;
            const auto op = operations[begin];
            if (slots && begin != 0 && begin % maxFunctionOps == 0) endSegment();
            const auto chunkEnd = slots ? begin + std::min(maxFunctionOps - begin % maxFunctionOps,
                                                              operations.size() - begin) : operations.size();
            if (local) {
                if (local->members[begin].omit) {
                    ++*omitted;
                    continue;
                }
                while (loadIndex < outerLoads.size() && outerLoads[loadIndex]->member == begin) {
                    outerCache(*outerLoads[loadIndex++], false, *loads);
                    ++cacheStatements;
                }
                while (conditionIndex < outerConditions.size() && outerConditions[conditionIndex]->member == begin) {
                    outerCache(*outerConditions[conditionIndex++], true, *conditions);
                    ++cacheStatements;
                }
            }
            if (runIndex < guards.runs.size() && guards.runs[runIndex].begin <= begin) {
                const auto& run = guards.runs[runIndex];
                const auto first = batch.statements.size();
                std::string preparation;
                if (run.begin == begin) {
                    privateLoads = loads ? *loads : ValueNames{};
                    privateConditions = conditions ? *conditions : ValueNames{};
                    if (slots) {
                        runEnabled = slots->add("bool", "f54_write_enabled_" + number(begin));
                        if (run.producers.size() >= maxFunctionOps) endSegment();
                        batch.statements.push_back({{}, runEnabled + " = " + scope.predicate(run.enable) + ";\n"});
                        std::size_t count = 0;
                        for (const auto producer : run.producers) {
                            auto code = emitGuardCaches(inside, producer, privateLoads, privateConditions);
                            code += emitProducer(inside, producer, false, false);
                            if (!code.empty())
                                batch.statements.push_back({{}, guarded(runEnabled, code)});
                            if (++count % maxFunctionOps == 0) endSegment();
                        }
                    } else {
                        preparation = "if (" + scope.predicate(run.enable) + ") {\n";
                        for (const auto producer : run.producers) {
                            preparation += emitGuardCaches(inside, producer, privateLoads, privateConditions);
                            preparation += emitProducer(inside, producer, false);
                        }
                    }
                    batch.guardedValues += run.producers.size();
                    batch.groupedWrites += run.end - run.begin;
                    batch.writeGroupIds.push_back(run.id);
                }
                preparation += emitGuardCaches(inside, begin, privateLoads, privateConditions);
                const auto firstWrite = batch.statements.size();
                if (operations.size() > maxFunctionOps && scope.arrayWrite(op)) {
                    while (i < std::min(run.end, chunkEnd) && scope.arrayWrite(operations[i]) &&
                           !guardedLoads.contains(i) && !guardedConditions.contains(i)) ++i;
                    auto statements = inside.arrayWrites(operations.subspan(begin, i - begin),
                                                        false, maxFunctionOps, true, rewriteRange(begin, i - begin));
                    for (auto& statement : statements) batch.statements.push_back(std::move(statement));
                } else {
                    batch.statements.push_back(inside.groupWrite(op, direct(begin)));
                }
                if (slots) {
                    // The enable is sampled once even if writes mutate the
                    // storage from which it was computed.
                    batch.statements[firstWrite].code.insert(0, "if (" + runEnabled + ") {\n" + preparation);
                    batch.statements.back().code += "}\n";
                } else {
                    batch.statements[first].code.insert(0, preparation);
                }
                if (i == run.end) {
                    if (!slots) batch.statements.back().code += "}\n";
                    ++runIndex;
                }
                continue;
            }
            if (const auto found = guards.producers.find(op); found != guards.producers.end()) {
                privateLoads = loads ? *loads : ValueNames{};
                privateConditions = conditions ? *conditions : ValueNames{};
                std::string preparation;
                for (const auto producer : found->second) {
                    preparation += emitGuardCaches(inside, producer, privateLoads, privateConditions);
                    preparation += emitProducer(inside, producer, true);
                }
                preparation += emitGuardCaches(inside, begin, privateLoads, privateConditions);
                batch.statements.push_back(scope.guardedWrite(op, preparation, direct(begin)));
                batch.guardedValues += found->second.size();
                continue;
            }
            const auto results = graph.opResults(op);
            if (results.size() == 1 && guards.deferred.contains(results.front())) {
                // Retain the operation's scheduled position for shape
                // verification. The guarded writer emits its construction.
                batch.statements.push_back({op, "\n"});
                continue;
            }
            if (operations.size() > maxFunctionOps && scope.arrayWrite(op)) {
                const auto limit = std::min(chunkEnd, runIndex < guards.runs.size() ? guards.runs[runIndex].begin
                                                                                   : operations.size());
                while (i < limit && scope.arrayWrite(operations[i]) &&
                       !guards.producers.contains(operations[i]) &&
                       (loadIndex == outerLoads.size() || outerLoads[loadIndex]->member != i) &&
                       (conditionIndex == outerConditions.size() || outerConditions[conditionIndex]->member != i)) ++i;
                if (i - begin > maxFunctionOps || (slots && i - begin > 1)) {
                    auto statements = scope.arrayWrites(operations.subspan(begin, i - begin), peeled,
                                                        maxFunctionOps, false, rewriteRange(begin, i - begin));
                    for (auto& statement : statements) batch.statements.push_back(std::move(statement));
                    continue;
                }
            }
            for (auto j = begin; j < i; ++j) {
                auto lowered = lower(scope, operations[j], Phase::Compute, peeled,
                                     local ? &local->members[j] : nullptr);
                if (local && !local->provenanceAliases.empty()) {
                    if (const auto common = local->provenanceAliases.find(operations[j]);
                        common != local->provenanceAliases.end()) {
                        for (auto& statement : lowered.statements)
                            statement.provenanceOperations.insert(statement.provenanceOperations.end(),
                                common->second.begin(), common->second.end());
                    }
                }
                append(batch, std::move(lowered));
            }
        }
        if (slots) endSegment();
        return cacheStatements;
    };
    const auto blocks = [maxFunctionOps](std::size_t operations) {
        return operations / maxFunctionOps + (operations % maxFunctionOps != 0);
    };
    const auto eventCount = blocks(schedule.cones.event.size());
    const auto outputCount = blocks(schedule.cones.output.size());
    const auto nodeCount = schedule.nodes.size();
    const auto stateCount = schedule.states.size();
    const auto& activitySlots = shape.activity.slots;
    std::vector<ShapeBatch> eventShapes(eventCount), outputShapes(outputCount);
    std::vector<ShapeBatch> nodeShapes(nodeCount), nbaShapes(stateCount);
    const auto lowerCone = [&](std::size_t block, std::span<const OperationId> operations,
                               Phase phase, const ValueNames& persistent, ShapeBatch& batch) {
        const auto begin = block * maxFunctionOps;
        const auto members = operations.subspan(begin, std::min(maxFunctionOps, operations.size() - begin));
        const auto local = localValues(graph, members, persistent,
                                       phase == Phase::Event ? "f54_el_" : "f54_ol_", batch.statements, elements);
        const Lowering scope(graph, phase, persistent, computeNames, states, boundaries, shape.activity, partition::noNode,
                             false, &local, &elements);
        const auto counted = scope.withReadStats(batch.reads).withOutputPublications(publications);
        for (const auto operation : members)
            append(batch, lower(counted, operation, phase));
    };
    shape.nodes.resize(nodeCount);
    shape.nodeSegments.resize(nodeCount);
    shape.nodeDispatchStatements.resize(nodeCount);
    shape.nodeUsesActivityTables.resize(nodeCount);
    shape.nodeGates.resize(nodeCount);
    shape.nodePrologues.resize(nodeCount);
    shape.nodeEpilogues.resize(nodeCount);
    shape.decodeFamilies.resize(schedule.decodeFamilies.size());
    simplify::parallelFor(eventCount + outputCount + nodeCount + stateCount, threads, [&](std::size_t slot) {
        if (slot < eventCount) {
            lowerCone(slot, schedule.cones.event, Phase::Event, eventNames, eventShapes[slot]);
            return;
        }
        slot -= eventCount;
        if (slot < outputCount) {
            lowerCone(slot, schedule.cones.output, Phase::Output, outputNames, outputShapes[slot]);
            return;
        }
        slot -= outputCount;
        if (slot < nodeCount) {
            const auto& node = schedule.nodes[slot];
            auto& batch = nodeShapes[slot];
            if (node.decodeFamily) {
                const auto family = *node.decodeFamily;
                auto& layout = shape.decodeFamilies.at(family);
                layout = planDecoder(schedule.decodeFamilies.at(family), slot, computeNames, boundaries, shape.activity);
                batch.statements.push_back(lowerDecoder(schedule.decodeFamilies[family], node, layout, shape.activity,
                                                        graph, publications));
                shape.nodeGates[slot] = gate(graph, event, node.gate);
                shape.nodeDispatchStatements[slot] = 1;
                shape.nodeUsesActivityTables[slot] = !layout.words.empty();
                return;
            }
            std::array<std::size_t, inlineActivityWords + 1> words{};
            std::array<std::uint64_t, inlineActivityWords + 1> backwardMasks{};
            std::size_t wordCount = 0;
            PublicationRows valuePublications, statePublications;
            for (const auto op : node.members) {
                if (partition::isWrite(graph.opKind(op))) {
                    const auto state = states.at(partition::stateDeclaration(graph, op)).index;
                    if (shape.activity.states[state].tableBegin != partition::noNode)
                        planPublication(statePublications, state);
                }
                for (const auto id : graph.opResults(op)) {
                    const auto boundary = boundaries.find(id);
                    if (boundary == boundaries.end() || schedule.boundaries[boundary->second].producer != slot)
                        continue;
                    const auto& row = shape.activity.values[boundary->second];
                    if (row.fallback != partition::noNode) {
                        planPublication(valuePublications, row.fallback);
                        continue;
                    }
                    if (row.readsProducer || wordCount > inlineActivityWords) continue;
                    for (const auto& mask : row.words) {
                        const auto end = words.begin() + wordCount;
                        const auto found = std::find(words.begin(), end, mask.word);
                        if (found == end)
                            words[wordCount++] = mask.word;
                        backwardMasks[found - words.begin()] |= mask.backward;
                        if (wordCount > inlineActivityWords) break;
                    }
                }
            }
            const auto aggregated = std::span(words).first(wordCount <= inlineActivityWords ? wordCount : 0);
            const auto* rewrite = localPlan ? &localPlan->nodes.at(slot) : nullptr;
            const auto fallback = rewrite && rewrite->guards ? partition::GuardedWrites{}
                                                             : planGuardedWrites(graph, node, persistentValues);
            const auto& guards = rewrite && rewrite->guards ? *rewrite->guards : fallback;
            const bool splitNode = segmentLargeSupernodes && node.members.size() > maxFunctionOps;
            auto* segments = splitNode ? &shape.nodeSegments[slot] : nullptr;
            SegmentLocals segmentLocals;
            std::vector<std::size_t> ends;
            std::size_t omitted = 0;
            const auto local = splitNode
                ? segmentValues(graph, node.members, computeNames, elements, guards, rewrite, segmentLocals)
                : localValues(graph, node.members, computeNames, "f54_l_", batch.statements,
                              elements, guards.deferred, rewrite, &omitted);
            ValueNames loads, conditions;
            const auto activitySlot = activitySlots[slot];
            shape.nodeUsesActivityTables[slot] = !valuePublications.empty() || !statePublications.empty();
            const Lowering compute(graph, Phase::Compute, computeNames, computeNames, states,
                                   boundaries, shape.activity, activitySlot, !node.gate.empty(), &local,
                                   &elements, aggregated, &valuePublications, &statePublications,
                                   rewrite, &loads, &conditions);
            for (std::size_t i = 0; i < aggregated.size(); ++i) {
                const auto word = aggregated[i];
                const auto mask = "f54_active_mask_" + number(activitySlot) + "_" + number(word);
                if (segments) segments->fields.push_back("std::uint64_t " + mask + " = 0;");
                else shape.nodePrologues[slot] += "std::uint64_t " + mask + " = 0;\n";
                shape.nodeEpilogues[slot] += shape.activity.markComputeActive(
                    word, segments ? "frame." + mask : mask, backwardMasks[i],
                    activitySlot / activityWordBits) + "\n";
            }
            // The dispatcher consumes activity only after this node returns.
            auto& prologue = shape.nodePrologues[slot];
            auto& epilogue = shape.nodeEpilogues[slot];
            appendPublications(valuePublications, "f54_value_changed_", prologue, epilogue,
                [&](std::size_t row) { return shape.activity.valueTableChanged(row); }, segments);
            appendPublications(statePublications, "f54_state_changed_", prologue, epilogue,
                [&](std::size_t state) { return shape.activity.stateChanged(state, activitySlot); }, segments);
            shape.nodeGates[slot] = gate(graph, event, node.gate);
            const auto scope = compute.withReadStats(batch.reads).withOutputPublications(publications)
                                      .withSegmentFrame(splitNode);
            const auto cacheStatements = lowerWrites(scope, node.members, batch, false, guards, rewrite,
                &loads, &conditions, &omitted, splitNode ? &segmentLocals : nullptr, splitNode ? &ends : nullptr);
            shape.nodeDispatchStatements[slot] = batch.statements.size() + omitted - cacheStatements;
            if (segments) segmentLocals.finish(batch.statements, std::move(ends), *segments);
            return;
        }
        slot -= nodeCount;
        lowerWrites(nba.withReadStats(nbaShapes[slot].reads), schedule.states[slot].nba, nbaShapes[slot], true, {});
    });

    std::unordered_set<std::string> declarations;
    mergeCone(shape, shape.event, shape.eventBlockEnds, eventShapes, declarations);
    mergeCone(shape, shape.output, shape.outputBlockEnds, outputShapes, declarations);
    if (!schedule.cones.activityDrivenOutputs) {
        for (const auto& port : outputs) {
            const auto member = addPort(port);
            shape.afterOutput.push_back({{}, outputCode(member, output.value(port.value), graph.valueLogicalType(port.value)),
                                         {}, port.value});
        }
    }
    std::unordered_set<int64_t> writeGroupIds;
    for (std::size_t i = 0; i < nodeCount; ++i) {
        writeGroupIds.insert(nodeShapes[i].writeGroupIds.begin(), nodeShapes[i].writeGroupIds.end());
        finishBatch(shape, nodeShapes[i], declarations);
        shape.nodes[i] = std::move(nodeShapes[i].statements);
        if (std::ranges::any_of(schedule.nodes[i].members, [&](OperationId op) {
            return graph.opKind(op) == sim::op::systemFunction && grh::systemFunctionEffect(graph, op) == "sample";
        })) shape.input.push_back({{}, "setActive(" + number(activitySlots[i]) + ");\n"});
    }
    shape.rewrites.writeGroups = writeGroupIds.size();
    shape.nba.resize(stateCount);
    for (std::size_t i = 0; i < stateCount; ++i) {
        finishBatch(shape, nbaShapes[i], declarations);
        shape.nba[i] = std::move(nbaShapes[i].statements);
    }
    return shape;
}

} // namespace wolvrix::lib::transform::emit
