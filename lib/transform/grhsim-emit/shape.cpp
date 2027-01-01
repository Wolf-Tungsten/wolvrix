#include "core/generation_options.hpp"
#include "shape-internal.hpp"
#include "../constant_index.hpp"
#include "../trace_names.hpp"
#include "../grhsim-partition/shape-decisions.hpp"
#include "../grhsim-simplify/local-rules.hpp"
#include "../grhsim-simplify/shape-rules.hpp"

#include "core/attributes.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "core/detail/serialization_ids.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-progsynth/idiom-emit.hpp"
#include "transform/grhsim-progsynth/masked-pop-matrix.hpp"
#include "transform/grhsim-progsynth/segment-tile.hpp"
#include "dialect/grhsim/packed_logic.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include "slang/numeric/SVInt.h"

#include <array>
#include <bit>
#include <charconv>
#include <cctype>
#include <cstdlib>
#include <map>
#include <optional>
#include <queue>
#include <span>
#include <stdexcept>

namespace wolvrix::lib::transform::emit::shape_detail {
using namespace core;
namespace grh = dialect::grh;
namespace sim = dialect::grhsim;

using partition::storageType;
using partition::coalescesPublication;
using namespace partition::shape_detail;

bool largeWidth(int32_t width) { return width > nativeWidthLimit; }

int32_t publicLogicWidth(int32_t width) {
    if (width > INT32_MAX - 63)
        throw std::invalid_argument("GRHSIM public port width exceeds int32_t after alignment");
    return (width + 63) / 64 * 64;
}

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

ValueNames planStringLiterals(const Graph& graph) {
    ValueNames literals;
    ValueSet resolved;
    for (const auto op : graph.operations()) {
        const auto kind = graph.opKind(op);
        if (kind != grh::op::constant && kind != grh::op::assign) continue;
        auto value = graph.opResults(op).front();
        if (graph.valueType(value) != ValueType::String || resolved.contains(value)) continue;
        std::vector<ValueId> aliases;
        while (resolved.insert(value).second) {
            const auto def = graph.valueDef(value);
            if (!def) break;
            if (graph.opKind(def) == grh::op::constant) {
                literals.emplace(value, stringView(readAttribute<std::string>(graph, def, "constValue").value()));
                break;
            }
            if (graph.opKind(def) != grh::op::assign) break;
            const auto source = graph.opOperands(def).front();
            if (graph.valueType(source) != ValueType::String) break;
            aliases.push_back(value);
            value = source;
        }
        if (const auto found = literals.find(value); found != literals.end()) {
            const auto literal = found->second;
            for (const auto alias : aliases) literals.emplace(alias, literal);
        }
    }
    return literals;
}

std::string uintType(int32_t width, bool arithmetic = false) {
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
    if (width > 64) return uintType(publicLogicWidth(width));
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
    if (width > 64) return "(~" + cast(uintType(width), "0") + ")";
    return hexWord(width == 64 ? UINT64_MAX : (std::uint64_t{1} << width) - 1);
}

std::string clean(std::string_view expr, int32_t width) {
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
    return "grh_output_dirty_[" + number(word) + "] |= " + hexWord(bit) + ";\n";
}

std::string signedValue(std::string_view expr, int32_t width) {
    if (width == 1) return "(-" + cast("int", expr) + ")";
    return cast("signed _BitInt(" + number(width) + ")", expr);
}

std::string logicValue(std::string_view expr, const LogicalType& source, int32_t width, bool sign) {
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
    return "grh_runtime::arg(" + args + ")";
}

std::string Lowering::argument(ValueId id) const {
    if (phase_ == Phase::Output && activity_.eventTwoLayer && !stringLiteral(id))
        return displayArgument(storage(id), graph_.valueLogicalType(id));
    return displayArgument(value(id), graph_.valueLogicalType(id));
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

std::string Lowering::value(ValueId id) const {
    if (localPlan_) id = localPlan_->canonical(id);
    if (const auto* text = stringLiteral(id)) return *text;
    if (loads_)
        if (const auto found = loads_->find(id); found != loads_->end()) return found->second;
    if (activity_.eventTwoLayer && (phase_ == Phase::Event || phase_ == Phase::Output ||
        (phase_ == Phase::Compute && node_ != partition::noNode)) &&
        (!elements_ || !elements_->contains(id))) {
        if (const auto bits = simplify::logicConstant(graph_, id)) return literal(*bits);
    }
    return storage(id);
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
    const auto representation = planArrayConstant(bits, type);
    if (representation == ArrayConstant::Zero)
        return privateType(type) + "{}";
    const auto first = bits.slice(leaf - 1, 0);
    if (representation == ArrayConstant::Fill)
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

std::string activation(const ActivityPlan& activity, const Boundaries& boundaries, ValueId value) {
    const auto found = boundaries.find(value);
    if (found == boundaries.end()) return {};
    return activity.valueChanged(found->second);
}

std::string openGuard(std::string_view guard) {
    return "if (" + std::string(guard) + ") {\n";
}

std::string guarded(std::string_view guard, std::string_view body) {
    auto code = openGuard(guard);
    code += body;
    code += closeGuard;
    return code;
}

std::string assignment(std::string_view name, std::string_view expression) {
    return std::string(name) + " = " + std::string(expression) + ";\n";
}

std::string cacheAssignment(std::string_view name, std::string_view expression, bool predicate, bool declared) {
    auto code = assignment(name, expression);
    if (!declared) code.insert(0, predicate ? "const bool " : "const auto ");
    return code;
}

std::string scoped(std::string_view guard, std::string_view body) {
    return guard.empty() ? "{\n" + std::string(body) + "}\n" : guarded(guard, body);
}

Address address(std::span<const int64_t> shape, std::span<const std::string> indexes) {
    Address result;
    for (std::size_t axis = 0; axis < indexes.size(); ++axis) {
        const auto limit = number(shape[axis]);
        result.valid += " && (" + indexes[axis] + " < " + limit + ")";
        result.offset = "(" + result.offset + " * " + limit + " + " + cast("std::size_t", indexes[axis]) + ")";
    }
    return result;
}

bool smallLeafArray(const LogicalType& type) {
    const auto width = type.leafWidth();
    const int bytes = width <= 8 ? 1 : width <= 16 ? 2 : width <= 32 ? 4 : 8;
    return !type.shape.empty() && width > 0 && width <= 64 && type.width >= width &&
           type.width / width <= 4096 / bytes;
}

static void addPredicate(std::string& guard, const std::string& clause, bool bitwise) {
    if (!guard.empty()) guard += bitwise ? " & " : " && ";
    guard += bitwise ? cast("bool", clause) : clause;
}

static std::string safeOffset(const Address& access, std::string_view enable) {
    if (access.valid.empty()) return access.offset;
    return "__builtin_unpredictable(" + std::string(enable) + ") ? " +
            cast("std::size_t", access.offset) + " : std::size_t{0}";
}

Address readAddress(std::span<const int64_t> shape, std::span<const simplify::ReadIndex> indexes,
                    bool bitwise = false) {
    Address result;
    result.valid.clear();
    result.offset.clear();
    const auto offset = simplify::foldReadAddress(shape, indexes,
        [&](const simplify::ReadIndex& index, int64_t limit, int64_t cells) {
            if (!index.inBounds)
                addPredicate(result.valid, "(" + index.expression + " < " + number(limit) + ")", bitwise);
            if (!result.offset.empty()) result.offset += " + ";
            result.offset += cast("std::size_t", index.expression);
            if (cells != 1) result.offset += " * " + number(cells);
        });
    if (offset) {
        if (!result.offset.empty()) result.offset += " + ";
        result.offset += number(offset);
    }
    if (result.offset.empty()) result.offset = "0";
    return result;
}

bool provenUnsignedInBounds(const Graph& graph, ValueId index, int64_t extent) {
    // Public ports can contain high bits from the host's wider storage type.
    if (extent <= 0 || graph.valueIsInput(index) || graph.valueIsInout(index) ||
        !simplify::scalarLogic(graph, index) || graph.valueSigned(index)) return false;
    const auto width = graph.valueWidth(index);
    return width > 0 && width < 63 && (std::uint64_t{1} << width) <= static_cast<std::uint64_t>(extent);
}

Address writeAddress(const Graph& graph, std::span<const int64_t> shape, std::span<const ValueId> indices,
                     std::span<const std::string> expressions, bool bitwise, bool fold = true) {
    std::vector<simplify::ReadIndex> axes;
    axes.reserve(indices.size());
    for (std::size_t i = 0; i < indices.size(); ++i) {
        const auto constant = detail::boundedConstantIndex(graph, indices[i]);
        const bool known = constant && *constant < static_cast<uint64_t>(shape[i]);
        axes.push_back({expressions[i], known && fold ? static_cast<int64_t>(*constant) : -1,
                        known || provenUnsignedInBounds(graph, indices[i], shape[i]), 0});
    }
    return readAddress(shape, axes, bitwise);
}

std::string readOrZero(const Address& access, std::string expression, const LogicalType& type) {
    if (access.valid.empty()) return expression;
    const auto zero = type.shape.empty() ? "0" : privateType(type) + "{}";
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

std::string Lowering::deferPublication(std::string flag, std::string_view guard,
                                      std::size_t repeatedAttempts) const {
    flag.insert(0, frame_);
    if (repeatedAttempts != 0) {
        auto code = guarded(flag, "grh_count_attempts_ += " + number(repeatedAttempts) + "ULL;\n") +
            flag + " = true;\n";
        if (!guard.empty()) return guarded(guard, code);
        return code;
    }
    if (!guard.empty()) return flag + " |= " + std::string(guard) + ";\n";
    return flag + " = true;\n";
}

static std::string changeCode(bool bytes, const std::string& target, const std::string& updates,
                              bool normalizedBit = false) {
    if (!bytes) return "const auto change_mask = -static_cast<std::uint64_t>(next != " + target + ");\n";
    auto code = std::string("const std::uint8_t change_bit = static_cast<std::uint8_t>(next ") +
                (normalizedBit ? "^ " : "!= ") + target + ");\n";
    if (updates.find("change_mask") != std::string::npos)
        code += "const auto change_mask = -static_cast<std::uint64_t>(change_bit);\n";
    return code;
}

static bool simpleLvalue(std::string_view text) {
    if (text.size() >= 3 && text.front() == '\x1f' && text.back() == '\x1f')
        return text.substr(1, text.size() - 2).find_first_not_of("0123456789") == text.npos;
    if (text.empty() || (!std::isalpha(static_cast<unsigned char>(text.front())) && text.front() != '_'))
        return false;
    int depth = 0;
    for (const unsigned char ch : text) {
        if (ch == '[') ++depth;
        else if (ch == ']') {
            if (--depth < 0) return false;
        } else if (ch != '_' && ch != '.' && !std::isalnum(ch)) return false;
    }
    return depth == 0;
}

std::string Lowering::publish(ValueId id, std::string_view expr, int32_t expressionWidth,
                              bool borrowedArray) const {
    const auto destination = storage(id, true);
    const auto type = storageType(graph_, id, elements_);
    const auto external = compute_.find(id);
    const auto* publication = outputPublication(id);
    const bool observed = publication && external != compute_.end() && external->second == destination;
    // A recomputed Output definition has an independent slot, even if the
    // same IR value also occurs in Event or Compute.
    const bool inOutput = phase_ == Phase::Output;
    const bool sharedSlot = external != compute_.end() && external->second == destination;
    const bool notifyOutput = activity_.hasOutputDirty(id) &&
        (inOutput || (sharedSlot && !activity_.outputDefinitions.contains(id)));
    const bool inRange = expressionWidth >= 0 && expressionWidth <= type.width &&
                         type.kind == ValueType::Logic && type.shape.empty() && type.width <= 64;
    const auto normalized = inRange ? cast(uintType(type.width), expr) : clean(expr, type);
    const bool wideByteBitInt = !borrowedArray && type.kind == ValueType::Logic && type.shape.empty() &&
        type.domain == LogicDomain::TwoState && type.width > 128 && !largeWidth(type.width) &&
        type.width % 8 == 0 && !observed;
    const auto wideBytes = wideByteBitInt ? number(type.width / 8) : std::string{};
    const auto wideRef = (wideByteBitInt && simpleLvalue(expr)) ? std::string(expr) : normalized;
    const auto sameWideType =
        "std::endian::native == std::endian::little && "
        "std::is_same_v<std::remove_cvref_t<decltype(next)>, std::remove_cvref_t<decltype(" + destination + ")>>";
    const auto difference = [&] {
        if ((observed || notifyOutput) && type.kind == ValueType::Real)
            return "std::bit_cast<std::uint64_t>(next) != std::bit_cast<std::uint64_t>(" + destination + ")";
        if (wideByteBitInt)
            return "([&]() { if constexpr (" + sameWideType + ") return std::memcmp(&next, &" + destination +
                   ", " + wideBytes + ") != 0; else return static_cast<std::remove_cvref_t<decltype(" +
                   destination + ")>>(next) != " + destination + "; })()";
        return borrowedArray
            ? "!std::equal(next, next + " + destination + ".size(), " + destination + ".begin())"
            : "next != " + destination;
    };
    const auto store = [&] {
        auto code = borrowedArray
            ? "std::copy(next, next + " + destination + ".size(), " + destination + ".begin());\n"
            : wideByteBitInt
                ? "if constexpr (" + sameWideType + ") std::memcpy(&" + destination +
                  ", &next, " + wideBytes + "); else " + destination +
                  " = static_cast<std::remove_cvref_t<decltype(" + destination + ")>>(next);\n"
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
                   guarded(difference(), (countChange ? std::string("grh_count_changed = true;\n") :
                                          std::string{}) + store()) + "}\n";
        if (countChange)
            return "{\nconst auto& next = " + wideRef + ";\n"
                   "grh_count_changed |= " + difference() + ";\n" + store() + "}\n";
        if (borrowedArray)
            return "{\nconst auto* next = " + normalized + ";\n" + store() + "}\n";
        if (wideByteBitInt)
            return "{\nconst auto& next = " + wideRef + ";\n" + store() + "}\n";
        return destination + " = " + normalized + ";\n";
    };
    const auto maskedStore = [&](const std::string& updates, bool filtered = false) {
        const auto diff = !filtered ? std::string{} :
            "const auto grh_diff = next ^ " + destination + ";\n";
        return "{\nauto next = " + normalized + ";\n" + diff + changeCode(activity_.byteDispatch() &&
            phase_ == Phase::Compute && node_ != partition::noNode, destination, updates,
            type.kind == ValueType::Logic && type.width == 1 && type.shape.empty() && !type.isSigned &&
            type.domain == LogicDomain::TwoState &&
            destination.starts_with("grh_storage_") && !core::detail::firrtlProvenanceEnabled()) +
            (countChange ? "grh_count_changed |= change_mask != 0;\n" : "") +
            destination + " = next;\n" + updates + "}\n";
    };
    if (phase_ == Phase::Event || inOutput || boundary == boundaries_.end()) {
        const auto* row = phase_ == Phase::Event && boundary != boundaries_.end() && sharedSlot
            ? &activity_.values.at(boundary->second) : nullptr;
        const bool scalar = useScalarPublication(type, observed) && (!row || row->fallback == partition::noNode);
        const auto mask = scalar ? "change_mask" : "";
        std::string notify;
        if (phase_ == Phase::Event) notify = activity_.dirtyEventValue(id, mask);
        if (row) {
            if (scalar) {
                for (const auto& word : row->words)
                    notify += activity_.markComputeActive({word.word, word.mask, 0},
                        "change_mask & " + number(word.mask) + "ULL", partition::noNode) + "\n";
            } else notify += activity_.valueChanged(boundary->second);
        }
        if (notifyOutput) notify += activity_.dirtyOutputValue(id, inOutput, mask);
        if (notify.empty()) return plainStore();
        if (scalar) return maskedStore(notify);
        return "{\nconst auto& next = " + normalized + ";\n" +
            guarded(difference(), (countChange ? std::string("grh_count_changed = true;\n") :
                                   std::string{}) + store() + notify) + "}\n";
    }
    const auto& valueRow = activity_.values[boundary->second];
    const bool needsActivity = activity_.valueNeedsActivity(boundary->second);
    if (!needsActivity && !valueRow.eventResample && !notifyOutput)
        return plainStore();
    if (phase_ == Phase::Compute && node_ != partition::noNode) {
        const auto scalar = useScalarPublication(type, observed);
        if (scalar && publications_) {
            const auto flag = publications_->change(id, frame_);
            if (!flag.empty())
                return "{\nauto next = " + normalized + ";\n" + flag +
                    " |= static_cast<std::uint8_t>(next != " + destination + ");\n" + store() + "}\n";
        }
        std::string updates;
        if (valueRow.fallback != partition::noNode) {
            if (activity_.fallbackHasLiveConsumers(valueRow.fallback)) {
                const auto row = valueRow.fallback;
                const auto flag = "grh_value_changed_" + number(row);
                if (coalescesPublication(valuePublications_, row)) {
                    std::size_t repeatedAttempts = 0;
                    if (activity_.eventTwoLayer && activity_.dynamicCounts)
                        for (const auto& word : activity_.valueFallbacks[row].words)
                            repeatedAttempts += std::popcount(word.mask);
                    updates = deferPublication(flag, scalar ? "change_mask != 0" : "", repeatedAttempts);
                } else {
                    updates = activity_.valueTableChanged(row, node_);
                    if (scalar) updates = guarded("change_mask != 0", updates);
                }
            }
        } else {
            const auto aggregates = valueRow.readsProducer ? std::span<const ActivityPlan::WordMask>{} : aggregatedWords_;
            const auto filter = activity_.valueFilters.find(boundary->second);
            for (const auto& rawRow : valueRow.words) {
                const auto row = activity_.effectiveWordMask(rawRow);
                if (!row.mask) continue;
                if (filter != activity_.valueFilters.end())
                    updates += activity_.publishFiltered(filter->second, row, node_, aggregates, frame_);
                else
                    updates += activity_.publishWord(row, node_, aggregates, frame_, scalar ? "change_mask" : "",
                                                      scalar && activity_.byteDispatch() ? "change_bit" : "");
            }
        }
        if (valueRow.eventResample) {
            if (activity_.eventTwoLayer) {
                updates += activity_.requestFlag("need_event_", scalar ? "change_mask != 0" : "");
                updates += activity_.dirtyEventValue(id, scalar ? "change_mask" : "");
            } else
                updates += scalar ? "changed |= change_mask != 0;\n" : "changed = true;\n";
        }
        if (notifyOutput) updates += activity_.dirtyOutputValue(id, false, scalar ? "change_mask" : "");
        if (scalar) return maskedStore(updates, activity_.valueFilters.contains(boundary->second));
        return "{\nconst auto& next = " + wideRef + ";\nif (" + difference() + ") {\n" +
               (activity_.valueFilters.contains(boundary->second) ? "auto grh_diff = next ^ " + destination + ";\n" : "") +
               (countChange ? std::string("grh_count_changed = true;\n") : std::string{}) +
               store() + updates + "}\n}\n";
    }
    return "{\n" + std::string(type.shape.empty() ? "auto" : "const auto&") +
           " next = " + normalized + ";\n" +
           guarded(difference(), store() + activity_.valueChanged(boundary->second)) + "}\n";
}

std::string Lowering::arrayRead(ValueId result, const LogicalType& type, const Address& access,
                                std::string_view array, int32_t expressionWidth) const {
    const auto representation = planRowRead(type);
    if (representation == RowRead::Element) {
        if (readStats_) ++readStats_->directElementReads;
        return publish(result, readOrZero(access, cellAt(array, access.offset, 0), type), expressionWidth);
    }
    const auto cells = type.width / type.leafWidth();
    if (representation == RowRead::Borrow) {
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
    std::vector<simplify::ReadIndex> accesses;
    simplify::appendReadIndexes(graph_, read, std::span(indices).first(rowIndices), accesses);
    simplify::appendReadIndexes(graph_, op, std::span(indices).subspan(rowIndices), accesses);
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

static std::string scalarLiteral(std::uint64_t bits, int32_t width) {
    auto text = hexWord(bits);
    if (width <= 32) text.resize(text.size() - 2); // U instead of ULL
    return text;
}

static std::string selectConstants(const std::string& test, int32_t width,
                                   const std::array<std::uint64_t, 2>& constants) {
    const auto [zero, one] = constants;
    const auto diff = zero ^ one;
    if (!diff) return scalarLiteral(zero, width);
    const auto wide = uintType(width, true);
    if (std::has_single_bit(diff)) {
        auto term = cast(wide, one ? test : "!" + test);
        if (diff != 1) term = "(" + term + " << " + number(std::countr_zero(diff)) + ")";
        if (!zero || !one) return term;
        return "(" + scalarLiteral(zero, width) + " ^ " + term + ")";
    }
    return "(" + scalarLiteral(zero, width) + " ^ ((0 - " + cast(wide, test) + ") & " +
           scalarLiteral(diff, width) + "))";
}

static std::string repeatBit(const std::string& wide, const std::string& bit, int32_t count) {
    const auto bits = "(0 - " + cast(wide, condition(bit)) + ")";
    if (count == 64 || (count == 32 && wide == "std::uint32_t")) return bits;
    return "(" + bits + " & " + scalarLiteral(UINT64_MAX >> (64 - count), count) + ")";
}

// Use the same bounded walk for the assembly decision and expression emission.
template <typename Term>
static bool scalarConcat(const Graph& graph, std::span<const ValueId> args, const LogicalType& type,
                         const ElementWidths* elements, Term term) {
    if (type.kind != ValueType::Logic || !type.shape.empty() || type.width > 64 || args.empty())
        return false;
    int32_t offset = 0, terms = 0;
    for (auto it = args.rbegin(); it != args.rend();) {
        const auto id = *it++;
        const auto source = storageType(graph, id, elements);
        if (++terms > 8 || planConcatLeaf(type, source, offset) != ConcatLeaf::Shift) return false;
        auto width = source.width;
        if (width == 1) {
            while (it != args.rend() && *it == id) {
                ++width;
                ++it;
            }
        }
        if (width <= 0 || width > type.width - offset) return false;
        term(id, source, offset, width);
        offset += width;
    }
    return offset == type.width;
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
    if (const auto* dp = local && localPlan_ ? localPlan_->discretePopSum(*local) : nullptr) {
        std::vector<std::string> terms;
        terms.reserve(dp->bits.size());
        for (const auto b : dp->bits) terms.push_back(value(b));
        return publishResult(progsynth::emitBalancedSumExpr(terms, dp->resultWidth));
    }
    if (const auto* sp = local && localPlan_ ? localPlan_->smallPriority(*local) : nullptr) {
        std::vector<std::string> conds;
        conds.reserve(sp->conditions.size());
        for (const auto c : sp->conditions) conds.push_back(value(c));
        return publishResult(progsynth::emitSmallPriorityTernaryExpr(
            conds, value(sp->fallback), uintType(sp->resultWidth)));
    }
    if (const auto* oh = local && localPlan_ ? localPlan_->ohToUInt(*local) : nullptr) {
        const auto srcMask = oh->sourceWidth == 64 ? ~std::uint64_t{0} : ((std::uint64_t{1} << oh->sourceWidth) - 1ULL);
        const char* fn = oh->sourceWidth <= 32 ? "grh_progsynth_ohtouint_u32" : "grh_progsynth_ohtouint_u64";
        const char* argTy = oh->sourceWidth <= 32 ? "std::uint32_t" : "std::uint64_t";
        return publishResult(std::string(fn) + "(static_cast<" + argTy + ">(static_cast<std::uint64_t>(" +
                             value(oh->source) + ") & " + hexWord(srcMask) + "))");
    }
    if (const auto* wb = local && localPlan_ ? localPlan_->wideByteNonZero(*local) : nullptr) {
        const auto wbId = static_cast<std::uint32_t>(local->wideByteNonZero);
        const bool isFirst = (local->wideByteNonZeroLane & 0x100) != 0;
        const auto lane = static_cast<std::uint32_t>(local->wideByteNonZeroLane & 0xFF);
        const std::string mv = "grh_ps_wbnz_" + number(wbId);
        std::string prefix;
        if (isFirst) {
            prefix = "const std::uint64_t " + mv + " = grh_progsynth_wide_byte_nz_mask(&(" +
                     value(wb->source) + "), " + number(wb->byteBase) + "U, " +
                     number(wb->byteCount) + "U);\n";
        }
        return prefix + publishResult("static_cast<std::uint8_t>((" + mv + " >> " + number(lane) + "U) & 1U)");
    }
    if (const auto* ms = local && localPlan_ ? localPlan_->matrixSimd(*local) : nullptr) {
        const auto msId = static_cast<std::uint32_t>(local->matrixSimd);
        const auto outIdx = static_cast<std::uint32_t>(local->matrixSimdOutput);
        const std::string outArr = "grh_ps_mat_" + number(msId);
        std::string prefix;
        if (outIdx == 0) {
            const std::size_t nR = ms->numRows;
            const std::size_t nC = ms->numCols;
            prefix = "alignas(64) std::uint8_t " + outArr + "[" + number(nC) + "];\n{\n";
            if (ms->sharedContigState && ms->sharedPerm.size() == nR) {
                const auto& st = states_.at(ms->sharedContigState);
                prefix += "alignas(32) static constexpr std::uint8_t " + outArr + "_perm[" + number(nR) + "] = {";
                for (std::size_t i = 0; i < nR; ++i) {
                    if (i) prefix += ",";
                    prefix += number(ms->sharedPerm[i]);
                }
                prefix += "};\nalignas(32) std::uint8_t " + outArr + "_sh[" + number(nR) + "];\n";
                prefix += "grh_progsynth_load_perm_u8(&" + st.member + "[" + number(ms->sharedContigBase) + "], " +
                          outArr + "_perm, " + outArr + "_sh, " + number(nR) + "U);\n";
            } else {
                prefix += "alignas(32) const std::uint8_t " + outArr + "_sh[" + number(nR) + "] = {";
                for (std::size_t i = 0; i < nR; ++i) {
                    if (i) prefix += ",";
                    const auto vExpr = value(ms->sharedVals[i]);
                    prefix += ms->sharedInverts[i]
                        ? ("static_cast<std::uint8_t>(((" + vExpr + ") & 1U) == 0U)")
                        : ("static_cast<std::uint8_t>(" + vExpr + ")");
                }
                prefix += "};\n";
            }
            prefix += "alignas(64) const std::uint8_t " + outArr + "_m[" + number(nR * nC) + "] = {";
            for (std::size_t k = 0; k < nR * nC; ++k) {
                if (k) prefix += ",";
                const auto vExpr = value(ms->matVals[k]);
                prefix += (!ms->sharedSelects && ms->matInverts[k])
                    ? ("static_cast<std::uint8_t>(((" + vExpr + ") & 1U) == 0U)")
                    : ("static_cast<std::uint8_t>(" + vExpr + ")");
            }
            prefix += "};\n";
            if (ms->sharedSelects) {
                const char* fn = ms->isDot1b ? "grh_progsynth_mat_dot1b_u8" : "grh_progsynth_mat_mux1h_u8";
                prefix += std::string(fn) + "(" + outArr + "_sh, " + outArr + "_m, " + outArr + ", " +
                          number(nR) + "U, " + number(nC) + "U);\n}\n";
            } else {
                prefix += "grh_progsynth_mat_shared_data_u8(" + outArr + "_sh, " + outArr + "_m, " + outArr + ", " +
                          number(nR) + "U, " + number(nC) + "U, " + (ms->isDot1b ? "true" : "false") + ");\n}\n";
            }
        }
        std::string resExpr = outArr + "[" + number(outIdx) + "]";
        for (const auto rv : ms->colResiduals[outIdx])
            resExpr = "(" + resExpr + " | static_cast<std::uint8_t>(" + value(rv) + "))";
        const std::uint32_t maskBits = (1U << ms->colWidths[outIdx]) - 1U;
        return prefix + publishResult("static_cast<std::uint8_t>((" + resExpr + ") & " + number(maskBits) + "U)");
    }
    if (const auto* pm = local && localPlan_ ? localPlan_->maskedPopMatrix(*local) : nullptr) {
        const auto pmId = static_cast<std::uint32_t>(local->maskedPopMatrix);
        const bool isFirst = (local->maskedPopMatrixOutput & 0x100) != 0;
        const auto outIdx = static_cast<std::uint32_t>(local->maskedPopMatrixOutput & 0xFF);
        std::string prefix;
        if (isFirst) {
            std::vector<std::string> s0, s1, dv;
            s0.reserve(pm->selectors0.size());
            for (const auto v : pm->selectors0) s0.push_back(value(v));
            s1.reserve(pm->selectors1.size());
            for (const auto v : pm->selectors1) s1.push_back(value(v));
            dv.reserve(pm->dataVals.size());
            for (const auto v : pm->dataVals) dv.push_back(value(v));
            prefix = progsynth::emitMaskedPopMatrix(pmId, *pm, s0, s1, dv);
        }
        const std::uint32_t maskBits = pm->outputWidths[outIdx] >= 32 ? ~0U : ((1U << pm->outputWidths[outIdx]) - 1U);
        return prefix + publishResult("static_cast<std::uint8_t>(grh_ps_popm_" + number(pmId) + "[" +
                                      number(outIdx) + "] & " + number(maskBits) + "U)");
    }
    if (const auto* rt = local && localPlan_ ? localPlan_->reductionTile(*local) : nullptr) {
        auto tileDataExpr = [&](std::size_t idx, const auto& refs, const auto& vals) -> std::string {
            if (idx < refs.size() && refs[idx].state) {
                std::string expr = states_.at(refs[idx].state).member;
                for (const auto coord : refs[idx].indices) expr += "[" + number(coord) + "]";
                return expr;
            }
            return value(vals[idx]);
        };
        std::vector<std::string> se, de, pme, re;
        se.reserve(rt->sels.size());
        for (const auto v : rt->sels) se.push_back(value(v));
        de.reserve(rt->dataVals.size());
        for (std::size_t k = 0; k < rt->dataVals.size(); ++k)
            de.push_back(tileDataExpr(k, rt->dataStateRefs, rt->dataVals));
        re.reserve(rt->residuals.size());
        for (const auto v : rt->residuals) re.push_back(value(v));
        std::vector<std::vector<std::string>> pde(rt->packedTiles.size());
        pme.reserve(rt->packedTiles.size());
        for (std::size_t t = 0; t < rt->packedTiles.size(); ++t) {
            pme.push_back(value(rt->packedTiles[t].selMask));
            pde[t].reserve(rt->packedTiles[t].dataVals.size());
            for (std::size_t a = 0; a < rt->packedTiles[t].dataVals.size(); ++a)
                pde[t].push_back(tileDataExpr(a, rt->packedTiles[t].dataStateRefs, rt->packedTiles[t].dataVals));
        }
        return publishResult(progsynth::emitLocalReductionTile(*rt, se, de, pme, pde, re));
    }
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
            std::vector<simplify::ReadIndex> indexes;
            simplify::appendReadIndexes(graph_, op, indices, indexes);
            return arrayRead(result, type, readAddress(state.type.shape, indexes), state.member,
                             local->expressionWidth);
        }
        const auto project = [&](std::size_t index) {
            const auto& part = expression->parts[index];
            auto bits = value(part.value);
            if (part.low != 0)
                bits = "(" + bits + " >> " + number(part.low) + ")";
            return cast(uintType(part.width, true), bits);
        };
        switch (expression->kind) {
        case grh::op::concat: return publishResult(project(0));
        case grh::op::bitNot: return publishResult("~" + project(0));
        case grh::op::bitAnd: return publishResult("(" + project(0) + " & " + project(1) + ")");
        case grh::op::bitOr: return publishResult("(" + project(0) + " | " + project(1) + ")");
        case grh::op::bitXor: return publishResult("(" + project(0) + " ^ " + project(1) + ")");
        case grh::op::bitXnor: return publishResult("~(" + project(0) + " ^ " + project(1) + ")");
        case grh::op::reduceOr:
        case grh::op::reduceNor:
        case grh::op::reduceAnd:
        case grh::op::reduceNand:
        case grh::op::reduceXor:
        case grh::op::reduceXnor: {
            const bool isXor = expression->kind == grh::op::reduceXor || expression->kind == grh::op::reduceXnor;
            const bool isAnd = expression->kind == grh::op::reduceAnd || expression->kind == grh::op::reduceNand;
            const bool invert = expression->kind == grh::op::reduceNor || expression->kind == grh::op::reduceNand ||
                                expression->kind == grh::op::reduceXnor;
            const std::string_view opSym = isXor ? " ^ " : (isAnd ? " & " : " | ");
            const std::string_view cmpSym = invert ? " == 0" : " != 0";
            constexpr std::size_t kChunk = 16;
            const auto& parts = expression->parts;
            auto joinTerms = [&](std::size_t begin, std::size_t end) {
                std::string expr;
                for (std::size_t i = begin; i < end; ++i) {
                    if (i > begin) expr += opSym;
                    expr += "static_cast<std::uint32_t>(" + value(parts[i].value) + ")";
                }
                return expr;
            };
            if (parts.size() <= kChunk) {
                return publishResult("((" + joinTerms(0, parts.size()) + ") & 1U)" + std::string(cmpSym));
            }
            std::string code = "{\n";
            std::vector<std::string> level;
            const std::size_t numChunks = (parts.size() + kChunk - 1) / kChunk;
            level.reserve(numChunks);
            for (std::size_t c = 0; c < numChunks; ++c) {
                const auto name = "grh_red_" + number(c);
                const auto end = std::min(parts.size(), (c + 1) * kChunk);
                code += "const std::uint32_t " + name + " = " + joinTerms(c * kChunk, end) + ";\n";
                level.push_back(name);
            }
            std::size_t gen = 0;
            while (level.size() > kChunk) {
                std::vector<std::string> nextLevel;
                const std::size_t nextChunks = (level.size() + kChunk - 1) / kChunk;
                nextLevel.reserve(nextChunks);
                for (std::size_t c = 0; c < nextChunks; ++c) {
                    const auto name = "grh_red_l" + number(gen) + "_" + number(c);
                    const auto end = std::min(level.size(), (c + 1) * kChunk);
                    std::string expr;
                    for (std::size_t i = c * kChunk; i < end; ++i) {
                        if (i > c * kChunk) expr += opSym;
                        expr += level[i];
                    }
                    code += "const std::uint32_t " + name + " = " + expr + ";\n";
                    nextLevel.push_back(name);
                }
                level = std::move(nextLevel);
                ++gen;
            }
            std::string finalExpr;
            for (std::size_t i = 0; i < level.size(); ++i) {
                if (i > 0) finalExpr += opSym;
                finalExpr += level[i];
            }
            code += publishResult("((" + finalExpr + ") & 1U)" + std::string(cmpSym));
            return code + "}\n";
        }
        case grh::op::mux: {
            if (expression->readLow != 0) {
                auto emitArm = [&](int32_t armTag, ValueId armVal, const std::string& outName) {
                    ValueNames innerLocals;
                    if (locals_) innerLocals = *locals_;
                    std::string decls;
                    std::vector<OperationId> mffcOps;
                    for (const auto& part : expression->parts) {
                        if (part.low != armTag) continue;
                        const auto mffcOp = graph_.valueDef(part.value);
                        const auto mffcType = storageType(graph_, part.value, elements_);
                        const auto tmpName = "grh_sh_" + number(part.value.index);
                        innerLocals[part.value] = tmpName;
                        decls += privateType(mffcType) + " " + tmpName + "{};\n";
                        mffcOps.push_back(mffcOp);
                    }
                    Lowering inner = *this;
                    inner.locals_ = &innerLocals;
                    std::string body;
                    for (const auto mffcOp : mffcOps) {
                        const auto tmpRes = graph_.opResults(mffcOp).front();
                        const auto asmName = "grh_sh_asm_" + number(mffcOp.index);
                        if (auto assembly = inner.assembly(mffcOp, asmName)) {
                            body += "{\n" + assembly->type + " " + asmName + " = " + assembly->initial + ";\n";
                            for (const auto& step : assembly->steps) body += step;
                            body += inner.publish(tmpRes, asmName) + "}\n";
                        } else {
                            body += inner.pure(mffcOp, tmpRes, nullptr);
                        }
                    }
                    return decls + body + outName + " = " + inner.value(armVal) + ";\n";
                };
                const auto outName = "grh_sh_out_" + number(result.index);
                if (expression->readLow == 3) {
                    return "{\n" + privateType(type) + " " + outName + "{};\n" +
                           "if (" + predicate(expression->condition) + ") {\n" +
                           emitArm(1, expression->array, outName) +
                           "} else {\n" +
                           emitArm(2, expression->priorityFallback, outName) +
                           "}\n" + publishResult(outName) + "}\n";
                }
                const std::string condExpr = expression->readLow == 1
                    ? predicate(expression->condition)
                    : ("!(" + predicate(expression->condition) + ")");
                return "{\n" + privateType(type) + " " + outName + "{};\n" +
                       "if (" + condExpr + ") {\n" +
                       emitArm(1, expression->array, outName) +
                       "} else {\n" + outName + " = " + value(expression->priorityFallback) + ";\n}\n" +
                       publishResult(outName) + "}\n";
            }
            if (expression->priorityFallback) {
                std::string terms;
                for (const auto& part : expression->parts) {
                    if (!terms.empty()) terms += " | ";
                    terms += value(part.value);
                }
                return publishResult("(__builtin_unpredictable((" + terms + ") != 0) ? " +
                    scalarLiteral(expression->selectConstants[1], type.width) + " : " +
                    value(expression->priorityFallback) + ")");
            }
            const auto test = predicate(expression->condition);
            if (expression->parts.empty())
                return publishResult(selectConstants(test, type.width, expression->selectConstants));
            const auto yes = project(0);
            const auto no = project(1);
            return publishResult("(" + test + " ? " + yes + " : " + no + ")");
        }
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
        // Simplify checkpoints may predate the unsigned lower-bound fold.
        if (compare) {
            if (const auto bit = simplify::unsignedZeroComparison(graph_, op))
                return publishResult(*bit ? "1U" : "0U");
        }
        const auto sign = aType.isSigned && bType.isSigned;
        const auto width = std::max({aType.width, bType.width, compare ? 1 : type.width}) + (divide && sign);
        const auto read = [&](std::size_t i, const LogicalType& source) {
            auto bits = logicValue(operand(i), source, width, sign);
            if (sign && !compare && !divide) bits = cast(uintType(width, true), bits);
            return bits;
        };
        const auto left = read(0, aType);
        const auto right = read(1, bType);
        if (divide && !sign && width <= 64) {
            const auto helper = kind == grh::op::div ? "grh_runtime::udivFast(" : "grh_runtime::umodFast(";
            return publishResult(helper + left + ", " + right + ")");
        }
        auto expression = "(" + left + " " + std::string(symbol) + " " + right + ")";
        if (divide) expression = "(" + right + " == 0 ? 0 : " + expression + ")";
        if (kind == grh::op::bitXnor) expression = "~" + expression;
        return publishResult(std::move(expression));
    };
    const auto indexed = [&](std::size_t first, std::span<const int64_t> dims) {
        std::vector<std::string> indexes;
        for (std::size_t index = first; index < args.size(); ++index)
            indexes.push_back(operand(index));
        std::vector<simplify::ReadIndex> accesses;
        simplify::appendReadIndexes(graph_, op, indexes, accesses);
        return readAddress(dims, accesses);
    };
    const auto inlineLayout = [&](const LogicalType& source, std::string& expr) {
        if (source.shape == type.shape || simplify::sameFlatArrayLayout(source, type)) return true;
        const auto count = std::min(source.width, type.width);
        if (!partition::inlineProjection(source, type, 0, count)) return false;
        if (readStats_) {
            if (type.shape.empty()) ++readStats_->nativePack;
            else if (source.shape.empty()) ++readStats_->nativeUnpack;
        }
        expr = projectNative(source.leafWidth(), type, 0, 0, count,
            [&](int64_t lane) { return source.shape.empty() ? expr : cellAt(expr, "0", lane); });
        return true;
    };
    const auto copyLayout = [&](const LogicalType& source, const std::string& expr) {
        return "grh_runtime::copyBits(converted, " + number(type.leafWidth()) + ", 0, " + expr +
               ", " + number(source.leafWidth()) + ", 0, " + number(type.width) + ");\n";
    };
    switch (kind) {
    case sim::op::packedLogic: {
        using grhsim_packed::Op;
        const auto code = readAttribute<int64_t>(graph_, op, "packedOpcode").value();
        const auto operation = static_cast<Op>(code);
        const auto width = (grhsim_packed::outputWidth(operation) ? type.width : operandType(0).width) / 2;
        std::string expr = "wolvrix::grhsim_packed::apply(static_cast<wolvrix::grhsim_packed::Op>(" +
                           number(code) + "), " + number(width);
        for (std::size_t i = 0; i < args.size(); ++i) expr += ", " + operand(i);
        return publishResult(expr + ")");
    }
    case grh::op::constant:
        return publishResult(literal(readAttribute<std::string>(graph_, op, "constValue").value(), type));
    case grh::op::assign: {
        const auto source = operandType(0);
        auto expr = operand(0);
        if (!inlineLayout(source, expr))
            return "{\n" + privateType(type) + " converted{};\n" + copyLayout(source, expr) +
                   publishResult("converted") + "}\n";
        if (source.kind == ValueType::Logic && source.shape.empty() && type.shape.empty() &&
            source.isSigned && type.width > source.width) {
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
        const auto test = operandType(0).shape.empty() ? condition(operand(0)) : "grh_runtime::any(" + operand(0) + ")";
        return publishResult(kind == grh::op::reduceOr ? test : "!(" + test + ")");
    }
    case grh::op::reduceXor:
    case grh::op::reduceXnor: {
        const auto width = operandType(0).width;
        const auto invert = kind == grh::op::reduceXnor ? " ^ 1u" : "";
        if (width >= 2 && width <= 256 && operandType(0).shape.empty()) {
            // The shift tree includes exactly bit_ceil(width) low bits.
            // Preserve its treatment of padding in a native storage word.
            const auto range = std::bit_ceil(static_cast<unsigned>(width));
            const auto bits = cast("unsigned _BitInt(" + number(range) + ")", operand(0));
            return publishResult("(__builtin_popcountg(" + bits + ") & 1u)" + invert);
        }
        auto code = "{\nauto bits = " + operand(0) + ";\n";
        code += "for (unsigned shift = 1; shift < " + number(width) + "; shift *= 2) bits ^= bits >> shift;\n";
        return code + publishResult(std::string("(bits & 1u)") + invert) + "}\n";
    }
    case grh::op::shl:
    case grh::op::lShr:
    case grh::op::aShr:
    case grh::op::sliceDynamic: {
        const auto source = operandType(0);
        const auto shift = operand(1);
        const auto shiftWidth = operandType(1).width;
        const auto amount = cast("unsigned", shift);
        if (kind == grh::op::shl && phase_ == Phase::Compute && type.width >= 8192 &&
            !largeWidth(type.width) && source.width == type.width && shiftWidth <= 32 &&
            source.domain == LogicDomain::TwoState && type.domain == LogicDomain::TwoState &&
            source.shape.empty() && type.shape.empty() && !compute_.contains(result) &&
            !boundaries_.contains(result) && !activity_.hasOutputDirty(result) && simpleLvalue(operand(0))) {
            return "grh_runtime::wideShiftLeft<" + number(type.width) + ">(" + storage(result, true) +
                   ", " + operand(0) + ", " + amount + ");\n";
        }
        const bool arithmetic = kind == grh::op::aShr && source.isSigned;
        const auto sign = arithmetic ? "(" + signedValue(operand(0), source.width) + " < 0)" : "";
        const auto overflow = arithmetic ? "(" + sign + " ? " + mask(type.width) + " : 0)" : "0";
        const auto width = kind == grh::op::shl ? std::max(source.width, type.width) : source.width;
        auto bits = arithmetic ? signedValue(operand(0), source.width)
                               : logicValue(operand(0), source, width, false);
        const auto shifted = "(" + bits + (kind == grh::op::shl ? " << " : " >> ") + amount + ")";
        if (simplify::shiftAlwaysInRange(shiftWidth, width))
            return publishResult(shifted);
        return publishResult("(" + shift + " < " + number(width) + " ? " + clean(shifted, type) + " : " + overflow + ")");
    }
    case grh::op::mux: {
        const auto test = predicate(args[0]);
        auto trueValue = local && local->selectTrue ? local->selectTrue : args[1];
        const auto falseValue = local && local->selectFalse ? local->selectFalse : args[2];
        using partition::LocalSelect;
        auto select = local ? local->select : LocalSelect::None;
        if (!local && activity_.eventTwoLayer && (phase_ == Phase::Event || phase_ == Phase::Output) &&
            simplify::nativeScalar(graph_, result) && simplify::nativeScalar(graph_, args[1]) &&
            simplify::nativeScalar(graph_, args[2])) {
            const auto ones = UINT64_MAX >> (64 - type.width);
            const auto constant = [&](ValueId arm) -> std::optional<std::uint64_t> {
                if (const auto bits = simplify::logicConstant(graph_, arm)) return bits->getRawPtr()[0] & ones;
                return std::nullopt;
            };
            const auto yes = constant(args[1]);
            const auto no = constant(args[2]);
            if (yes && no) {
                if (type.width != 1 || yes == no)
                    return publishResult(selectConstants(test, type.width, {*no, *yes}));
                select = *yes ? LocalSelect::Condition : LocalSelect::NotCondition;
            } else if (no && (!*no || *no == ones)) {
                select = *no ? LocalSelect::OnesFalse : LocalSelect::MaskTrue;
            } else if (yes && (!*yes || *yes == ones)) {
                select = *yes ? LocalSelect::OnesTrue : LocalSelect::MaskFalse;
                trueValue = args[2]; // The mask cases consume only the variable arm.
            }
        }
        const auto onTrue = [&] { return value(trueValue); };
        const auto onFalse = [&] { return value(falseValue); };
        switch (select) {
        case partition::LocalSelect::And: return publishResult("(" + test + " & " + onTrue() + ")");
        case partition::LocalSelect::Or: return publishResult("(" + test + " | " + onTrue() + ")");
        case partition::LocalSelect::AndNot: return publishResult("(!" + test + " & " + onTrue() + ")");
        case partition::LocalSelect::OrNot: return publishResult("(!" + test + " | " + onTrue() + ")");
        case partition::LocalSelect::Condition: return publishResult(test);
        case partition::LocalSelect::NotCondition: return publishResult("!" + test);
        case partition::LocalSelect::MaskTrue: case partition::LocalSelect::MaskFalse:
        case partition::LocalSelect::OnesTrue: case partition::LocalSelect::OnesFalse: {
            const auto wide = uintType(type.width, true);
            const auto bit = cast(wide, test);
            const bool positive = select == LocalSelect::MaskTrue || select == LocalSelect::OnesTrue;
            const bool maskData = select == LocalSelect::MaskTrue || select == LocalSelect::MaskFalse;
            auto bits = positive ? "(0 - " + bit + ")" : "(" + bit + " - 1)";
            // Clang 22 SLP can mix lanes in replicated i16 one-hot
            // reductions. Isolate just their masks, leaving data vectorizable.
            if (activity_.byteDispatch() && maskData &&
                type.width > 8 && type.width <= 16)
                bits = "scalarActivityMask(" + bits + ")";
            return publishResult("(" + bits + (maskData ? " & " : " | ") + cast(wide, onTrue()) + ")");
        }
        case partition::LocalSelect::None: {
            auto yes = onTrue();
            auto no = onFalse();
            if (type.kind == ValueType::Logic && type.shape.empty() && type.width <= 64) {
                const auto narrowLogic = [&](ValueId value) {
                    const auto arm = storageType(graph_, value, elements_);
                    return arm.kind == ValueType::Logic && arm.shape.empty() && arm.width <= 64;
                };
                // These operands are slots, cached locals or literals.
                // Projected bit slices use the separate lowering above.
                if (narrowLogic(args[0]) && narrowLogic(trueValue) && narrowLogic(falseValue))
                    return publishResult("(__builtin_unpredictable(" + test + ") ? " + yes + " : " + no + ")");
            }
            if (type.kind == ValueType::Logic) {
                // SV mux arms may carry the same bits as differently shaped arrays or packed scalars.
                const auto yesType = storageType(graph_, trueValue, elements_);
                const auto noType = storageType(graph_, falseValue, elements_);
                const bool directYes = inlineLayout(yesType, yes);
                const bool directNo = inlineLayout(noType, no);
                if (!directYes || !directNo) {
                    return "{\n" + privateType(type) + " converted{};\nif (" + test + ") {\n" +
                           (directYes ? "converted = " + yes + ";\n" : copyLayout(yesType, yes)) +
                           "} else {\n" +
                           (directNo ? "converted = " + no + ";\n" : copyLayout(noType, no)) +
                           "}\n" + publishResult("converted") + "}\n";
                }
            }
            if (type.kind == ValueType::String && (stringLiteral(trueValue) || stringLiteral(falseValue))) {
                yes = cast("std::string_view", yes);
                no = cast("std::string_view", no);
            }
            return publishResult("(" + test + " ? " + yes + " : " + no + ")");
        }
        }
        throw std::invalid_argument("Invalid stage-three local selection");
    }
    case sim::op::ctz:
    case sim::op::clz:
    case sim::op::popcount: {
        // The generic builtins retain the exact precision, including partial words.
        const auto input = cast("unsigned _BitInt(" + number(operandType(0).width) + ")", operand(0));
        if (kind == sim::op::popcount) return publishResult("__builtin_popcountg(" + input + ")");
        const std::string builtin = kind == sim::op::ctz ? "__builtin_ctzg" : "__builtin_clzg";
        return publishResult("(" + input + " ? " + builtin + "(" + input + ") : " + operand(1) + ")");
    }
    case sim::op::bitpack: {
        std::string packed;
        int32_t offset = 0;
        for (size_t i = 0; i < args.size(); ++i) {
            if (i) packed += " | ";
            packed += "(" + cast(uintType(type.width, true), clean(operand(i), operandType(i))) +
                      " << " + number(offset) + ")";
            offset += operandType(i).width;
        }
        return publishResult("(" + packed + ")");
    }
    case sim::op::oneHotMux: {
        const auto select = clean(operand(0), operandType(0));
        const auto index = "__builtin_ctzg(" + select + ")";
        const auto word = uintType(type.width);
        const auto zero = cast(word, "0");
        const auto lookup = [&](const std::string& table, const std::string& base) {
            return publishResult("(" + select + " ? " + table + "[" + base + index + "] : " + zero + ")");
        };
        if (std::ranges::all_of(args.subspan(1), [&](ValueId v) {
                const auto def = graph_.valueDef(v);
                return def && graph_.opKind(def) == grh::op::constant;
            })) {
            if (type.width > 0 && type.width <= 64) {
                const std::uint64_t valMask = UINT64_MAX >> (64 - type.width);
                std::vector<std::uint64_t> cVals;
                std::vector<std::string> cSpellings;
                cVals.reserve(args.size() - 1);
                cSpellings.reserve(args.size() - 1);
                bool allTwoStateU64 = true;
                for (size_t i = 1; i < args.size(); ++i) {
                    const auto bits = simplify::logicConstant(graph_, args[i]);
                    if (!bits || bits->hasUnknown() || bits->getBitWidth() > 64) {
                        allTwoStateU64 = false;
                        break;
                    }
                    cVals.push_back(bits->getRawPtr()[0] & valMask);
                    cSpellings.push_back(operand(i));
                }
                if (allTwoStateU64) {
                    if (auto folded = progsynth::tryEmitFoldedOneHotMuxConst(
                            select, operandType(0).width, word, zero, cVals, cSpellings))
                        return publishResult(*folded);
                }
            }
            std::string table = "{\nstatic constexpr " + word + " choices[] = {";
            for (size_t i = 1; i < args.size(); ++i) table += cast(word, operand(i)) + ",";
            return table + "};\n" + lookup("choices", "") + "}\n";
        }
        const auto first = operand(1);
        const auto bracket = first.rfind('[');
        if (simpleLvalue(first) && bracket != first.npos && first.back() == ']') {
            const auto base = first.substr(0, bracket);
            const auto end = first.data() + first.size() - 1;
            size_t start = 0;
            const auto parsed = std::from_chars(first.data() + bracket + 1, end, start);
            bool contiguous = parsed.ec == std::errc{} && parsed.ptr == end;
            for (size_t i = 2; contiguous && i < args.size(); ++i)
                contiguous = operand(i) == base + "[" + number(start + i - 1) + "]";
            if (contiguous) return lookup(base, number(start) + " + ");
        }
        std::string terms;
        for (size_t i = 1; i < args.size(); ++i) {
            if (i > 1) terms += " | ";
            terms += "(((" + select + " >> " + number(i - 1) + ") & 1u) ? " + operand(i) + " : " + zero + ")";
        }
        return publishResult("(" + terms + ")");
    }
    case grh::op::concat: {
        const auto wide = uintType(type.width, true);
        std::string expr;
        const auto append = [&](ValueId id, const LogicalType& source, int32_t offset, int32_t width) {
            if (simplify::constantZero(graph_, id)) return;
            auto arg = value(id);
            if (width > source.width) {
                arg = repeatBit(wide, arg, width);
            } else {
                // Storage and literals are normalized. Conservatively clean cached inputs.
                if (loads_ && loads_->contains(localPlan_ ? localPlan_->canonical(id) : id))
                    arg = clean(arg, source);
                arg = cast(wide, arg);
            }
            if (!expr.empty()) expr += " | ";
            expr += offset ? "(" + arg + " << " + number(offset) + ")" : arg;
        };
        if (!scalarConcat(graph_, args, type, elements_, append))
            throw std::invalid_argument("Missing concat assembly");
        return publishResult(expr.empty() ? "0" : "(" + expr + ")");
    }
    case grh::op::replicate: {
        const auto repeats = readAttribute<int64_t>(graph_, op, "rep").value();
        const auto width = operandType(0).width;
        const auto wide = uintType(type.width, true);
        if (type.shape.empty() && type.width <= 64 && width > 0 && repeats > 0 &&
            repeats <= 64 / width && width * repeats == type.width) {
            if (width == 1) return publishResult(repeatBit(wide, operand(0), type.width));
            std::uint64_t multiplier = 0;
            for (int32_t offset = 0; offset < type.width; offset += width)
                multiplier |= std::uint64_t{1} << offset;
            return publishResult("(" + cast(wide, clean(operand(0), width)) + " * " +
                                 scalarLiteral(multiplier, type.width) + ")");
        }
        const auto item = cast(wide, operand(0));
        return "{\n" + wide + " bits = 0;\n"
               "for (unsigned i = 0; i < " + number(repeats) + "; ++i) bits |= " +
               item + " << (i * " + number(width) + ");\n" +
               publishResult("bits") + "}\n";
    }
    case grh::op::sliceStatic: {
        const auto low = readAttribute<int64_t>(graph_, op, "sliceStart").value();
        const auto source = operandType(0);
        if (simplify::sliceHasNoOverlap(low, source.width, type.width))
            return publishResult(type.shape.empty() ? "0" : privateType(type) + "{}");
        if (!source.shape.empty() || !type.shape.empty()) {
            const auto from = std::max<int64_t>(0, low);
            const auto into = std::max<int64_t>(0, -low);
            const auto count = std::min(source.width - from, type.width - into);
            if (partition::inlineProjection(source, type, from, count)) {
                if (readStats_) ++readStats_->nativeArraySlices;
                const auto expr = operand(0);
                return publishResult(projectNative(source.leafWidth(), type, from, into, count,
                    [&](int64_t lane) { return source.shape.empty() ? expr : cellAt(expr, "0", lane); }));
            }
            return "{\n" + privateType(type) + " sliced{};\n"
                   "grh_runtime::copyBits(sliced, " + number(type.leafWidth()) + ", " + number(into) +
                   ", " + operand(0) + ", " + number(source.leafWidth()) + ", " + number(from) +
                   ", " + number(count) + ");\n" + publishResult("sliced") + "}\n";
        }
        if (low >= 0) {
            const auto src = operand(0);
            if (source.domain == LogicDomain::TwoState && type.domain == LogicDomain::TwoState &&
                source.width > 64 && !largeWidth(source.width) && type.width > 0 && type.width <= 64 &&
                (!local || local->expression < 0) && simpleLvalue(src)) {
                // _BitInt padding above the declared width is unspecified.
                const auto bits = std::min<int64_t>(type.width, source.width - low);
                const auto offset = low / 64 * 8;
                const auto shift = low % 64;
                const auto limb = [&](int64_t byte) {
                    return "grh_runtime::loadBitIntLimb(" + src + ", " + number(byte) + "U)";
                };
                auto expr = limb(offset);
                if (shift) expr = "(" + expr + " >> " + number(shift) + "U)";
                if (shift + bits > 64)
                    expr = "(" + expr + " | (" + limb(offset + 8) + " << " + number(64 - shift) + "U))";
                if (bits < 64) expr = "(" + expr + " & " + mask(bits) + ")";
                return publishResult(cast(uintType(type.width, true), expr));
            }
            return publishResult("(" + src + " >> " + number(low) + ")");
        }
        const auto width = std::max(source.width, type.width);
        const auto bits = logicValue(operand(0), source, width, false);
        return publishResult("(" + bits + " << " + number(-low) + ")");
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
            if (partition::inlineProjection(state.type, type, 0, type.width)) {
                if (readStats_) ++readStats_->nativePack;
                auto bits = projectNative(leaf, type, 0, 0, type.width,
                    [&](int64_t lane) { return cellAt(state.member, access.offset, lane); });
                return publishResult(readOrZero(access, std::move(bits), type));
            }
            const auto copy = "grh_runtime::copyBits(packed, " + number(type.width) + ", 0, " +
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
            const auto updateType = graph_.valueLogicalType(update.data);
            const bool select = activity_.eventTwoLayer && updateType.shape.empty() &&
                updateType.kind == ValueType::Logic && updateType.domain == LogicDomain::TwoState &&
                updateType.width <= 64 && smallLeafArray(type);
            const auto access = activity_.eventTwoLayer
                ? writeAddress(graph_, std::span(type.shape).first(indices.size()), update.indices, indices, select)
                : address(type.shape, indices);
            const auto patch = value(update.data);
            std::string guard;
            if (!activity_.eventTwoLayer || !simplify::constantEnable(graph_, update.enable))
                addPredicate(guard, condition(value(update.enable)), select);
            if (!access.valid.empty()) {
                if (!guard.empty()) guard += select ? " & " : " && ";
                guard += access.valid;
            }
            if (select && !guard.empty()) {
                const auto element = uintType(type.leafWidth());
                assembly.steps.push_back("{\nconst bool grh_ok = " + guard + ";\n" +
                    "auto& grh_slot = " + bits + "[" + safeOffset(access, "grh_ok") + "];\n" +
                    assignment("grh_slot", cast(element, "__builtin_unpredictable(grh_ok) ? " +
                        cast(element, patch) + " : grh_slot")) + "}\n");
                continue;
            }
            const auto copy = updateType.shape.empty() ? bits + "[" + access.offset + "] = " + patch + ";\n"
                : "std::copy(" + patch + ".begin(), " + patch + ".end(), " + bits + ".data() + (" +
                    "(" + access.offset + ") * " + number(updateType.width / updateType.leafWidth()) + "));\n";
            assembly.steps.push_back(guard.empty() ? copy : guarded(guard, copy));
        }
    } else {
        const auto args = graph_.opOperands(op);
        if (kind == grh::op::concat && scalarConcat(graph_, args, type, elements_, [](auto&&...) {}))
            return std::nullopt;
        const auto representation = kind == grh::op::concat ? planConcat(graph_, args, type, elements_) : Concat::Flat;
        // Fast little-endian byte-aligned _BitInt concat (e.g. 17136b/17808b DPI vectors & 72b structs):
        // store each byte-aligned leaf directly into reinterpret_cast<std::uint8_t*>(&bits) + byteOff,
        // eliminating _BitInt(144..17808) PairTree shift chains and multi-KB stack spills!
        if (kind == grh::op::concat && type.shape.empty() && type.kind == ValueType::Logic &&
            type.domain == LogicDomain::TwoState && type.width > 64 && !largeWidth(type.width) &&
            type.width % 8 == 0 && args.size() >= 2 &&
            std::ranges::all_of(args, [&](ValueId arg) {
                const auto lt = storageType(graph_, arg, elements_);
                return lt.shape.empty() && lt.kind == ValueType::Logic &&
                       lt.domain == LogicDomain::TwoState && lt.width > 0 && lt.width % 8 == 0 &&
                       !largeWidth(lt.width);
            })) {
            std::string fastBody = "auto* const grh_bp = reinterpret_cast<std::uint8_t*>(&" + bits + ");\n";
            int32_t byteOff = 0;
            for (auto it = args.rbegin(); it != args.rend(); ++it) {
                const auto arg = *it;
                const auto w = graph_.valueWidth(arg);
                const auto nbytes = w / 8;
                if (const auto cst = simplify::logicConstant(graph_, arg);
                    cst && !cst->hasUnknown() && cst->countOnes() == 0) {
                    byteOff += nbytes;
                    continue;
                }
                const auto vExpr = value(arg);
                if (w == 8) {
                    fastBody += "grh_bp[" + number(byteOff) + "] = static_cast<std::uint8_t>(" + vExpr + ");\n";
                } else if (w <= 64) {
                    const auto uType = uintType(w);
                    fastBody += "{ const " + uType + " grh_v = static_cast<" + uType + ">(" + vExpr +
                                "); std::memcpy(grh_bp + " + number(byteOff) + ", &grh_v, " + number(nbytes) + "); }\n";
                } else if (simpleLvalue(vExpr) && storageType(graph_, arg, elements_).width == w) {
                    fastBody += "std::memcpy(grh_bp + " + number(byteOff) + ", &" + vExpr + ", " +
                                number(nbytes) + ");\n";
                } else {
                    const auto uType = uintType(w, true);
                    fastBody += "{ const " + uType + " grh_v = static_cast<" + uType + ">(" + vExpr +
                                "); std::memcpy(grh_bp + " + number(byteOff) + ", &grh_v, " + number(nbytes) + "); }\n";
                }
                byteOff += nbytes;
            }
            std::string slowBody;
            int32_t bitOff = 0;
            for (auto it = args.rbegin(); it != args.rend(); ++it) {
                const auto arg = *it;
                const auto w = graph_.valueWidth(arg);
                if (const auto cst = simplify::logicConstant(graph_, arg);
                    cst && !cst->hasUnknown() && cst->countOnes() == 0) {
                    bitOff += w;
                    continue;
                }
                slowBody += bits + " |= " + cast(wide, value(arg)) + " << " + number(bitOff) + ";\n";
                bitOff += w;
            }
            assembly.steps.push_back(
                "if constexpr (std::endian::native == std::endian::little) {\n" + fastBody +
                "} else {\n" + slowBody + "}\n");
            return assembly;
        }
        if (representation == Concat::PairTree) {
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
        if (useRepeatFill(graph_, args, type, elements_)) {
            assembly.steps.push_back(bits + ".fill(" + value(args.front()) + ");\n");
            return assembly;
        }
        if (representation == Concat::WordGroups || representation == Concat::BitGroups) {
            // Narrow partial masks before combining them in the result's carrier.
            const bool bitGroups = representation == Concat::BitGroups;
            const int32_t wordWidth = bitGroups ? 16 : 64;
            const auto wordType = uintType(wordWidth, true);
            const auto word = bits + "_word";
            assembly.steps.push_back(wordType + " " + word + " = 0;\n");
            const auto appendWord = [&](int32_t offset) {
                // Keep long narrow OR reductions separate. SLP can otherwise
                // reconstruct a single very wide reduction across the words.
                const auto chunk = activity_.byteDispatch() && !bitGroups && args.size() >= 256
                    ? "scalarActivityMask(" + word + ")" : word;
                assembly.steps.push_back(bits + " |= " + cast(wide, chunk) + " << " + number(offset) + ";\n");
            };
            int32_t offset = 0;
            for (auto arg = args.rbegin(); arg != args.rend(); ++arg) {
                const auto width = graph_.valueWidth(*arg);
                const auto shift = offset % wordWidth;
                const auto item = cast(wordType, value(*arg));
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
            const auto repeat = repeatedLeaves(graph_, args, i, kind == grh::op::concat, offset, type, elements_);
            i += repeat - 1;
            // The flat accumulator starts at zero, including every array leaf.
            if (graph_.valueDomain(args[slot]) == LogicDomain::TwoState) {
                const auto bits = simplify::logicConstant(graph_, args[slot]);
                if (bits && !bits->hasUnknown() && bits->countOnes() == 0) {
                    offset += static_cast<int32_t>(repeat) * graph_.valueWidth(args[slot]);
                    continue;
                }
            }
            const auto arg = value(args[slot]);
            if (repeat > 1) {
                assembly.steps.push_back("std::fill_n(" + bits + ".data() + " + number(offset / type.leafWidth()) +
                                         ", " + number(repeat) + ", " + arg + ");\n");
                offset += static_cast<int32_t>(repeat) * type.leafWidth();
                continue;
            }
            if (kind == grh::op::concat) {
                const auto source = storageType(graph_, args[slot], elements_);
                switch (planConcatLeaf(type, source, offset)) {
                case ConcatLeaf::Shift: {
                    const auto item = cast(wide, arg);
                    assembly.steps.push_back(bits + " |= " + item + " << " + number(offset) + ";\n");
                    break;
                }
                case ConcatLeaf::NativePack: {
                    if (readStats_) ++readStats_->nativePack;
                    auto packed = source;
                    packed.shape.clear();
                    const auto item = projectNative(source.leafWidth(), packed, 0, 0, source.width,
                        [&](int64_t lane) { return cellAt(arg, "0", lane); });
                    assembly.steps.push_back(bits + " |= " + cast(wide, item) + " << " + number(offset) + ";\n");
                    break;
                }
                case ConcatLeaf::StoreLeaf:
                    assembly.steps.push_back(bits + "[" + number(offset / type.leafWidth()) +
                                             "] = " + arg + ";\n");
                    break;
                case ConcatLeaf::CopyLeaves: {
                    const auto destination = bits + ".data() + " + number(offset / type.leafWidth());
                    assembly.steps.push_back("std::copy(" + arg + ".begin(), " + arg +
                                             ".end(), " + destination + ");\n");
                    break;
                }
                case ConcatLeaf::NativeInsert: {
                    const auto src = source.leafWidth();
                    const auto dst = type.leafWidth();
                    for (int32_t bit = 0; bit < source.width;) {
                        const auto from = bit % src;
                        const auto into = (offset + bit) % dst;
                        const auto take = std::min({source.valueWidth() - bit, src - from, dst - into});
                        auto item = source.shape.empty() ? arg : cellAt(arg, "0", bit / src);
                        if (from) item = "(" + item + " >> " + number(from) + ")";
                        item = cast(uintType(dst, true), clean(item, take));
                        if (into) item += " << " + number(into);
                        assembly.steps.push_back(cellAt(bits, "0", (offset + bit) / dst) + " |= " + item + ";\n");
                        bit += take;
                    }
                    break;
                }
                case ConcatLeaf::CopyBits:
                    assembly.steps.push_back("grh_runtime::copyBits(" + bits + ", " +
                        number(type.leafWidth()) + ", " + number(offset) + ", " + arg + ", " +
                        number(source.leafWidth()) + ", 0, " + number(source.width) + ");\n");
                    break;
                }
            } else if (graph_.valueLogicalType(args[slot]).shape.empty()) {
                assembly.steps.push_back(bits + "[" + number(slot) + "] = " + arg + ";\n");
            } else {
                assembly.steps.push_back("std::copy(" + arg + ".begin(), " + arg + ".end(), " +
                    bits + ".data() + " + number(offset / type.leafWidth()) + ");\n");
            }
            offset += graph_.valueWidth(args[slot]);
        }
        // Flat concat fields are disjoint. Insert large bit planes MSB first
        // to avoid quadratic SLP searches on long low-to-high _BitInt chains.
        if (kind == grh::op::concat && args.size() >= 1024 && !type.shape.empty() &&
            type.leafWidth() > 64 && !largeWidth(type.leafWidth()) &&
            std::ranges::all_of(args, [&](ValueId arg) { return graph_.valueWidth(arg) == 1; }))
            std::ranges::reverse(assembly.steps);
    }
    return assembly;
}

std::string sampleOnly(std::string code) {
    return std::string(sampleBegin) + std::move(code) + std::string(sampleEnd);
}

std::string sampleObserve(std::size_t id, std::string_view value, int32_t leafBits, SampleKind kind) {
    const auto args = number(id) + ", " + number(leafBits) + ", " + std::string(value);
    if (kind == SampleKind::Source) return sampleOnly("grh_sample_.source(" + args + ");\n");
    return sampleOnly("grh_sample_.value(" + args + (kind == SampleKind::Input ? ", true);\n" : ");\n"));
}

std::string Lowering::sampleWrite(OperationId state) const {
    if (!sampling_) return {};
    const auto found = sampling_->states.find(state);
    if (found == sampling_->states.end() || !sampling_->objects[found->second].reason.empty()) return {};
    return sampleOnly("grh_sample_.write(" + number(found->second) + ");\n");
}

std::string Lowering::sampleSource(ValueId result) const {
    if (!sampling_) return {};
    const auto found = sampling_->sources.find(result);
    if (found == sampling_->sources.end()) return {};
    const auto& object = sampling_->objects[found->second];
    if (!object.reason.empty()) return {};
    return sampleObserve(found->second, storage(result), object.leafBits, SampleKind::Source);
}

std::string Lowering::sampleEffect(OperationId operation) const {
    if (!sampling_) return {};
    const auto found = sampling_->effects.find(operation);
    if (found == sampling_->effects.end()) return {};
    return sampleOnly("grh_sample_.source(" + number(found->second) + ");\n");
}

std::string Lowering::writeNotification(OperationId op, const StateShape& state, bool nba) const {
    const auto changedWriter = nba ? partition::noNode : node_;
    const bool repeated = coalescesPublication(statePublications_, state.index) && !activity_.leafReaders.contains(op);
    std::size_t repeatedAttempts = 0;
    if (repeated && activity_.eventTwoLayer && activity_.dynamicCounts)
        for (const auto& word : activity_.stateMasks(state.index))
            repeatedAttempts += std::popcount(activity_.stateMask(word, changedWriter).mask);
    return std::string(activity_.dynamicCounts && changedWriter != partition::noNode
        ? "grh_count_changed = true;\n" : "") +
        (activity_.preciseRoundContinuation ? "" : "changed = true;\n") +
        (activity_.perfCounters ? activity_.countPerf("touchedWriteCount") + "\n" : "") +
        (repeated ? deferPublication("grh_state_changed_" + number(state.index), {}, repeatedAttempts)
                  : activity_.stateChanged(state.index, changedWriter,
                        activity_.eventTwoLayer ? aggregatedWords_ : std::span<const ActivityPlan::WordMask>{}, frame_, op));
}

namespace {

partition::CommitKind resolveCommitKind(const ActivityPlan& activity, const StateShape& state,
                                        bool nba, bool isSparseNba) {
    if (const auto* entry = activity.transfer(state.index)) {
        if (nba || isSparseNba) {
            throw std::logic_error(
                "Exported state #" + number(state.index) +
                " cannot also be lowered through NBA/sparse-NBA (CommitKind overlap violation)");
        }
        const bool isScalar = state.type.shape.empty();
        if (isScalar && entry->pending.empty()) {
            throw std::logic_error(
                "ExportScalar state #" + number(state.index) + " missing pending buffer");
        }
        if (!isScalar && !entry->pending.empty()) {
            throw std::logic_error(
                "ExportArray state #" + number(state.index) + " unexpectedly assigned scalar pending buffer");
        }
        return isScalar ? partition::CommitKind::ExportScalar
                        : partition::CommitKind::ExportArray;
    }
    return (nba || isSparseNba) ? partition::CommitKind::LocalNba
                                : partition::CommitKind::LocalInPlace;
}

// A scalar register can be driven by a value stored as a flat array.
// Keep the original storage for stateDiffers, packing only the actual store.
std::string scalarWriteValue(const std::string& value, const LogicalType& storage,
                             const LogicalType& destination) {
    if (storage.shape.empty() || !destination.shape.empty()) return value;
    return "grh_runtime::packState<" + privateType(destination) + ", " + number(destination.width) +
           ", " + number(storage.leafWidth()) + ">(" + value + ")";
}

} // namespace

std::string Lowering::lowerSparseStage(OperationId op, std::string_view nextExpr, std::string_view addedVar,
                                       std::uint64_t dirtyBit, bool allowChangeFilter, bool omitFireGuard) const {
    const auto args = graph_.opOperands(op);
    const auto declaration = partition::stateDeclaration(graph_, op);
    const auto& state = states_.at(declaration);
    (void)resolveCommitKind(activity_, state, /*nba=*/false, /*isSparseNba=*/true);
    const bool masked = partition::shape_detail::needsWriteMask(graph_, op, state.type, false);
    const std::size_t dataSlot = partition::shape_detail::dataOperand(graph_, op);
    const auto scalar = [&](ValueId id) {
        return scalarWriteValue(value(id), storageType(graph_, id, elements_), state.type);
    };
    const auto data = scalar(args[dataSlot]);
    const auto leaf = leafType(state.type);
    const auto maskValue = masked ? scalar(args.back()) : std::string{};
    std::string guard;
    if (!omitFireGuard) addPredicate(guard, condition(value(args[0])), false);
    if (!simplify::constantEnable(graph_, args[1])) addPredicate(guard, condition(value(args[1])), false);
    if (masked) addPredicate(guard, condition(maskValue), false);
    const auto replacement = masked
        ? "((" + state.member + " & ~" + maskValue + ") | (" + data + " & " + maskValue + "))"
        : data;
    std::string body = "const auto grh_next = " + clean(replacement, leaf) + ";\n";
    const std::string stageAssign = std::string(nextExpr) + " = grh_next;\n" +
        std::string(addedVar) + " |= UINT64_C(" + std::to_string(dirtyBit) + ");\n";
    if (allowChangeFilter)
        body += guarded("grh_next != " + state.member, stageAssign);
    else
        body += stageAssign;
    return scoped(guard, body);
}

std::string Lowering::lowerSparseCommit(OperationId op, std::string_view nextExpr, bool changeFiltered) const {
    const auto declaration = partition::stateDeclaration(graph_, op);
    const auto& state = states_.at(declaration);
    (void)resolveCommitKind(activity_, state, /*nba=*/false, /*isSparseNba=*/true);
    const auto notify = writeNotification(op, state, /*nba=*/true);
    if (changeFiltered) {
        return "{\n" + state.member + " = " + std::string(nextExpr) + ";\n" + notify + "}\n";
    }
    return "{\nconst auto next = " + std::string(nextExpr) + ";\n" +
           guarded("next != " + state.member, state.member + " = next;\n" + notify) + "}\n";
}

Statement Lowering::commitWrite(OperationId op, const std::string& candidate) const {
    const auto& state = states_.at(partition::stateDeclaration(graph_, op));
    const auto commitKind = resolveCommitKind(activity_, state, /*nba=*/false, /*isSparseNba=*/false);
    if (commitKind == partition::CommitKind::ExportArray) {
        throw std::logic_error(
            "ExportArray state #" + number(state.index) + " cannot use scalar commitWrite");
    }
    const auto diff = activity_.stateFilters.contains(state.index)
        ? "const auto grh_diff = " + candidate + " ^ " + state.member + ";\n" : "";
    const auto flag = publications_ ? publications_->change(op, frame_) : std::string{};
    const bool deferred = coalescesPublication(statePublications_, state.index);
    const bool branchless = !sampling_ && partition::useBranchlessCommitWrite(
        graph_, op, state.type, activity_, state.index, node_, deferred);
    Statement statement{};
    if (commitKind == partition::CommitKind::ExportScalar) {
        const auto* entry = activity_.transfer(state.index);
        statement.code = guarded(candidate + " != " + state.member,
            assignment(entry->pending, candidate) + entry->dirty + " |= " + entry->bit + ";\n");
        if (!entry->single) statement.code += "else " + entry->dirty + " &= ~" + entry->bit + ";\n";
    } else if (!branchless) {
        const auto notify = flag.empty() ? writeNotification(op, state, false) : flag + " |= 1U;\n";
        statement.code = notify.empty() ? assignment(state.member, candidate) :
            guarded(candidate + " != " + state.member, diff + assignment(state.member, candidate) + notify);
    } else if (!flag.empty()) {
        statement.code = flag + " |= static_cast<std::uint8_t>(" + candidate + " != " + state.member +
                         ");\n" + assignment(state.member, candidate);
    } else {
        const auto notify = activity_.stateChanged(state.index, node_, aggregatedWords_, frame_, op, "change_mask",
                                                   activity_.byteDispatch() ? "change_bit" : "");
        statement.code = notify.empty() ? assignment(state.member, candidate) :
            scoped({}, "const auto next = " + candidate + ";\n" + diff +
                   changeCode(activity_.byteDispatch(), state.member, notify) +
                   assignment(state.member, "next") + notify);
    }
    statement.commitWrite = op;
    statement.provenanceOperations.push_back(op);
    return statement;
}

bool Lowering::canSelectWrite(OperationId op, bool candidate) const {
    const auto& state = states_.at(partition::stateDeclaration(graph_, op));
    if (candidate) {
        // planMergedWrites already proved scalar storage and an unobserved local candidate.
        const auto args = graph_.opOperands(op);
        return state.type.shape.empty() && (partition::shape_detail::dataOperand(graph_, op) + 1 == args.size() ||
                                             graph_.valueLogicalType(args.back()).shape.empty());
    }
    return partition::useBranchlessWriteGuard(graph_, op, state.type, activity_, state.index, node_,
                                               coalescesPublication(statePublications_, state.index));
}

std::string Lowering::write(OperationId op, bool nba, std::span<const std::string> operands,
                            std::string_view preparation, bool sharedEnable, bool direct,
                            const std::string& candidate, bool branchlessGuard, CellStep* step,
                            std::string_view sampledEnable, bool replay) const {
    const auto kind = graph_.opKind(op);
    const auto args = graph_.opOperands(op);
    const auto declaration = partition::stateDeclaration(graph_, op);
    const auto& state = states_.at(declaration);
    const auto commitKind = replay ? partition::CommitKind::LocalInPlace
                                   : resolveCommitKind(activity_, state, nba, /*isSparseNba=*/false);
    const bool isExportedPhase1 = !replay && candidate.empty() &&
        (commitKind == partition::CommitKind::ExportScalar ||
         commitKind == partition::CommitKind::ExportArray);
    const bool latch = kind == sim::op::latchWritePort;
    const bool indexed = kind == sim::op::registerWriteArrayPort || kind == sim::op::registerWriteArrayMaskPort;
    const bool inPlace = activity_.eventTwoLayer && !nba;
    const bool masked = partition::shape_detail::needsWriteMask(graph_, op, state.type, inPlace);
    const bool fill = kind == sim::op::registerFillPort;
    const std::size_t dataSlot = partition::shape_detail::dataOperand(graph_, op);
    const auto operand = [&](std::size_t slot) {
        return operands.empty() ? value(args[slot]) : operands[slot];
    };
    const auto rawData = operand(dataSlot);
    const auto leaf = leafType(state.type);
    const auto rawMask = masked ? operand(args.size() - 1) : std::string{};
    const bool deferred = coalescesPublication(statePublications_, state.index);
    branchlessGuard = branchlessGuard && inPlace && !sampling_ && !sharedEnable && operands.empty() &&
        !isExportedPhase1 && canSelectWrite(op, !candidate.empty());
    std::string guard;
    const auto appendGuard = [&](std::string predicate) {
        addPredicate(guard, predicate, branchlessGuard);
    };
    if (nba && !latch) {
        if (activity_.eventTwoLayer) appendGuard("has_event");
        appendGuard(condition(operand(0)));
    }
    const auto enable = latch ? 0 : 1;
    if (!sampledEnable.empty()) appendGuard(std::string(sampledEnable));
    else if (!sharedEnable && !(inPlace && simplify::constantEnable(graph_, args[enable])))
        appendGuard(condition(operand(enable)));
    if (masked)
        appendGuard(graph_.valueLogicalType(args.back()).shape.empty() ? condition(rawMask)
                         : "grh_runtime::any(" + rawMask + ")");
    const auto dataStorage = storageType(graph_, args[dataSlot], elements_);
    const auto maskStorage = masked ? storageType(graph_, args.back(), elements_) : LogicalType{};
    const auto data = scalarWriteValue(rawData, dataStorage, state.type);
    const auto maskValue = scalarWriteValue(rawMask, maskStorage, state.type);
    const auto preparationWithSample = std::string(preparation) + sampleWrite(declaration);
    if (isExportedPhase1) {
        const auto* entry = activity_.transfer(state.index);
        const auto mark = entry->dirty + " |= " + entry->bit + ";\n";
        auto code = preparationWithSample;
        if (commitKind == partition::CommitKind::ExportScalar) {
            const auto current = entry->single ? state.member :
                "((" + entry->dirty + " & " + entry->bit + ") ? " + entry->pending + " : " + state.member + ")";
            const auto maskExpr = leaf.width > 64 ? cast(uintType(leaf.width), maskValue) : "(" + maskValue + ")";
            const auto dataExpr = leaf.width > 64 ? cast(uintType(leaf.width), data) : "(" + data + ")";
            const auto replacement = masked
                ? "((" + current + " & ~" + maskExpr + ") | (" + dataExpr + " & " + maskExpr + "))"
                : data;
            code += "const auto next = " + clean(replacement, leaf) + ";\n";
            code += guarded("next != " + state.member, assignment(entry->pending, "next") + mark);
            if (!entry->single) code += "else " + entry->dirty + " &= ~" + entry->bit + ";\n";
        } else {
            const auto logIt = activity_.transfers->logs.find(op);
            if (logIt == activity_.transfers->logs.end()) {
                throw std::logic_error(
                    "ExportArray write port missing transfer log for state #" + number(state.index));
            }
            const auto& names = logIt->second;
            for (std::size_t k = enable + 1; k < args.size(); ++k)
                code += assignment(names[k], operand(k));
            code += names[enable] + " = true;\n" + mark;
        }
        return scoped(guard, code);
    }
    const auto difference = [&](const std::string& destination, const std::string& dataOffset,
                                const std::string& maskOffset) {
        auto call = "grh_runtime::stateDiffers<" + number(leaf.width) + ", " + number(dataStorage.leafWidth());
        if (masked) call += ", " + number(maskStorage.leafWidth());
        call += ">(" + destination + ", " + rawData + ", " + dataOffset;
        if (masked) call += ", " + rawMask + ", " + maskOffset;
        return call + ")";
    };
    const bool branchless = candidate.empty() && !replay && (branchlessGuard || (!nba &&
        partition::useBranchlessStateWrite(graph_, op, state.type, activity_, state.index, node_, deferred)));
    const auto flag = branchless && publications_ ? publications_->change(op, frame_) : std::string{};
    const auto notify = replay ? std::string("grh_changed = true;\n") : !flag.empty() ? std::string{} : branchless
        ? activity_.stateChanged(state.index, node_, aggregatedWords_, frame_, op, "change_mask",
                                 activity_.byteDispatch() ? "change_bit" : "")
        : candidate.empty() ? writeNotification(op, state, nba) : std::string{};
    const auto storeLeaf = [&](const std::string& destination, const std::string& replacement) {
        if (!flag.empty())
            return "const auto next = " + replacement + ";\n" +
                flag + " |= static_cast<std::uint8_t>(next != " + destination + ");\n" +
                assignment(destination, "next");
        if (notify.empty()) return assignment(destination, replacement);
        return "const auto next = " + replacement + ";\n" +
               (activity_.stateFilters.contains(state.index) ? "const auto grh_diff = next ^ " + destination + ";\n" : "") +
               changeCode(activity_.byteDispatch(), destination, notify) +
               assignment(destination, "next") + notify;
    };
    const auto selectLeaf = [&](const std::string& destination, const std::string& replacement,
                                const std::string& cell = "", const std::string& index = "") {
        const auto leafUint = uintType(leaf.width);
        const auto prefix = preparationWithSample + index + "const bool grh_en = " + guard + ";\n";
        const auto value = "const auto grh_val = " + cast(leafUint, replacement) + ";\n";
        const auto select = [&](const std::string& old) {
            return cast(leafUint, "__builtin_unpredictable(grh_en) ? grh_val : " + old);
        };
        if (!candidate.empty())
            return "{\n" + prefix + value + assignment(candidate, select(candidate)) + "}\n";
        if (step && !cell.empty()) {
            step->cell = cell;
            step->update = "{\n" + prefix + value + assignment("grh_cur", select("grh_cur")) + "}\n";
            step->store = storeLeaf("cell", "grh_cur");
            return std::string{};
        }
        return "{\n" + prefix + cell + value + storeLeaf(destination, select(destination)) + "}\n";
    };
    if (state.type.shape.empty()) {
        const auto& current = candidate.empty() ? state.member : candidate;
        const auto scalarNotify = activity_.perfCounters ?
            activity_.countPerf("touchedScalarStateCount") + "\n" + notify : notify;
        const auto replacement = masked
            ? "((" + current + " & ~" + maskValue + ") | (" + data + " & " + maskValue + "))"
            : data;
        if (candidate.empty() && scalarNotify.empty() && flag.empty() && !branchlessGuard &&
            leaf.kind == ValueType::Logic && leaf.width <= 64)
            return scoped(guard, preparationWithSample + assignment(current, clean(replacement, leaf)));
        if (branchlessGuard && !guard.empty()) return selectLeaf(current, clean(replacement, leaf));
        if (!candidate.empty())
            return scoped(guard, preparationWithSample + assignment(candidate, clean(replacement, leaf)));
        if (branchless)
            return scoped(guard, preparationWithSample + storeLeaf(state.member, clean(replacement, leaf)));
        const bool filter = activity_.stateFilters.contains(state.index) && !nba && !replay;
        if (useBitRangeWrite(leaf, false) && !filter) {
            const auto next = masked ? clean(replacement, leaf) : data;
            return scoped(guard, preparationWithSample +
                guarded(difference(state.member, "0", "0"), state.member + " = " + next + ";\n" + scalarNotify));
        }
        return scoped(guard, preparationWithSample + "const auto next = " + clean(replacement, leaf) + ";\n" +
            guarded("next != " + state.member, (filter ? "const auto grh_diff = next ^ " + state.member + ";\n" : "") +
                    state.member + " = next;\n" + scalarNotify));
    }

    std::vector<std::string> indices;
    if (indexed)
        for (std::size_t slot = 2; slot < dataSlot; ++slot)
            indices.push_back(operand(slot));
    auto cells = state.type.width / leaf.width;
    for (std::size_t axis = 0; axis < indices.size(); ++axis)
        cells /= state.type.shape[axis];
    const auto access = [&] {
        // A table write substitutes operands for many rows from one representative op.
        if (activity_.eventTwoLayer && (operands.empty() || replay) && indexed)
            return writeAddress(graph_, state.type.shape, args.subspan(2, indices.size()), indices, branchlessGuard,
                                !replay);
        if (branchlessGuard && indices.empty()) return Address{"", "0"};
        auto result = address(state.type.shape, indices);
        if (cells > 1) result.offset += " * " + number(cells);
        return result;
    }();
    if (!access.valid.empty() && (!sharedEnable || !indices.empty())) {
        if (!guard.empty()) guard += branchlessGuard ? " & " : " && ";
        guard += access.valid;
    }
    const bool select = branchlessGuard && !guard.empty();
    if (direct && !select) {
        const auto next = masked ? clean("((cell & ~(" + maskValue + ")) | (" + data + " & " +
                                          maskValue + "))", leaf) : data;
        if (branchless)
            return scoped(guard, preparationWithSample +
                "auto& cell = " + state.member + "[" + access.offset + "];\n" + storeLeaf("cell", next));
        return scoped(guard, preparationWithSample +
            "auto& cell = " + state.member + "[" + access.offset + "];\n" +
            "const auto& next = " + next + ";\n" + guarded("next != cell", "cell = next;\n" + notify));
    }
    if (cells > 1 && !masked && leaf.kind == ValueType::Logic && leaf.width <= 64 &&
        dataStorage.kind == ValueType::Logic && !dataStorage.shape.empty() &&
        dataStorage.leafWidth() == leaf.width && dataStorage.width == cells * leaf.width) {
        const auto pointers = preparationWithSample +
            "auto* destination = " + state.member + ".data() + (" + access.offset + ");\n" +
            "const auto* source = " + data + ".data();\n";
        const auto total = cells * (leaf.width <= 8 ? 1 : leaf.width <= 16 ? 2 : leaf.width <= 32 ? 4 : 8);
        if (inPlace && !replay && !sampling_ && candidate.empty() && partition::shape_detail::branchlessRowBytes(
                graph_, op, state.type, dataStorage, activity_, state.index, node_, aggregatedWords_)) {
            const auto updates = deferred && !activity_.leafReaders.contains(op)
                ? deferPublication("grh_state_changed_" + number(state.index), "(change_mask != 0)", 0)
                : activity_.stateChanged(state.index, node_, aggregatedWords_, frame_, op, "change_mask");
            const auto args = "(destination, source, " + number(total) + ")";
            const auto compare = updates.empty() ? std::string{} :
                "const auto change_mask = -static_cast<std::uint64_t>(std::memcmp" + args + " != 0);\n";
            return scoped(guard, pointers + compare + "std::memmove" + args + ";\n" + updates);
        }
        if (total <= 16)
            return scoped(guard, pointers +
                guarded("grh_runtime::updateBytes<" + number(total) + ">(destination, source)", notify));
        const auto bytes = number(cells) + " * sizeof(" + uintType(leaf.width) + ")";
        return scoped(guard, pointers +
            guarded("std::memcmp(destination, source, " + bytes + ") != 0",
                    "std::memmove(destination, source, " + bytes + ");\n" + notify));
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
    auto replacement = clean(source, leaf);
    if (masked) {
        auto bits = maskValue;
        if (!maskStorage.shape.empty()) bits += "[i]";
        else if (maskOffset != "0") bits = "(" + maskValue + " >> (" + maskOffset + "))";
        const auto& old = step && select ? std::string("grh_cur") : destination;
        replacement = clean("((" + old + " & ~(" + bits + ")) | (" + source + " & " + bits + "))", leaf);
    }
    if (select) {
        const auto cell = "auto& cell = " + state.member + "[" + safeOffset(access, "grh_en") + "];\n";
        const bool index = !dataStorage.shape.empty() || (masked && !maskStorage.shape.empty());
        return selectLeaf("cell", replacement, cell, index ? "constexpr std::size_t i = 0;\n" : "");
    }
    const auto withChangeCheck = [&](const std::string& onChange) {
        if (branchless) return storeLeaf(destination, replacement);
        if (useBitRangeWrite(leaf, true)) {
            if (!masked && dataStorage.leafWidth() == leaf.width) replacement = source;
            return guarded(difference(destination, dataOffset, maskOffset),
                           destination + " = " + replacement + ";\n" + onChange);
        }
        return "const auto next = " + replacement + ";\n" +
            guarded("next != " + destination, destination + " = next;\n" + onChange);
    };
    if (cells == 1) {
        if (!dataStorage.shape.empty() || (masked && !maskStorage.shape.empty()))
            return scoped(guard, preparationWithSample + "constexpr std::size_t i = 0;\n" +
                "auto& cell = " + state.member + "[" + access.offset + "];\n" + withChangeCheck(notify));
        return scoped(guard, preparationWithSample +
            "auto& cell = " + state.member + "[" + access.offset + "];\n" + withChangeCheck(notify));
    }
    return scoped(guard, preparationWithSample + "bool write_changed = false;\n" +
        "const std::size_t base = " + access.offset + ";\n"
        "for (std::size_t i = 0; i < " + number(cells) + "; ++i) {\n" +
        "auto& cell = " + state.member + "[base + i];\n" +
        withChangeCheck("write_changed = true;\n") + "}\n" +
        guarded("write_changed", notify));
}

Statement Lowering::groupWrite(OperationId op, bool direct) const {
    return {op, write(op, false, {}, {}, true, direct)};
}

Statement Lowering::guardedWrite(OperationId op, std::string_view preparation, bool direct,
                                 bool branchlessGuard, CellStep* step) const {
    return {op, write(op, false, {}, preparation, false, direct, {}, branchlessGuard, step)};
}

std::string arrayWriteOperand(std::string_view pool, std::size_t column) {
    return std::string(pool) + "[row[" + number(column) + "]]";
}

Statement arrayWriteBatch(std::span<const OperationId> batch, std::string body) {
    // Captures reference existing storage, including automatic variables.
    return {batch.front(), "([&]() __attribute__((noinline)) GRHSIM_LAMBDA_TEXT {\n" + body + "})();\n",
            {batch.begin() + 1, batch.end()}};
}

std::string arrayWriteLoop(std::span<const ArrayWriteRow> rows,
                           std::span<const std::size_t> columns, std::string_view body) {
    std::string code;
    if (columns.empty()) {
        code = "for (std::size_t repeat = 0; repeat < " + number(rows.size()) + "; ++repeat) {\n";
    } else {
        code = "static constexpr std::size_t write_rows[][" + number(columns.size()) + "] = {\n";
        for (const auto& row : rows) {
            code += "{";
            for (const auto col : columns) code += number(row.indices[col]) + ",";
            code += "},\n";
        }
        code += "};\nfor (const auto& row : write_rows) {\n";
    }
    code += body;
    code += "}\n";
    return code;
}

// The value-name map is populated by Storage::add. Recover the pool and cell
// of one of these references so a sequence can share its typed access code.
std::string decoderLookup(const partition::DecodeFamily& family, const DecodeShape& layout) {
    const auto& rows = family.rows;
    const auto first = layout.first;
    const auto span = layout.span;
    // Zero is reserved for values that select no result. Dense families do
    // not need a table for the translation from the input to an ordinal.
    const auto offset = "const auto offset = input - " + hexWord(first) + ";\n";
    if (layout.lookup == DecodeShape::Lookup::Offset)
        return offset + "const auto selected = offset <= " + hexWord(span) + " ? offset + 1 : 0;\n";
    if (layout.lookup == DecodeShape::Lookup::SlotTable || layout.lookup == DecodeShape::Lookup::HashedSlots) {
        auto code = "static constexpr " + uintType(std::bit_width(rows.size())) + " slots[] = {\n";
        for (std::size_t offset = 0; offset < layout.slots.size(); ++offset) {
            code += number(layout.slots[offset]) + ", ";
            if (offset % 16 == 15) code += '\n';
        }
        code += "\n};\n";
        if (layout.lookup == DecodeShape::Lookup::SlotTable)
            return offset + code + "const auto selected = offset <= " + hexWord(span) + " ? slots[offset] : 0U;\n";
        // Slot zero is the miss sentinel even when zero itself is a key.
        code += "static constexpr std::uint64_t constants[] = {0,\n";
        for (const auto& row : rows) code += hexWord(row.constant) + ",\n";
        const auto shift = 64 - std::countr_zero(layout.slots.size());
        return code + "};\nconst auto candidate = slots[(input * " + hexWord(layout.multiplier) +
               ") >> " + number(shift) + "];\nconst auto selected = constants[candidate] == input ? candidate : 0U;\n";
    }

    // A compressed binary trie tests a strictly descending bit on each
    // branch. Sparse lookup is bounded by the width of the input.
    const auto leafBase = rows.size() - 1;
    std::string code = "struct Branch { std::uint64_t bit; std::size_t zero, one; };\n"
                       "static constexpr Branch branches[] = {\n";
    for (const auto& branch : layout.branches)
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

// A constant degree removes the per-row index. Different masks with the
// same degree still need distinct entries.
static std::size_t decoderStride(const DecodeShape& layout) {
    if (layout.rows.empty() || layout.words.empty() || layout.words.size() % layout.rows.size()) return 0;
    const auto stride = layout.words.size() / layout.rows.size();
    for (std::size_t i = 0; i < layout.rows.size(); ++i)
        if (layout.rows[i].wordEnd != (i + 1) * stride) return 0;
    return stride;
}

Statement lowerDecoder(const partition::DecodeFamily& family, std::size_t familyId,
                       std::span<const OperationId> members, const DecodeShape& layout,
                       const ActivityPlan& activity, std::size_t activitySlot,
                       const Graph& graph, const OutputPublications& publications,
                       std::string_view dictLookup) {
    const auto backward = std::ranges::any_of(layout.words, [](const auto& word) { return word.backward != 0; });
    const auto resample = std::ranges::any_of(layout.rows, &DecodeShape::Row::eventResample);
    std::string outputCases;
    if (!publications.empty() || activity.incrementalOutput()) {
        for (std::size_t row = 0; row < family.rows.size(); ++row) {
            const auto id = family.rows[row].result;
            const auto port = publications.find(id);
            std::string update;
            if (port != publications.end())
                update = publishOutputs(port->second, "value", graph.valueLogicalType(id));
            if (!activity.outputDefinitions.contains(id))
                update += activity.dirtyOutputValue(id);
            if (!update.empty())
                outputCases += "case " + number(row) + ":\n" + update + "break;\n";
        }
    }
    const auto stride = decoderStride(layout);
    const std::span<const ActivityPlan::WordMask> words = layout.words;
    // A changed selection publishes at least once. With no intervening
    // observers, identical forward ORs can follow both ordered stores.
    const bool once = stride && activity.gsimByteDispatch && !activity.dynamicCounts &&
        !backward && !resample && outputCases.empty() &&
        std::ranges::equal(words.first(words.size() - stride), words.subspan(stride));
    std::string code = "{\nconst auto input = static_cast<std::uint64_t>(" + layout.input + ");\n";
    code += dictLookup.empty() ? decoderLookup(family, layout) : std::string(dictLookup);
    if (!layout.words.empty()) {
        if (!stride) {
            code += "static constexpr std::size_t wordOffsets[] = {0,\n";
            for (const auto& row : layout.rows) code += number(row.wordEnd) + ",\n";
            code += "};\n";
        }
        code += "struct ActivityWord { std::size_t index; std::uint64_t mask;";
        if (backward) code += " std::uint64_t backward;";
        code += " };\nstatic constexpr ActivityWord readers[] = {\n";
        for (const auto& word : once ? words.first(stride) : words) {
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
    code += "auto& previous = grh_decode_selected_[" + number(familyId) + "];\n"
        "if (previous != selected) {\n"
        "const auto publish = [&](std::size_t row, std::uint8_t value) {\n" +
        layout.resultPool + "[" + number(layout.resultBase) + " + row] = value;\n";
    if (!outputCases.empty()) code += "switch (row) {\n" + outputCases + "}\n";
    std::string afterStores;
    if (!layout.words.empty()) {
        auto& notify = once ? afterStores : code;
        if (once) {
            notify += "for (const auto& word : readers) {\n";
        } else if (stride == 1) {
            notify += "const auto& word = readers[row];\n";
        } else if (stride) {
            const auto count = number(stride) + "U";
            notify += "for (auto i = row * " + count + "; i < (row + 1) * " + count +
                      "; ++i) {\nconst auto& word = readers[i];\n";
        } else {
            notify += "for (auto i = wordOffsets[row]; i < wordOffsets[row + 1]; ++i) {\n"
                      "const auto& word = readers[i];\n";
        }
        const auto publishExternal = activity.gsimByteDispatch
            ? activity.markDecoderActive(layout.words, activitySlot)
            : backward ? std::string(activity.eventTwoLayer ? "again" : "changed") +
                                                " |= activateBackward(word.index, word.mask, word.backward);\n"
                                              : activity.markActive("word.index", "word.mask") + "\n";
        const auto publisherWord = activitySlot / activityWordBits;
        const auto local = [publisherWord](const auto& word) { return word.word == publisherWord; };
        if (activity.eventTwoLayer && activity.activityWordRegisters && std::ranges::any_of(layout.words, local)) {
            // The dispatcher writes activeWord back after this box returns.
            // Same-word notifications must be made in that live word.
            const std::string publishLocal = backward
                ? "again |= activateBackwardInWord(activeWord, word.mask, word.backward);\n"
                : "activeWord |= word.mask;\n";
            if (std::ranges::all_of(layout.words, local)) notify += publishLocal;
            else notify += "if (word.index == " + number(publisherWord) + ") {\n" + publishLocal +
                           "} else {\n" + publishExternal + "}\n";
        } else {
            notify += publishExternal;
        }
        if (once || stride != 1) notify += "}\n";
    }
    if (resample) code += activity.eventTwoLayer ? activity.requestFlag("need_event_", "resample[row]") : "changed |= resample[row];\n";
    if (resample && activity.eventBlockCount)
        code += guarded("resample[row]", activity.dirtyAllEvents());
    code += "};\nif (previous != 0) publish(previous - 1, 0);\n"
            "if (selected != 0) publish(selected - 1, 1);\n" + afterStores + "previous = selected;\n";
    if (activity.dynamicCounts) code += "grh_count_changed = true;\n";
    code += "}\n}\n";
    Statement statement{members.front(), std::move(code), {members.begin() + 1, members.end()}};
    statement.decodeFamily = familyId;
    return statement;
}

std::string sampleEpoch(OperationId op) {
    return "grh_sample_" + number(op.index);
}

std::string initialSite(OperationId op) {
    return "grh_initial_" + number(op.index);
}

std::string edgeHistory(OperationId op) {
    return "grh_edge_history_" + number(op.index);
}

std::string fixedName(OperationId op, Phase phase) {
    const auto prefix = phase == Phase::Compute ? "c" : phase == Phase::Event ? "e" : "o";
    return std::string("grh_fixed_") + prefix + "_" + number(op.index);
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
    } else if (name == "sformatf" || name == "psprintf") {
        std::string arguments;
        for (auto arg : args) {
            if (!arguments.empty()) arguments += ", ";
            arguments += argument(arg);
        }
        const auto hierScope = readAttribute<std::string>(graph_, op, sim::kHierScope);
        const std::string subscope =
            hierScope && !hierScope->empty() ? ", " + stringView(*hierScope) : std::string{};
        body = "{\nstd::string formatted;\nruntime_.sformat(&formatted, {" + arguments + "}" + subscope + ");\n" +
               publish(result, "std::move(formatted)") + "}\n";
    } else if (name == "isunknown") body = publish(result, "0");
    else if (name == "bits") body = publish(result, number(graph_.valueWidth(args[0])));
    else if (name == "signed" || name == "unsigned") body = publish(result, a(0));
    else if (name == "time") body = publish(result, "runtime_.evaluationCount()");
    else if (name == "realtime") body = publish(result, "static_cast<double>(runtime_.evaluationCount())");
    else if (name == "urandom" || name == "random") body = publish(result, "runtime_.random()");
    else if (name == "fopen") body = publish(result, "runtime_.open(" + a(0) +
        (args.size() > 1 ? ", " + a(1) : "") + ")");
    else throw std::invalid_argument("Unsupported stage-three system function $" + name);
    body += sampleSource(result);
    if (effect != "sample") return body;
    const auto epoch = sampleEpoch(op);
    return guarded(epoch + " != runtime_.evaluationCount()",
        epoch + " = runtime_.evaluationCount();\n" + body);
}

std::string Lowering::taskArgumentTable(std::span<const ValueId> args,
                                        const std::optional<std::string>& format,
                                        std::string_view name, bool monitor, const std::string& rank,
                                        std::string_view subscope) const {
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
        addRow("&task_format", "0", 0, false, "grh_runtime::loadStringArgument<std::string_view>");
    }
    for (const auto id : args) {
        if (const auto* literal = stringLiteral(id)) {
            const auto name = "str_const_" + number(id.index);
            if (!baseIndices.contains("&" + name))
                code += "static constexpr auto " + name + " = " + *literal + ";\n";
            addRow("&" + name, "0", 0, false, "grh_runtime::loadStringArgument<std::string_view>");
            continue;
        }
        // Table rows take addresses, including for known Logic constants.
        const auto source = storage(localPlan_ ? localPlan_->canonical(id) : id);
        const auto type = graph_.valueLogicalType(id);
        std::string base = "&" + source;
        std::string_view index = "0";
        // Storage::add names cells of a typed std::array by constant index.
        if (source.starts_with("grh_storage_")) {
            const auto bracket = source.find('[');
            if (bracket == std::string::npos || !source.ends_with(']'))
                throw std::logic_error("Malformed stage-three storage name");
            base = source.substr(0, bracket) + ".data()";
            index = std::string_view(source).substr(bracket + 1, source.size() - bracket - 2);
        }
        if (type.kind == ValueType::Logic) {
            addRow(std::move(base), index, type.width, type.isSigned,
                   "grh_runtime::loadBitArgument<" + privateType(type) + ">");
        } else if (type.kind == ValueType::String) {
            addRow(std::move(base), index, 0, false, "grh_runtime::loadStringArgument<std::string>");
        } else {
            addRow(std::move(base), index, 0, false, "grh_runtime::loadRealArgument");
        }
    }
    code += "static constexpr grh_runtime::ArgumentSource task_sources[] = {\n" + rows + "};\n";
    code += "const void* const task_bases[] = {";
    for (std::size_t i = 0; i < bases.size(); ++i) {
        if (i) code += ", ";
        code += bases[i];
    }
    code += "};\n";
    const auto count = number(args.size() + format.has_value());
    code += "grh_runtime::Argument task_values[" + count + "];\n"
        "grh_runtime::collectArguments(task_values, task_bases, task_sources, " + count + ");\n"
        "runtime_." + std::string(monitor ? "showMonitorArguments" : "taskArguments") +
        (rank.empty() ? "(" : "Ordered(" + rank + ", ") + quoteCpp(name) + ", task_values" +
        (subscope.empty() ? std::string{} : ", " + stringView(subscope)) + ");\n}\n";
    return code;
}

std::string Lowering::callGuard(OperationId op) const {
    const auto args = graph_.opOperands(op);
    auto guard = condition(value(args[1]));
    if (eventValues_ && readAttribute<bool>(graph_, op, "eventDriven").value_or(false))
        guard = condition(eventValues_->at(args.front())) + " && " + guard;
    return guard;
}

std::string Lowering::reactivate(OperationId op) const {
    if (sticky_) return {}; // The caller rearms under the entire wake cut.
    if (activity_.eventTwoLayer ? !partition::isEdgeDrivenCall(graph_, op) : !eventGated_) return {};
    if (!activity_.activityWordRegisters &&
        (activity_.eventTwoLayer || !activity_.preciseRoundContinuation || activity_.observableEventPulses))
        return "setActive(" + number(node_) + ");\n";
    const auto slot = node_;
    const auto self = std::uint64_t{1} << (slot % activityWordBits);
    const auto backward = !activity_.eventTwoLayer && activity_.preciseRoundContinuation &&
        !activity_.observableEventPulses ? self : 0;
    const auto word = slot / activityWordBits;
    return activity_.markComputeActive({word, self, backward}, number(self) + "ULL", slot) + "\n";
}

static std::string coldTask(const std::string& body) {
    // C++20 needs the attribute on the call operator. Never attach custom
    // GRHSIM_LAMBDA_* sections here: explicit section attributes override
    // [[gnu::cold]] (.text.unlikely) and pollute the cluster's hot L1I/L2.
    return "#if __cplusplus > 202002L\n"
           "([&] [[gnu::noinline, gnu::cold]] () {\n"
           "#else\n"
           "([&]() __attribute__((noinline, cold)) {\n"
           "#endif\n" + body + "})();\n";
}

std::string Lowering::immediateTasks(std::span<const OperationId> tasks) const {
    const auto first = tasks.front();
    std::string enabled, body;
    for (const auto task : tasks) {
        const auto test = condition(value(graph_.opOperands(task)[1]));
        if (!enabled.empty()) enabled += " | ";
        enabled += test;
        const auto call = systemTask(task, *this, true);
        body += tasks.size() == 1 ? call : guarded(test, call);
    }
    auto guard = cast("bool", enabled);
    if (eventValues_ && partition::isEdgeDrivenCall(graph_, first)) {
        const auto fire = condition(eventValues_->at(graph_.opOperands(first).front()));
        guard = cast("bool", fire) + " & " + guard;
    }
    return guarded("__builtin_expect(" + guard + ", 0)", coldTask(body) + reactivate(first));
}

std::string Lowering::systemTask(OperationId op, const Lowering& output, bool callOnly) const {
    const auto args = graph_.opOperands(op);
    auto name = readAttribute<std::string>(graph_, op, "name").value();
    if (name.starts_with('$')) name.erase(0, 1);
    const auto process = readAttribute<std::string>(graph_, op, "procKind").value();
    constexpr std::string_view supported[] = {
        "display", "write", "strobe", "monitor", "fdisplay", "fwrite", "fstrobe", "fmonitor",
        "info", "warning", "error", "fatal", "finish", "stop", "fclose", "monitoroff", "monitoron", "grhsim_check_known"
    };
    if (process == "final" || (std::ranges::find(supported, name) == std::end(supported) &&
                               name != "fflush"))
        throw std::invalid_argument("Unsupported stage-three system task $" + name);
    // Keep FIRRTL literal formats on the same fast path as ordinary writes.
    if (name == "write" && readAttribute<std::string>(graph_, op, "firrtl.effectKind") == "printf")
        name = "firrtl_printf";
    const bool monitor = name == "monitor" || name == "fmonitor";
    const bool strobe = name == "strobe" || name == "fstrobe";
    const auto& scope = (monitor || strobe) ? output : *this;
    const auto format = readAttribute<std::string>(graph_, op, sim::kLiteralFormat);
    const auto hierScope = readAttribute<std::string>(graph_, op, sim::kHierScope);
    const std::string_view subscopeView = hierScope ? std::string_view(*hierScope) : std::string_view{};
    const std::string subscopeArg = subscopeView.empty() ? std::string{} : ", " + stringView(subscopeView);
    const auto taskArgs = args.subspan(2);
    const auto rank = activity_.parallel && phase_ == Phase::Compute && !strobe && !monitor ?
        number(activity_.effectRank.at(op)) : std::string{};
    std::string call;
    if (activity_.demand && activity_.demand->tasks.contains(op)) {
        const auto& program = activity_.demand->tasks.at(op);
        auto table = [&]() -> std::string {
            if (program.arguments.size() < 8) return {};
            std::string fmt;
            auto outputIds = std::span(program.arguments);
            if (format) fmt = stringView(*format);
            else {
                const auto& first = program.terms.front();
                if (first.type.kind != ValueType::String || outputIds.front() != 0) return {};
                fmt = scope.value(args[first.inputs.at(0)]);
                outputIds = outputIds.subspan(1);
                if (std::ranges::find(outputIds, 0) != outputIds.end()) return {};
            }
            std::string state, storage, rows, outputs, locals;
            size_t n = 0;
            for (const auto& t : program.terms) {
                if (!format && n == 0) {
                    rows += "{grh_runtime::TaskWord::Local,1,0,0,0},\n";
                    locals += "words[0] = 0;\n";
                    ++n;
                    continue;
                }
                if (t.type.kind != ValueType::Logic || t.type.width > 64 || t.type.isSigned ||
                    !t.type.shape.empty()) return {};
                std::string opcode;
                auto fields = t.inputs;
                fields.resize(3);
                if (t.state || t.kind == OperationKind{}) {
                    const auto source = t.state ? states_.at(t.state).member : scope.value(args[t.inputs[0]]);
                    auto& base = t.state ? state : storage;
                    auto at = source.find('[');
                    if (t.type.width > 32 && source.starts_with(t.state ? "grh_state_" : "grh_storage_") &&
                        at != source.npos && source.ends_with(']') &&
                        (base.empty() || base == source.substr(0,at))) {
                        base = source.substr(0,at);
                        opcode = t.state ? "State" : "Input";
                        fields[0] = std::stoul(source.substr(at+1));
                    } else {
                        opcode = "Local";
                        locals += "words[" + number(n) + "] = " + source + ";\n";
                    }
                } else if (t.kind == grh::op::add) opcode = "Add";
                else if (t.kind == grh::op::bitAnd) opcode = "And";
                else if (t.kind == grh::op::bitOr) opcode = "Or";
                else if (t.kind == grh::op::assign) opcode = "Copy";
                else if (t.kind == grh::op::mux) opcode = "Select";
                else if (t.kind == grh::op::reduceOr) opcode = "Nonzero";
                else if (t.kind == grh::op::div) opcode = "Divide";
                else return {};
                rows += "{grh_runtime::TaskWord::" + opcode + "," + number(t.type.width);
                for (auto field : fields) rows += "," + number(field);
                rows += "},\n";
                ++n;
            }
            for (auto i : outputIds) outputs += number(i) + ",";
            auto data = [](const std::string& s){return s.empty() ? "nullptr" : s + ".data()";};
            auto count = number(outputIds.size());
            return "{\nstatic constexpr grh_runtime::TaskWord ops[] = {\n" + rows + "};\n"
                "static constexpr std::uint32_t outputs[] = {" + outputs + "};\n"
                "std::uint64_t words[" + number(n) + "];\n" + locals +
                "grh_runtime::Argument values[" + number(outputIds.size()+1) + "];\n"
                "values[0] = grh_runtime::arg(" + fmt + ");\n"
                "grh_runtime::evaluateTaskWords(words, values + 1, " + data(state) + ", " + data(storage) +
                ", ops, " + number(n) + ", outputs, " + count + ");\n"
                "runtime_.taskArguments" + (rank.empty() ? "(" : "Ordered(" + rank + ", ") +
                quoteCpp(name) + ", values" + subscopeArg + ");\n}\n";
        };
        call = table();
        if (call.empty()) {
        std::vector<std::string> terms;
        std::string init = "{\n";
        for (const auto& term : program.terms) {
            const auto& in = term.inputs;
            if (term.kind == OperationKind{}) {
                terms.push_back(scope.value(args[in.at(0)]));
                continue;
            }
            if (term.state) {
                terms.push_back(states_.at(term.state).member);
                continue;
            }
            auto input = [&](size_t i) { return cast("std::uint64_t", terms.at(in.at(i))); };
            std::string expr;
            if (term.kind == grh::op::add) expr = input(0) + " + " + input(1);
            else if (term.kind == grh::op::bitAnd) expr = input(0) + " & " + input(1);
            else if (term.kind == grh::op::bitOr) expr = input(0) + " | " + input(1);
            else if (term.kind == grh::op::assign) expr = input(0);
            else if (term.kind == grh::op::mux) expr = input(0) + " ? " + input(1) + " : " + input(2);
            else if (term.kind == grh::op::reduceOr) expr = condition(input(0));
            else if (term.kind == grh::op::div) expr = "grh_runtime::udivFast(" + input(0) + ", " + input(1) + ")";
            else throw std::logic_error("Invalid demand operation");
            auto label = "arg_" + number(terms.size());
            init += "const auto " + label + " = " + clean("(" + expr + ")",term.type) + ";\n";
            terms.push_back(label);
        }
        std::string arguments;
        if (format) arguments = "grh_runtime::arg(" + stringView(*format) + ")";
        for (auto i : program.arguments) {
            if (!arguments.empty()) arguments += ", ";
            arguments += displayArgument(terms.at(i), program.terms.at(i).type);
        }
        call = init + "runtime_." + (rank.empty() ? "task(" : "taskOrdered(" + rank + ", ") +
               quoteCpp(name) + ", {" + arguments + "}" + subscopeArg + ");\n}\n";
        }
    } else
    if (useTaskArgumentTable(taskArgs.size(), format.has_value())) {
        call = scope.taskArgumentTable(taskArgs, format, name, monitor, rank, subscopeView);
    } else {
        std::string arguments;
        if (format) arguments = "grh_runtime::arg(" + stringView(*format) + ")";
        for (const auto arg : taskArgs) {
            if (!arguments.empty()) arguments += ", ";
            arguments += scope.argument(arg);
        }
        call = "runtime_." + std::string(monitor ? "showMonitor" : "task") +
            (rank.empty() ? "(" : "Ordered(" + rank + ", ") + quoteCpp(name) + ", {" + arguments + "}" +
            subscopeArg + ");\n";
    }
    if (const auto site = readAttribute<int64_t>(graph_, op, "grhsim.replaySite")) {
        if (monitor || strobe || name == "monitoroff" || name == "monitoron")
            throw std::invalid_argument("Guarded simulation requires immediate tasks");
        call = guarded("!replay_.consume(" + number(*site) + ")", call);
    }
    if (name == "grhsim_check_known") call = "throw grh_runtime::UnknownWrite{};\n";
    if (callOnly) return call;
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
    }
    if (!sampling_) {
        guard = "__builtin_expect(" + cast("bool", guard) + ", 0)";
        if (!monitor && !strobe) body = coldTask(body);
    }
    if (eventValues_ && readAttribute<bool>(graph_, op, "eventDriven").value_or(false))
        guard = condition(eventValues_->at(args.front())) + " && " + guard;
    if (process != "initial") body += reactivate(op);
    auto sample = sampleEffect(op);
    if (!sample.empty() && (name == "finish" || name == "stop" || name == "fatal"))
        sample += sampleOnly("grh_sample_.terminate();\n");
    return guarded(guard, sample + body);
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
        if (type.kind == ValueType::String)
            if (const auto* literal = stringLiteral(id)) return *literal + ".data()";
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
    const auto site = readAttribute<int64_t>(graph_, op, "grhsim.replaySite");
    std::string captured = returned ? ", return_value" : "";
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
        if (site && result) {
            if (type.kind == ValueType::String)
                throw std::invalid_argument("Guarded simulation cannot journal string DPI outputs");
            captured += ", " + local;
        }
        const bool logicVector = kind == "svLogicVecVal";
        const bool packed = logicVector || kind == "svBitVecVal" ||
            (!unsignedHost && type.kind == ValueType::Logic && type.width > 1 &&
             (kind == "bit" || (kind == "logic" && type.width > 64)));
        if (packed) {
            const auto bits = logicVector ? type.width / 2 : type.width;
            const auto word = kind == "bit" || kind == "svBitVecVal" ? "std::uint32_t" : "struct t_vpi_vecval";
            if (input) declaration += "const ";
            declaration += std::string(word) + "*";
            body += "std::array<" + std::string(word) + ", " +
                number((static_cast<std::uint64_t>(bits) + 31) / 32) + "> " + local + "{};\n";
            const auto width = number(bits);
            const std::string helper = logicVector ? "grh_runtime::dpiLogic" : "grh_runtime::dpi";
            if (source) {
                const auto srcExpr = value(source);
                const auto srcType = storageType(graph_, source, elements_);
                const bool directWideRef = type.width > 64 && !largeWidth(type.width) &&
                    srcType.shape.empty() && srcType.kind == ValueType::Logic &&
                    srcType.domain == LogicDomain::TwoState && srcType.width == type.width &&
                    simpleLvalue(srcExpr);
                body += helper + "Pack<" + width + ">(" + local + ", " +
                    (directWideRef ? srcExpr : clean(srcExpr, type)) + ");\n";
            }
            if (result) {
                const auto unpacked = local + "_bits";
                publishResults += privateType(type) + " " + unpacked + ";\n" +
                    helper + "Unpack<" + width + ">(" + unpacked + ", " + local + ");\n";
                publishResults += publish(result, unpacked);
            }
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
    if (site) {
        const auto fields = number(*site) + captured;
        if (returned) body += returnType + " return_value{};\n";
        auto invoke = (returned ? "return_value = " : "") + call + ";\n";
        if (!captured.empty()) invoke += "replay_.save(" + fields + ");\n";
        body += guarded("!replay_.consume(" + fields + ")", invoke);
    } else if (returned) body += "const auto return_value = " + call + ";\n";
    else body += call + ";\n";
    if (returned) body += publish(results[0], "return_value");
    body += publishResults;
    for (const auto result : results)
        body += sampleSource(result);
    body += reactivate(op);
    auto guard = callGuard(op);
    if (readAttribute<std::string>(graph_, op, "procKind") == "initial") {
        guard += " && !" + initialSite(op);
        body = initialSite(op) + " = true;\n" + body;
    }
    return {std::move(declaration), guarded(guard, sampleEffect(op) + body)};
}

Statement Lowering::make(OperationId op, bool nba, const partition::LocalMember* local) const {
    try {
        const auto kind = graph_.opKind(op);
        if (partition::isWrite(kind)) return {op, write(op, nba, {}, {}, false, local && local->directArrayWrite)};
        const auto results = graph_.opResults(op);
        if (results.size() != 1)
            throw std::invalid_argument("Expected one result for " + std::string(toString(kind)));
        const auto result = results.front();
        // Keep the scheduled operation and its provenance visible to Shape verification.
        if (stringLiteral(result)) return {op, "\n"};
        if (kind == sim::op::systemFunction) return {op, systemFunction(op, result)};
        if (kind == sim::op::edgeDetect) {
            const auto current = value(graph_.opOperands(op).front());
            const auto history = edgeHistory(op);
            const auto mode = readAttribute<std::string>(graph_, op, "edge").value();
            auto pulse = history + " != current";
            if (mode == "posedge") pulse = "!" + history + " && current";
            else if (mode == "negedge") pulse = history + " && !current";
            // Seed history from the first settled inputs. An initial high
            // level is not a transition from a synthesized low level.
            // firtool also emits an initial assignment when the asynchronous
            // reset is asserted while the inputs first settle.
            if (!readAttribute<bool>(graph_, op, "initialAsyncReset").value_or(false))
                pulse = "runtime_.evaluationCount() > 1 && (" + pulse + ")";
            if (activity_.eventTwoLayer) {
                return {op, "{\nconst bool current = " + condition(current) + ";\n" +
                    "const bool pulse = " + pulse + ";\n" +
                    "has_event |= (pulse != 0);\n" +
                    publish(result, "pulse") + sampleWrite(op) + history + " = current;\n}\n"};
            }
            return {op, "{\nconst bool current = " + condition(current) + ";\n" +
                publish(result, pulse) + sampleWrite(op) + history + " = current;\n}\n"};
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

std::string storageCellName(std::string_view prefix, std::size_t pool, std::size_t cell) {
    return std::string(prefix) + number(pool) + "[" + number(cell) + "]";
}

void declareStoragePool(Shape& shape, std::string_view prefix, std::size_t id,
                        const std::string& type, std::size_t cells, bool fillElements, bool align64) {
    const auto name = std::string(prefix) + number(id);
    if (type == "std::uint8_t") shape.bytePools.insert(name);
    else if (type.starts_with("std::array<std::uint8_t,")) shape.bytePools.insert(name + "[]");
    shape.members.push_back((align64 ? "alignas(64) " : "") + std::string("std::array<") + type + ", " +
                            number(cells) + "> " + name + "{};");
    // Private arrays are flat. Filling the outer pool with {} would create
    // an entire RAM temporary on the host stack in unoptimized builds.
    if (fillElements)
        shape.initialize.push_back({{}, "for (auto& array : " + name + ") array.fill({});\n"});
    else
        shape.initialize.push_back({{}, name + ".fill({});\n"});
}

std::string declareLocal(std::string_view type, std::string_view name) {
    return std::string(type) + " " + std::string(name) + "{};\n";
}

std::string declareAssembly(const Assembly& assembly, std::string_view name) {
    auto code = assembly.type + " " + assignment(name, assembly.initial);
    for (const auto& step : assembly.steps) code += step;
    return code;
}

void nameModel(Shape& shape, const Graph& graph, std::string_view publicTop) {
    const auto root = identifier(publicTop);
    shape.residualX = graph.metadata("grhsim.randomizeInitialX") == AttributeValue(true);
    shape.packedLogic = graph.metadata("grhsim.packedLogic") == AttributeValue(true);
    shape.logicDpi = graph.metadata("grhsim.logicDpi") == AttributeValue(true);
    shape.randomInit = shape.residualX;
    shape.className = "GrhSIM_" + root;
    shape.fileStem = "grhsim_" + root;
    const auto variant = graph.metadata("grhsim.fourStateVariant");
    if (variant == AttributeValue(std::string("fallback"))) {
        shape.guarded.fallback = true;
        shape.className += "_Fallback";
        shape.fileStem += "_fallback";
    } else if (variant == AttributeValue(std::string("fast"))) {
        shape.guarded.fast = true;
        for (const auto& port : graph.inputPorts()) shape.guarded.inputs.push_back(identifier(port.name));
        for (const auto& port : graph.outputPorts()) shape.guarded.outputs.push_back(identifier(port.name));
        if (auto masks = graph.metadata("grhsim.inputMasks"))
            for (const auto& name : std::get<std::vector<std::string>>(*masks))
                shape.guarded.masks.push_back(identifier(name));
    }
    shape.waveform = core::generationFlag("waveform");
}

bool traceVisible(const LogicalType& type, std::string_view name, bool memory) {
    if (type.kind != ValueType::Logic) return true;
    if (name.empty() && type.width <= 4096 && type.shape.empty()) return true;
    const auto* limits = core::generationOption("trace-limits");
    if (!limits) return true;
    if (std::string_view(limits) == "mixed" && !memory) return type.leafWidth() <= 4096;
    if (!memory && (name.starts_with('_') || name.find("$_") != name.npos)) return false;
    return type.width <= 4096 && (type.shape.empty() || type.width <= 32 * type.leafWidth());
}

std::string addPublicPort(Shape& shape, const Graph& graph, const Port& port,
                          std::unordered_set<std::string>& names, bool input) {
    const auto member = identifier(port.name);
    if (!names.emplace(member).second)
        throw std::invalid_argument("Event-staged port names collide after C++ sanitization: " + member);
    const auto type = graph.valueLogicalType(port.value);
    shape.publicMembers.push_back(publicType(type) + " " + member + "{};");
    if (shape.waveform && traceVisible(type, port.name))
        shape.waveformPorts.push_back("wave->add(model_." + member + ", " + quoteCpp(trace_names::decode(port.name)) +
            ", " + number(type.kind == ValueType::Logic ? type.leafWidth() : 0) +
            ", nullptr, " + (input ? "FST_VD_INPUT" : "FST_VD_OUTPUT") + ");");
    shape.initialize.push_back({{}, "model_." + member + " = {};\n"});
    return "model_." + member;
}

void addDecoderSelection(Shape& shape, std::size_t count) {
    addField(shape, "std::array<std::size_t, " + number(count) + ">", "grh_decode_selected_");
}

void appendActivityAccumulator(const ActivityPlan& activity, std::size_t slot, ActivityPlan::WordMask target,
                               std::string& prologue, std::string& epilogue,
                               Shape::NodeSegments* segments) {
    const auto mask = "grh_active_mask_" + number(slot) + "_" + number(target.word);
    const auto field = (activity.byteAccumulator(target) ? "std::uint8_t " : "std::uint64_t ") + mask + " = 0;";
    if (segments) segments->fields.push_back(field);
    else prologue += field + "\n";
    epilogue += activity.flushAccumulator(target, segments ? "frame." + mask : mask, slot) + "\n";
}

void activateSampleNode(Shape& shape, std::size_t slot) {
    shape.input.push_back({{}, "setActive(" + number(slot) + ");\n"});
}

void renderSegmentReferences(std::string& source, std::span<const SegmentValue> values) {
    std::string code;
    std::size_t copied = 0;
    visitSegmentReferences(source, values, [&](std::size_t offset, std::size_t end, const auto& value) {
        code.append(source, copied, offset - copied);
        code += value.frameCell.empty() ? value.name : value.frameCell;
        copied = end;
    });
    if (copied != 0) source = code + source.substr(copied);
}

// Pool assignment can turn a long sequence of otherwise identical updates
// into linear scans. Prove each subscript against the original sequence
// before replacing it, without moving any access across a statement.
static void compactFrameUpdates(std::string& code) {
    constexpr std::string_view start = "{\nconst bool grh_ok = ";
    constexpr std::string_view end = " : grh_slot);\n}\n";
    constexpr std::string_view pool = "grh_locals_";
    struct Row {
        std::vector<std::string_view> parts;
        std::vector<std::size_t> cells;
        std::size_t next = 0;
    };
    const std::string_view text = code;
    const auto parse = [&](std::size_t pos) {
        Row row;
        if (!text.substr(pos).starts_with(start)) return row;
        const auto stop = text.find(end, pos);
        if (stop == text.npos) return row;
        row.next = stop + end.size();
        for (auto at = text.find(pool, pos); at < stop; at = text.find(pool, pos)) {
            const auto open = text.find('[', at);
            if (open >= stop) return Row{};
            std::size_t index;
            const auto parsed = std::from_chars(text.data() + open + 1, text.data() + stop, index);
            if (parsed.ec != std::errc{} || *parsed.ptr != ']') return Row{};
            if (text.substr(pos, at - pos).ends_with("frame.")) at -= 6;
            row.parts.push_back(text.substr(pos, at - pos));
            row.parts.push_back(text.substr(at, open - at));
            row.cells.push_back(index);
            pos = parsed.ptr - text.data() + 1;
        }
        row.parts.push_back(text.substr(pos, row.next - pos));
        return row;
    };
    std::size_t copied = 0;
    std::string result;
    for (auto pos = text.find(start); pos != text.npos;) {
        const auto first = parse(pos);
        const auto second = parse(first.next);
        if (first.cells.empty() || first.parts != second.parts) {
            pos = text.find(start, pos + start.size());
            continue;
        }
        std::vector<std::size_t> strides;
        for (std::size_t i = 0; i < first.cells.size(); ++i) {
            if (second.cells[i] < first.cells[i]) break;
            strides.push_back(second.cells[i] - first.cells[i]);
        }
        auto next = second.next;
        std::size_t count = 2;
        while (strides.size() == first.cells.size() && next < text.size()) {
            const auto row = parse(next);
            if (row.parts != first.parts) break;
            bool match = true;
            for (std::size_t i = 0; i < strides.size(); ++i)
                match &= row.cells[i] == first.cells[i] + count * strides[i];
            if (!match) break;
            ++count;
            next = row.next;
        }
        if (count < 16) {
            pos = text.find(start, first.next);
            continue;
        }
        result += text.substr(copied, pos - copied);
        result += "for (std::size_t grh_row = 0; grh_row < " + number(count) + "; ++grh_row) ";
        for (std::size_t i = 0; i < strides.size(); ++i) {
            result += first.parts[2 * i];
            const auto cell = std::string(first.parts[2 * i + 1]) + "[" + number(first.cells[i]) + "]";
            result += strides[i] ? "(&" + cell + ")[grh_row * " + number(strides[i]) + "]" : cell;
        }
        result += first.parts.back();
        copied = next;
        pos = text.find(start, next);
    }
    if (copied) {
        result += text.substr(copied);
        code = std::move(result);
    }
}

void renderSegmentStorage(std::vector<Statement>& statements, std::span<const std::size_t> ends,
                          std::span<SegmentValue> values, Shape::NodeSegments& segments, bool poolFrame) {
    std::vector<std::string> declarations(ends.size());
    std::map<std::string_view, std::vector<SegmentValue*>> pools;
    // Assign same-segment scalar inputs directly into a typed local array in
    // first-use order. This changes neither their lifetime nor frame size.
    if (poolFrame) {
        std::map<std::pair<std::size_t, std::string_view>, std::size_t> local;
        for (const auto& statement : statements) {
            if (statement.code.size() < 4096 || statement.code.find("const bool grh_ok = ") == std::string::npos)
                continue;
            visitSegmentReferences(statement.code, values, [&](auto, auto, auto& value) {
                if (value.first != value.last || !value.type.starts_with("std::uint") ||
                    !value.frameCell.empty()) return;
                auto& count = local[{value.first, value.type}];
                value.frameCell = "grh_locals_" + value.type.substr(5) +
                                  "[" + number(count++) + "]";
            });
        }
        for (const auto& [key, count] : local) {
            const auto& [segment, type] = key;
            declarations[segment] += std::string(type) + " grh_locals_" +
                std::string(type.substr(5)) + "[" + number(count) + "]{};\n";
        }
    }
    for (auto& value : values) {
        if (value.first == partition::noNode || !value.frameCell.empty()) continue;
        const auto declaration = value.type + " " + value.name;
        if (value.first == value.last) {
            declarations[value.first] += declaration + "{};\n";
        } else if (poolFrame && !value.zeroInit && value.type != "bool") {
            pools[value.type].push_back(&value);
        } else {
            segments.fields.push_back(declaration + (value.zeroInit ? "{};" : ";"));
            value.frameCell = "frame." + value.name;
        }
    }
    for (auto& [type, live] : pools) {
        if (live.size() == 1) {
            auto& value = *live.front();
            segments.fields.push_back(value.type + " " + value.name + ";");
            value.frameCell = "frame." + value.name;
            continue;
        }
        std::ranges::stable_sort(live, {}, &SegmentValue::first);
        using OccupiedCell = std::pair<std::size_t, std::size_t>;
        std::priority_queue<OccupiedCell, std::vector<OccupiedCell>, std::greater<>> occupied;
        const auto name = "grh_locals_" + number(segments.fields.size());
        std::size_t count = 0;
        for (auto* value : live) {
            std::size_t cell;
            // A segment may use both values. Recycle only after the last
            // referencing segment of the previous occupant has returned.
            if (!occupied.empty() && occupied.top().first < value->first) {
                cell = occupied.top().second;
                occupied.pop();
            } else {
                cell = count++;
            }
            occupied.emplace(value->last, cell);
            value->frameCell = "frame." + name + "[" + number(cell) + "]";
        }
        segments.fields.push_back(std::string(type) + " " + name + "[" + number(count) + "];");
    }
    for (auto& statement : statements) {
        renderSegmentReferences(statement.code, values);
        if (poolFrame && statement.code.size() >= 4096 && statement.code.find("const bool grh_ok = ") != std::string::npos)
            compactFrameUpdates(statement.code);
    }
    std::size_t begin = 0;
    for (std::size_t segment = 0; segment < ends.size(); ++segment) {
        statements[begin].code.insert(0, declarations[segment]);
        begin = ends[segment];
    }
}

void requireTwoState(const LogicalType& type, std::string_view where) {
    if (type.kind == ValueType::Logic && type.domain == LogicDomain::FourState)
        throw std::invalid_argument("Four-state Logic is unsupported by event-staged at " + std::string(where));
}

static std::string powerUpSeed(std::string_view name) {
    uint64_t key = UINT64_C(14695981039346656037);
    for (const unsigned char c : name) key = (key ^ c) * UINT64_C(1099511628211);
    return "std::uint64_t rng = init_seed_ ^ " + hexWord(key) + ";\n";
}

void planInitialX(Shape& shape, const Graph& graph, const States& states, OperationId op) {
    if (shape.packedLogic && readAttribute<bool>(graph, op, "grhsim.initialXPacked").value_or(false)) {
        const auto& data = states.at(op);
        if (!data.type.shape.empty() || data.type.width > 64 || data.type.width % 2)
            throw std::invalid_argument("invalid packed initialization target");
        auto body = "{\n" + powerUpSeed(graph.operationDisplayName(op));
        body += "auto& cell = " + data.member + ";\n";
        body += "cell = wolvrix::grhsim_packed::randomize(" + number(data.type.width / 2) +
                ", cell, power_up_word(rng));\n}\n";
        shape.randomizeInitialX.push_back({op, std::move(body)});
        return;
    }
    const auto mask = readAttribute<std::string>(graph, op, "grhsim.initialXMask");
    if (!mask) return;
    const auto& data = states.at(op);
    const auto other = states.find(graph.findOperation(*mask));
    if (other == states.end() || other->second.type != data.type)
        throw std::invalid_argument("missing or mismatched initialization mask " + *mask);
    const auto leaf = leafType(data.type);
    const auto type = privateType(leaf);
    const bool array = !data.type.shape.empty();
    std::string body = "{\n" + powerUpSeed(graph.operationDisplayName(op));
    if (array) body += "for (std::size_t i = 0; i < " + number(data.type.width / leaf.width) + "; ++i) {\n";
    const auto suffix = array ? "[i]" : "";
    body += "auto& a = " + data.member + suffix + ";\nauto& b = " + other->second.member + suffix + ";\n";
    if (leaf.width > 64) {
        body += type + " bits = 0;\nfor (unsigned shift = 0; shift < " + number(leaf.width) +
            "; shift += 64) bits |= " + cast(type, "power_up_word(rng)") + " << shift;\n";
    } else body += "const auto bits = power_up_word(rng);\n";
    // X is 11 and Z is 01. Clear b only where a was set. Draw a full
    // row even if every bit is known, so later rows keep their stream.
    body += "const auto x = a & b;\nb &= ~a;\na ^= x & ~bits;\n";
    body += array ? "}\n}\n" : "}\n";
    shape.randomizeInitialX.push_back({op, std::move(body)});
}

void addState(Shape& shape, const Graph& graph, OperationId op, const StateShape& state,
              std::size_t pool,
              std::vector<std::vector<OperationId>>& zeroedInitializers) {
    const auto name = graph.operationDisplayName(op);
    requireTwoState(state.type, name);
    const auto leaf = leafType(state.type);
    const bool scalar = state.type.shape.empty();
    const auto rows = scalar ? 1 : state.type.width / leaf.width;
    const auto elementType = privateType(leaf);
    bool poolZeroed = state.type.kind == ValueType::Logic && state.type.domain == LogicDomain::TwoState;
    // State storage is allocated in typed pools. Declaration identity remains in
    // the state dump and initialization records.
    const auto initializers = grh::stateInitSpec(graph, op);
    for (const auto& init : initializers) {
        const auto first = init.start.value_or(0);
        const auto count = init.count.value_or(rows - first);
        if (first > rows || count > rows - first)
            throw std::invalid_argument(name + ": initializer extends past the declared state");
        const auto cell = scalar ? state.member : state.member + "[i]";
        auto expr = std::string{};
        std::string prefix;
        std::string code;
        switch (init.kind) {
        case grh::InitKind::PlusargMatch:
        case grh::InitKind::PlusargMiss:
            poolZeroed = false;
            code = std::string("if (") + (init.kind == grh::InitKind::PlusargMiss ? "!" : "") +
                "runtime_.plusarg(" + stringView(init.format) + ")) " + cell + " = " +
                clean(literal(init.value, leaf), leaf) + ";\n";
            break;
        case grh::InitKind::PlusargValue:
            poolZeroed = false;
            code = "if (const auto arg = runtime_.plusarg(" +
                stringView(std::string_view(init.format).substr(0, init.format.size() - 2)) +
                ")) " + cell + " = " + clean("grh_runtime::parsePlusarg<" + elementType +
                ">(*arg, '" + init.format.back() + "')", leaf) + ";\n";
            break;
        case grh::InitKind::Constant: {
            if (state.type.kind == ValueType::Logic) {
                // FIRRTL memory initializers can exceed SVInt::MAX_BITS. In
                // two-state storage both canonical fills are exactly zero.
                const auto width = number(state.type.width);
                const bool zero = init.value == "'0" || init.value == width + "'bx" || init.value == width + "'b0" ||
                    static_cast<bool>(parseBits(init.value, state.type.width, state.type.isSigned) == 0);
                if (poolZeroed && !init.random && zero) {
                    if (core::detail::firrtlProvenanceEnabled()) {
                        if (zeroedInitializers.size() <= pool) zeroedInitializers.resize(pool + 1);
                        zeroedInitializers[pool].push_back(op);
                    }
                    continue;
                }
                if (!zero || init.random) poolZeroed = false;
                if (zero && !scalar && !init.random) {
                    code = state.member + ".fill(0);\n";
                    break;
                }
            } else {
                poolZeroed = false;
            }
            const auto value = clean(literal(init.value, state.type), state.type);
            code = state.member + " = " + value + ";\n";
            break;
        }
        case grh::InitKind::Readmem:
            poolZeroed = false;
            if (count != 0) {
                code = "grh_runtime::readmem(" + state.member + ".data(), " + state.member + ".size(), " +
                    quoteCpp(init.file) + ", " + (init.format == "hex" ? "16" : "2") + ", 0, " +
                    number(first) + ", " + number(first + count - 1) + ");\n";
                code += "for (auto& cell : " + state.member + ") cell = " + clean("cell", leaf) + ";\n";
            }
            break;
        case grh::InitKind::Fill:
        case grh::InitKind::Random: {
            const bool random = init.random || init.kind == grh::InitKind::Random;
            if (random) poolZeroed = false;
            if (init.seed)
                prefix = "std::uint64_t rng = " + hexWord(static_cast<uint64_t>(*init.seed)) + ";\n";
            if (random) {
                const bool powerUp = &init == &initializers.front() && !init.seed &&
                    readAttribute<bool>(graph, op, "grhsim.randomInit").value_or(false);
                if (powerUp) {
                    // Flattened state names survive storage packing and schedule changes.
                    // Never consume the simulated $random stream for power-up values.
                    shape.randomInit = true;
                    prefix = powerUpSeed(name);
                }
                const auto generator = powerUp ? "power_up_word(rng)" :
                    init.seed ? "grh_runtime::nextRandom(rng)" : "runtime_.random()";
                if (leaf.width > 64) {
                    expr = "{\n" + elementType + " bits = 0;\n"
                        "for (unsigned shift = 0; shift < " + number(leaf.width) + "; shift += 64) bits |= " +
                        cast(elementType, generator) + " << shift;\n" + cell + " = bits;\n}\n";
                } else expr = cell + " = " + clean(generator, leaf) + ";\n";
            } else {
                const auto value = clean(literal(init.value, leaf), leaf);
                if (state.type.kind == ValueType::Logic) {
                    const auto bits = parseBits(init.value, leaf.width, leaf.isSigned);
                    const bool zero = !bits.hasUnknown() && static_cast<bool>(bits == 0);
                    if (poolZeroed && zero) {
                        if (core::detail::firrtlProvenanceEnabled()) {
                            if (zeroedInitializers.size() <= pool) zeroedInitializers.resize(pool + 1);
                            zeroedInitializers[pool].push_back(op);
                        }
                        continue;
                    }
                    if (!zero) poolZeroed = false;
                } else {
                    poolZeroed = false;
                }
                expr = cell + " = " + value + ";\n";
            }
            if (scalar) code = "{\n" + prefix + expr + "}\n";
            else code = "{\n" + prefix + "for (std::size_t i = " + number(first) + "; i < " +
                number(first + count) + "; ++i) {\n" + expr + "}\n}\n";
            break;
        }
        }
        if (!code.empty()) shape.initialize.push_back({op, std::move(code)});
    }
}

void addStateDump(Shape& shape, const Graph& graph, OperationId op, const StateShape& state,
                  std::size_t pool, std::size_t slot, std::string& previousName,
                  const std::string& name, unsigned plane) {
    const auto leaf = leafType(state.type);
    const bool scalar = state.type.shape.empty();
    // One escaped literal per logical field keeps provenance and eliminates
    // the pointer relocation and repeated path prefix of each descriptor.
    if (pool > UINT32_MAX || slot > UINT32_MAX)
        throw std::invalid_argument("GRHSIM state descriptor index exceeds uint32_t");
    if (shape.dumpState.empty())
        shape.dumpState.push_back({{}, "static constexpr char descriptors[] =\n"});
    std::string row;
    const auto encode = [&](std::uint64_t value) {
        while (value >= 128) {
            row += static_cast<char>((value & 127) | 128);
            value >>= 7;
        }
        row += static_cast<char>(value);
    };
    const auto prefix = std::ranges::mismatch(previousName, name).in1 - previousName.begin();
    encode(prefix);
    encode(name.size() - prefix);
    row.append(name, prefix);
    encode(pool);
    encode(slot);
    const auto width = leaf.kind == ValueType::Logic ? leaf.width : 0;
    const bool hidden = shape.waveform && !traceVisible(state.type, name,
        !scalar && graph.opAttrRange(op).find("firrtl.memory").has_value());
    encode(plane ? ((std::uint64_t{plane} << 34) | 4ULL) : 4ULL * width + 2 * hidden + leaf.isSigned);
    shape.dumpState.push_back({op, "    " + quoteCpp(row) + "\n"});
    previousName = name;
}

void finishStateDump(Shape& shape, const Graph& graph, std::string_view prefix, std::size_t poolCount) {
    if (!poolCount) return;
    std::string code = ";\ngrh_runtime::DumpCursor fields{descriptors, descriptors + sizeof(descriptors) - 1};\n";
    if (shape.waveform) {
        // Resolve each state to a stable address once, reusing the dump descriptor table.
        code += "if (wave) {\n    const grh_runtime::Waveform::Pool statePools[] = {\n";
        for (std::size_t pool = 0; pool < poolCount; ++pool)
            code += "        grh_runtime::Waveform::pool(" + std::string(prefix) + number(pool) + "),\n";
        code += "    };\n    wave->addStates(statePools, fields,\n";
        if (auto instances = graph.metadata("grhsim.debugInstances")) {
            std::string records;
            for (const auto& text : std::get<std::vector<std::string>>(*instances)) {
                records.append(text).push_back('\0');
                if (records.size() >= 8192) {
                    code += quoteCpp(records) + "\n";
                    records.clear();
                }
            }
            if (!records.empty()) code += quoteCpp(records) + "\n";
        }
        code += "        \"\");\n    return;\n}\n";
    }
    code += "const grh_runtime::DumpPool pools[] = {\n";
    for (std::size_t pool = 0; pool < poolCount; ++pool)
        code += "    grh_runtime::dumpPool(" + std::string(prefix) + number(pool) + "),\n";
    code += "};\ngrh_runtime::dumpFields(stream, pools, fields);\n";
    shape.dumpState.push_back({{}, std::move(code)});
}

void planSamples(Shape& shape, const Graph& graph, const States& states,
                 const ValueNames& compute, const ValueNames& event, const ValueNames& output,
                 const ElementWidths& elements) {
    auto& sampling = shape.sampling.emplace();
    const auto add = [&](std::string category, const LogicalType& type, const LogicalType& storage,
                         std::string key, std::string name, std::string reason) {
        if (type.kind == ValueType::String)
            reason = "variable_width_string";
        const auto index = sampling.objects.size();
        if (index > UINT32_MAX)
            throw std::invalid_argument("GRHSIM sample object IDs exceed 32 bits");
        const auto bits = type.kind == ValueType::String ? 0 :
                          type.kind == ValueType::Real ? 64 : type.valueWidth();
        const auto leafBits = type.kind == ValueType::Logic ? storage.leafWidth() : bits;
        sampling.objects.push_back({std::move(category), bits, leafBits, std::move(key),
                                    std::move(name), std::move(reason)});
        return index;
    };
    const auto sampleState = [&](OperationId op, std::size_t index, std::string_view storage) {
        sampling.states.emplace(op, index);
        const auto& object = sampling.objects[index];
        if (!object.reason.empty()) return;
        sampling.baselines.push_back({op, sampleObserve(index, storage, object.leafBits, SampleKind::State)});
        sampling.finalStates.push_back({op, sampleObserve(index, storage, object.leafBits, SampleKind::State)});
    };
    const auto external = [&](OperationId op) {
        return operationEffect(graph, op) == OpEffect::External;
    };
    // Stage two appends only pure operations and values. It preserves the
    // serialized ordinals of the simplify checkpoint entries.
    core::detail::forEachSerializedOperation(graph, [&](uint32_t serial, OperationId op) {
        const auto kind = graph.opKind(op);
        if (kind == grh::op::registerDecl || kind == grh::op::latch) {
            const auto type = grh::stateLogicalType(graph, op);
            const auto state = states.find(op);
            const auto reason = state == states.end() ? "no_emitted_storage" : "";
            const auto index = add(type.shape.empty() ? "register" : "memory", type, type,
                                   "o:" + number(serial), graph.operationDisplayName(op), reason);
            if (state != states.end()) sampleState(op, index, state->second.member);
        } else if (kind == sim::op::edgeDetect) {
            const LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
            const auto index = add("register", bit, bit, "o:" + number(serial) + ":history",
                                   graph.operationDisplayName(op), "");
            sampleState(op, index, edgeHistory(op));
        } else if (external(op) && graph.opResults(op).empty()) {
            const auto index = sampling.objects.size();
            if (index > UINT32_MAX)
                throw std::invalid_argument("GRHSIM sample object IDs exceed 32 bits");
            sampling.objects.push_back({"external", 0, 0, "o:" + number(serial) + ":effect",
                                        graph.operationDisplayName(op), {}});
            sampling.effects.emplace(op, index);
        }
    });
    std::unordered_set<ValueId, ValueIdHash> inputs;
    for (const auto& port : graph.inputPorts()) inputs.insert(port.value);
    for (const auto& port : graph.inoutPorts()) inputs.insert(port.in);
    core::detail::forEachSerializedValue(graph, [&](uint32_t serial, ValueId value) {
        const auto isInput = inputs.contains(value);
        const auto def = graph.valueDef(value);
        if (!isInput && (!def || !external(def))) return;
        const auto type = graph.valueLogicalType(value);
        const auto storage = isInput ? type : storageType(graph, value, &elements);
        const auto lookup = [&]() -> const std::string* {
            for (const auto* names : {&compute, &event, &output})
                if (const auto it = names->find(value); it != names->end()) return &it->second;
            return nullptr;
        };
        const auto* name = lookup();
        const auto index = add(isInput ? "input" : "external", type, storage, "v:" + number(serial),
                               graph.valueDisplayName(value), name ? "" : "no_emitted_storage");
        if (isInput) {
            sampling.inputs.emplace(value, index);
        } else {
            sampling.sources.emplace(value, index);
            const auto& object = sampling.objects[index];
            if (name && object.reason.empty())
                sampling.baselines.push_back({def, sampleObserve(index, *name, object.leafBits, SampleKind::State)});
        }
    });
    std::unordered_set<ValueId, ValueIdHash> seen;
    for (auto it = shape.input.rbegin(); it != shape.input.rend(); ++it) {
        auto& statement = *it;
        const auto value = statement.servedValue;
        if (!value || !seen.insert(value).second) continue;
        const auto id = sampling.inputs.at(value);
        const auto& object = sampling.objects[id];
        if (object.reason.empty())
            statement.code += sampleObserve(id, compute.at(value), object.leafBits, SampleKind::Input);
    }
}

void addScopedValues(Shape& shape, const Graph& graph, std::span<const OperationId> operations,
                     std::string_view prefix, ValueNames& names, const ValueNames& stringLiterals) {
    for (const auto op : operations) {
        for (const auto id : graph.opResults(op)) {
            if (stringLiterals.contains(id)) continue;
            auto name = std::string(prefix) + number(id.index);
            if (names.emplace(id, name).second)
                addField(shape, privateType(graph.valueLogicalType(id)), name);
        }
    }
}

std::string inputCode(const std::string& port, const std::string& destination,
                      const LogicalType& type, std::string notify,
                      const OutputPublication* publication, bool conditionalLeafWrite) {
    if (type.shape.empty()) {
        auto body = destination + " = next;\n";
        if (publication) body += publishOutputs(*publication, "next", type);
        return "{\nconst auto next = " + clean(port, type) + ";\n" +
            guarded("next != " + destination, body + notify) + "}\n";
    }
    const auto width = type.leafWidth();
    const auto cell = destination + "[i]";
    const auto copy = conditionalLeafWrite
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

void lowerDeferredOutputs(Shape& shape, const Graph& graph, const Lowering& output,
                          const OutputPublications& publications, std::size_t count) {
    const auto words = (count + activityWordBits - 1) / activityWordBits;
    if (!words) return;
    addField(shape, "std::array<std::uint64_t, " + number(words) + ">", "grh_output_dirty_");
    std::vector<ValueId> ordered(count);
    for (const auto& [value, publication] : publications) ordered[publication.dirty] = value;
    const bool provenance = core::detail::firrtlProvenanceEnabled();
    for (std::size_t word = 0; word < words; ++word) {
        Statement statement{{}, "{\nauto dirty = std::exchange(grh_output_dirty_[" + number(word) + "], 0);\n"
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
                             const Lowering& output, OperationId op, Phase phase, bool nba,
                             const partition::LocalMember* local) {
    OperationShape result;
    const auto kind = graph.opKind(op);
    const std::string prefix = phase == Phase::Compute ? "grh_c" : phase == Phase::Event ? "grh_e" : "grh_o";
    if ((!local || (!local->replacement && local->expression < 0 && !local->hasProgSynth())) &&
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
        const auto stringLiterals = lowering.eventTwoLayer() ? planStringLiterals(*bodyGraph) : ValueNames{};
        addScopedValues(bodyShape, *bodyGraph, operations, name + "_v_", names, stringLiterals);
        const States noStates;
        const Boundaries noBoundaries;
        const ActivityPlan noActivity;
        const auto body = Lowering(*bodyGraph, Phase::FixedPoint, names, names, noStates, noBoundaries, noActivity)
                              .withStringLiterals(stringLiterals);
        FixedPointShape fixed{
            op, name, quoteCpp(graph.operationDisplayName(op) + " (" + bodyName + ")"), {},
        };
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
    shape.rewrites.scalarChangeCheckedWrites -= batch.mergedPorts;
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

} // namespace wolvrix::lib::transform::emit::shape_detail
