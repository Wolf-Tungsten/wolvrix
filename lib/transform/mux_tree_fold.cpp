#include "transform/mux_tree_fold.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "input_validation.hpp"
#include "ingest/node_attributes.hpp"

#include "core/wolvrix.hpp"
#include "register_write_internal.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform
{

    namespace
    {
        using wolvrix::lib::core::Graph;
        using wolvrix::lib::core::Operation;
        using wolvrix::lib::core::OperationId;
        using wolvrix::lib::core::OperationIdHash;
        using wolvrix::lib::core::OperationKind;
        using wolvrix::lib::core::SymbolId;
        using wolvrix::lib::core::ValueId;
        using wolvrix::lib::core::ValueIdHash;
        using write_detail::findAttr;

        // ------------------------------------------------------------------
        // constant literal helpers
        // ------------------------------------------------------------------

        std::string normalizeConstLiteral(std::string_view literal)
        {
            std::string cleaned;
            cleaned.reserve(literal.size());
            for (char ch : literal)
            {
                if (ch == '_' || std::isspace(static_cast<unsigned char>(ch)))
                {
                    continue;
                }
                cleaned.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
            }
            return cleaned;
        }

        // Parse a non-negative integer literal of at most 64 bits. On success
        // returns the value and stores the declared width (or -1 when the
        // literal carries no explicit size).
        std::optional<uint64_t> parseConstLiteralUint(std::string_view literal, int64_t &width)
        {
            const std::string cleaned = normalizeConstLiteral(literal);
            width = -1;
            if (cleaned.empty() || cleaned.front() == '"' || cleaned.front() == '$')
            {
                return std::nullopt;
            }
            int base = 10;
            std::string digits;
            const std::size_t tick = cleaned.find('\'');
            if (tick != std::string::npos)
            {
                const std::string widthText = cleaned.substr(0, tick);
                if (!widthText.empty())
                {
                    int64_t parsedWidth = 0;
                    for (char ch : widthText)
                    {
                        if (!std::isdigit(static_cast<unsigned char>(ch)))
                        {
                            return std::nullopt;
                        }
                        parsedWidth = parsedWidth * 10 + (ch - '0');
                        if (parsedWidth > (1 << 24))
                        {
                            return std::nullopt;
                        }
                    }
                    width = parsedWidth;
                }
                std::size_t pos = tick + 1;
                if (pos < cleaned.size() && cleaned[pos] == 's')
                {
                    return std::nullopt; // signed literal: not an index candidate
                }
                if (pos < cleaned.size())
                {
                    switch (cleaned[pos])
                    {
                    case 'b': base = 2; ++pos; break;
                    case 'o': base = 8; ++pos; break;
                    case 'd': base = 10; ++pos; break;
                    case 'h': base = 16; ++pos; break;
                    default: break; // unsized fill form: '0 / '1
                    }
                }
                digits = cleaned.substr(pos);
            }
            else
            {
                digits = cleaned;
                if (digits.rfind("0x", 0) == 0) { base = 16; digits = digits.substr(2); }
                else if (digits.rfind("0b", 0) == 0) { base = 2; digits = digits.substr(2); }
                else if (digits.rfind("0o", 0) == 0) { base = 8; digits = digits.substr(2); }
            }
            if (digits.empty())
            {
                return std::nullopt;
            }
            uint64_t value = 0;
            for (char ch : digits)
            {
                int digit = -1;
                if (ch >= '0' && ch <= '9') { digit = ch - '0'; }
                else if (ch >= 'a' && ch <= 'f') { digit = ch - 'a' + 10; }
                else if (ch == 'x' || ch == 'z' || ch == '?') { return std::nullopt; }
                else { return std::nullopt; }
                if (digit >= base)
                {
                    return std::nullopt;
                }
                if (value > (UINT64_MAX - static_cast<uint64_t>(digit)) / static_cast<uint64_t>(base))
                {
                    return std::nullopt; // beyond 64 bits
                }
                value = value * static_cast<uint64_t>(base) + static_cast<uint64_t>(digit);
            }
            return value;
        }

        struct RegisterInfo
        {
            OperationId op;
            int64_t width = 0;
            std::vector<int64_t> shape;
            int64_t elemCount = 0;
            int64_t elemWidth = 0;
        };

        struct EqConstMatch
        {
            ValueId ptr;
            uint64_t constant = 0;
            bool isEq = true;
        };

        struct ElemReadMatch
        {
            std::string regSym;
            int64_t index = 0;
        };

        bool isSweepableKind(OperationKind kind)
        {
            switch (kind)
            {
            case ::wolvrix::lib::dialect::grh::op::assign:
            case ::wolvrix::lib::dialect::grh::op::mux:
            case ::wolvrix::lib::dialect::grh::op::eq:
            case ::wolvrix::lib::dialect::grh::op::ne:
            case ::wolvrix::lib::dialect::grh::op::lt:
            case ::wolvrix::lib::dialect::grh::op::le:
            case ::wolvrix::lib::dialect::grh::op::gt:
            case ::wolvrix::lib::dialect::grh::op::ge:
            case ::wolvrix::lib::dialect::grh::op::bitAnd:
            case ::wolvrix::lib::dialect::grh::op::bitOr:
            case ::wolvrix::lib::dialect::grh::op::bitXor:
            case ::wolvrix::lib::dialect::grh::op::bitXnor:
            case ::wolvrix::lib::dialect::grh::op::bitNot:
            case ::wolvrix::lib::dialect::grh::op::logicAnd:
            case ::wolvrix::lib::dialect::grh::op::logicOr:
            case ::wolvrix::lib::dialect::grh::op::logicNot:
            case ::wolvrix::lib::dialect::grh::op::reduceAnd:
            case ::wolvrix::lib::dialect::grh::op::reduceOr:
            case ::wolvrix::lib::dialect::grh::op::reduceXor:
            case ::wolvrix::lib::dialect::grh::op::reduceNor:
            case ::wolvrix::lib::dialect::grh::op::reduceNand:
            case ::wolvrix::lib::dialect::grh::op::reduceXnor:
            case ::wolvrix::lib::dialect::grh::op::add:
            case ::wolvrix::lib::dialect::grh::op::sub:
            case ::wolvrix::lib::dialect::grh::op::mul:
            case ::wolvrix::lib::dialect::grh::op::div:
            case ::wolvrix::lib::dialect::grh::op::mod:
            case ::wolvrix::lib::dialect::grh::op::shl:
            case ::wolvrix::lib::dialect::grh::op::lShr:
            case ::wolvrix::lib::dialect::grh::op::aShr:
            case ::wolvrix::lib::dialect::grh::op::concat:
            case ::wolvrix::lib::dialect::grh::op::replicate:
            case ::wolvrix::lib::dialect::grh::op::sliceStatic:
            case ::wolvrix::lib::dialect::grh::op::sliceDynamic:
            case ::wolvrix::lib::dialect::grh::op::sliceArray:
            case ::wolvrix::lib::dialect::grh::op::constant:
            case ::wolvrix::lib::dialect::grh::op::registerReadPort:
            case ::wolvrix::lib::dialect::grh::op::registerReadArrayPort:
                return true;
            default:
                return false;
            }
        }

        // ------------------------------------------------------------------
        // per-graph folder
        // ------------------------------------------------------------------

        class Folder
        {
        public:
            explicit Folder(Graph &graph, bool guardedWrites) : graph_(graph), booleans_(graph),
                                                               guardedWrites_(guardedWrites) {}

            bool run()
            {
                foldReadTrees();
                foldWriteGroups();
                if (guardedWrites_) foldGuardedWriteGroups();
                foldPadReads();
                sweepDead();
                return readTreesFolded_ + writeGroupsFolded_ + padReadsFolded_ + sweptOps_ > 0;
            }

            int64_t readTreesFolded() const { return readTreesFolded_; }
            int64_t writeGroupsFolded() const { return writeGroupsFolded_; }
            int64_t padReadsFolded() const { return padReadsFolded_; }
            int64_t sweptOps() const { return sweptOps_; }

        private:
            // ---- basic helpers ----

            OperationId defOf(ValueId value) const
            {
                if (!value.valid())
                {
                    return OperationId::invalid();
                }
                const OperationId def = graph_.valueDef(value);
                if (!def.valid() || erased_.count(def) != 0)
                {
                    return OperationId::invalid();
                }
                return def;
            }

            OperationKind defKind(ValueId value) const
            {
                const OperationId def = defOf(value);
                if (!def.valid())
                {
                    return ::wolvrix::lib::dialect::grh::op::constant; // sentinel: never matched
                }
                return graph_.opKind(def);
            }

            // Follow transparent aliases (grh.assign, single-input grh.concat).
            ValueId strip(ValueId value) const
            {
                for (int depth = 0; depth < 128 && value.valid(); ++depth)
                {
                    const OperationId def = defOf(value);
                    if (!def.valid())
                    {
                        return value;
                    }
                    const auto kind = graph_.opKind(def);
                    const auto operands = graph_.opOperands(def);
                    if ((kind == ::wolvrix::lib::dialect::grh::op::assign || kind == ::wolvrix::lib::dialect::grh::op::concat) &&
                        operands.size() == 1 &&
                        graph_.valueWidth(value) == graph_.valueWidth(operands[0]))
                    {
                        value = operands[0];
                        continue;
                    }
                    return value;
                }
                return value;
            }

            std::optional<std::string> asConstText(ValueId value) const
            {
                value = strip(value);
                const OperationId def = defOf(value);
                if (!def.valid() || graph_.opKind(def) != ::wolvrix::lib::dialect::grh::op::constant)
                {
                    return std::nullopt;
                }
                const auto attr = findAttr(graph_, def, "constValue");
                if (!attr)
                {
                    return std::nullopt;
                }
                if (const auto text = attr->get<std::string>())
                {
                    return normalizeConstLiteral(*text);
                }
                return std::nullopt;
            }

            std::optional<uint64_t> asConstUint(ValueId value, int64_t *widthOut = nullptr) const
            {
                if (auto text = asConstText(value))
                {
                    int64_t width = -1;
                    if (auto parsed = parseConstLiteralUint(*text, width))
                    {
                        if (widthOut)
                        {
                            *widthOut = width;
                        }
                        return parsed;
                    }
                }
                return std::nullopt;
            }

            std::optional<EqConstMatch> asEqConst(ValueId value, unsigned depth = 0) const
            {
                if (depth > 16) return std::nullopt;
                value = strip(value);
                const OperationId def = defOf(value);
                if (!def.valid())
                {
                    return std::nullopt;
                }
                const OperationKind kind = graph_.opKind(def);
                const auto operands = graph_.opOperands(def);
                if (operands.size() == 1 && graph_.valueWidth(value) == 1)
                {
                    const auto input = strip(operands[0]);
                    if (kind == ::wolvrix::lib::dialect::grh::op::reduceOr || kind == ::wolvrix::lib::dialect::grh::op::reduceNor ||
                        (kind == ::wolvrix::lib::dialect::grh::op::logicNot && graph_.valueWidth(input) > 1))
                        return EqConstMatch{input, 0, kind != ::wolvrix::lib::dialect::grh::op::reduceOr};
                    if ((kind == ::wolvrix::lib::dialect::grh::op::reduceAnd || kind == ::wolvrix::lib::dialect::grh::op::reduceNand) &&
                        graph_.valueWidth(input) <= 64)
                    {
                        const auto width = graph_.valueWidth(input);
                        const auto maximum = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
                        return EqConstMatch{input, maximum, kind == ::wolvrix::lib::dialect::grh::op::reduceAnd};
                    }
                    if (kind == ::wolvrix::lib::dialect::grh::op::bitNot || kind == ::wolvrix::lib::dialect::grh::op::logicNot)
                    {
                        if (auto match = asEqConst(input, depth + 1))
                        {
                            match->isEq = !match->isEq;
                            return match;
                        }
                    }
                }
                if (kind != ::wolvrix::lib::dialect::grh::op::eq && kind != ::wolvrix::lib::dialect::grh::op::ne)
                {
                    return std::nullopt;
                }
                if (operands.size() != 2)
                {
                    return std::nullopt;
                }
                const ValueId lhs = strip(operands[0]);
                const ValueId rhs = strip(operands[1]);
                const bool isEq = kind == ::wolvrix::lib::dialect::grh::op::eq;
                if (auto rc = asConstUint(rhs))
                {
                    return EqConstMatch{lhs, *rc, isEq};
                }
                if (auto lc = asConstUint(lhs))
                {
                    return EqConstMatch{rhs, *lc, isEq};
                }
                return std::nullopt;
            }

            const RegisterInfo *findRegister(std::string_view regSym)
            {
                const auto it = regs_.find(std::string(regSym));
                if (it != regs_.end())
                {
                    return it->second.op.valid() ? &it->second : nullptr;
                }
                RegisterInfo info;
                const OperationId op = graph_.findOperation(regSym);
                if (op.valid() && erased_.count(op) == 0 &&
                    graph_.opKind(op) == ::wolvrix::lib::dialect::grh::op::registerDecl)
                {
                    info.op = op;
                    if (const auto attr = findAttr(graph_, op, "width"))
                    {
                        if (const auto w = attr->get<int64_t>())
                        {
                            info.width = *w;
                        }
                    }
                    if (const auto attr = findAttr(graph_, op, "shape"))
                    {
                        if (const auto dims = attr->get<std::vector<int64_t>>())
                        {
                            info.shape.assign(dims->begin(), dims->end());
                        }
                    }
                }
                // Only rank-1 array registers qualify.
                if (!info.op.valid() || info.width <= 0 || info.shape.size() != 1 ||
                    info.shape[0] <= 0 || info.width % info.shape[0] != 0 ||
                    info.shape[0] > (1 << 20))
                {
                    info = RegisterInfo{};
                }
                else
                {
                    info.elemCount = info.shape[0];
                    info.elemWidth = info.width / info.shape[0];
                }
                auto [slot, inserted] = regs_.emplace(std::string(regSym), std::move(info));
                (void)inserted;
                return slot->second.op.valid() ? &slot->second : nullptr;
            }

            // Element read of a rank-1 array register with a constant index:
            // grh.registerReadArrayPort(reg, c) | grh.sliceStatic(grh.registerReadPort reg)
            // | grh.sliceArray(grh.registerReadPort reg, c). Aliases already stripped.
            std::optional<ElemReadMatch> asElemRead(ValueId value, int64_t expectedWidth)
            {
                value = strip(value);
                const OperationId def = defOf(value);
                if (!def.valid())
                {
                    return std::nullopt;
                }
                const OperationKind kind = graph_.opKind(def);
                const auto operands = graph_.opOperands(def);
                if (kind == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort)
                {
                    const auto indexCount = ::wolvrix::lib::dialect::grh::arrayPortIndexCount(graph_, def);
                    if (!indexCount || *indexCount != 1 || operands.size() != 1)
                    {
                        return std::nullopt;
                    }
                    const auto attr = findAttr(graph_, def, "regSymbol");
                    if (!attr)
                    {
                        return std::nullopt;
                    }
                    const auto sym = attr->get<std::string>();
                    if (!sym)
                    {
                        return std::nullopt;
                    }
                    const RegisterInfo *info = findRegister(*sym);
                    if (!info || (expectedWidth > 0 && info->elemWidth != expectedWidth))
                    {
                        return std::nullopt;
                    }
                    if (graph_.valueWidth(value) != info->elemWidth)
                    {
                        return std::nullopt;
                    }
                    const auto index = asConstUint(operands[0]);
                    if (!index || *index >= static_cast<uint64_t>(info->elemCount))
                    {
                        return std::nullopt;
                    }
                    return ElemReadMatch{std::string(*sym), static_cast<int64_t>(*index)};
                }
                if (kind == ::wolvrix::lib::dialect::grh::op::sliceStatic && operands.size() == 1)
                {
                    const auto startAttr = findAttr(graph_, def, "sliceStart");
                    const auto endAttr = findAttr(graph_, def, "sliceEnd");
                    if (!startAttr || !endAttr)
                    {
                        return std::nullopt;
                    }
                    const auto startPtr = startAttr->get<int64_t>();
                    const auto endPtr = endAttr->get<int64_t>();
                    if (!startPtr || !endPtr || *startPtr < 0 || *endPtr < *startPtr)
                    {
                        return std::nullopt;
                    }
                    const ValueId base = strip(operands[0]);
                    const OperationId baseDef = defOf(base);
                    if (!baseDef.valid() || graph_.opKind(baseDef) != ::wolvrix::lib::dialect::grh::op::registerReadPort)
                    {
                        return std::nullopt;
                    }
                    const auto attr = findAttr(graph_, baseDef, "regSymbol");
                    if (!attr)
                    {
                        return std::nullopt;
                    }
                    const auto sym = attr->get<std::string>();
                    if (!sym)
                    {
                        return std::nullopt;
                    }
                    const RegisterInfo *info = findRegister(*sym);
                    if (!info)
                    {
                        return std::nullopt;
                    }
                    const int64_t width = *endPtr - *startPtr + 1;
                    if (width != info->elemWidth || *startPtr % info->elemWidth != 0)
                    {
                        return std::nullopt;
                    }
                    const int64_t index = *startPtr / info->elemWidth;
                    if (index >= info->elemCount)
                    {
                        return std::nullopt;
                    }
                    return ElemReadMatch{std::string(*sym), index};
                }
                if (kind == ::wolvrix::lib::dialect::grh::op::sliceArray && operands.size() == 2)
                {
                    const ValueId base = strip(operands[0]);
                    const OperationId baseDef = defOf(base);
                    if (!baseDef.valid() || graph_.opKind(baseDef) != ::wolvrix::lib::dialect::grh::op::registerReadPort)
                    {
                        return std::nullopt;
                    }
                    const auto attr = findAttr(graph_, baseDef, "regSymbol");
                    if (!attr)
                    {
                        return std::nullopt;
                    }
                    const auto sym = attr->get<std::string>();
                    if (!sym)
                    {
                        return std::nullopt;
                    }
                    const RegisterInfo *info = findRegister(*sym);
                    if (!info || (expectedWidth > 0 && info->elemWidth != expectedWidth))
                    {
                        return std::nullopt;
                    }
                    if (graph_.valueWidth(value) != info->elemWidth)
                    {
                        return std::nullopt;
                    }
                    const auto index = asConstUint(operands[1]);
                    if (!index || *index >= static_cast<uint64_t>(info->elemCount))
                    {
                        return std::nullopt;
                    }
                    return ElemReadMatch{std::string(*sym), static_cast<int64_t>(*index)};
                }
                return std::nullopt;
            }

            // Structural value equivalence with bounded depth: two separately
            // instantiated but identical expression trees compare equal.
            bool sameValue(ValueId lhs, ValueId rhs, int depth) const
            {
                lhs = strip(lhs);
                rhs = strip(rhs);
                if (lhs == rhs)
                {
                    return true;
                }
                if (depth <= 0)
                {
                    return false;
                }
                const auto lhsShape = graph_.valueShape(lhs), rhsShape = graph_.valueShape(rhs);
                if (graph_.valueWidth(lhs) != graph_.valueWidth(rhs) ||
                    graph_.valueSigned(lhs) != graph_.valueSigned(rhs) ||
                    !std::equal(lhsShape.begin(), lhsShape.end(), rhsShape.begin(), rhsShape.end()))
                    return false;
                const OperationId lhsDef = defOf(lhs);
                const OperationId rhsDef = defOf(rhs);
                if (!lhsDef.valid() || !rhsDef.valid())
                {
                    return false;
                }
                if (graph_.opKind(lhsDef) != graph_.opKind(rhsDef))
                {
                    return false;
                }
                if (!isSweepableKind(graph_.opKind(lhsDef)) ||
                    graph_.opResults(lhsDef).size() != 1 || graph_.opResults(rhsDef).size() != 1)
                    return false;
                const auto lhsAttrs = graph_.opAttrRange(lhsDef);
                const auto rhsAttrs = graph_.opAttrRange(rhsDef);
                if (lhsAttrs.size() != rhsAttrs.size())
                {
                    return false;
                }
                for (std::size_t i = 0; i < lhsAttrs.size(); ++i)
                {
                    if (lhsAttrs[i].key() != rhsAttrs[i].key() || !(lhsAttrs[i].value() == rhsAttrs[i].value()))
                    {
                        return false;
                    }
                }
                const auto lhsOperands = graph_.opOperands(lhsDef);
                const auto rhsOperands = graph_.opOperands(rhsDef);
                if (lhsOperands.size() != rhsOperands.size())
                {
                    return false;
                }
                for (std::size_t i = 0; i < lhsOperands.size(); ++i)
                {
                    if (!sameValue(lhsOperands[i], rhsOperands[i], depth - 1))
                    {
                        return false;
                    }
                }
                return true;
            }

            // ---- creators ----

            ValueId makeConst(uint64_t value, int64_t width)
            {
                char buf[96];
                std::snprintf(buf, sizeof(buf), "%lld'h%llx",
                              static_cast<long long>(width),
                              static_cast<unsigned long long>(value));
                const ValueId result = graph_.createValue(
                    graph_.makeInternalValSym(), static_cast<int32_t>(width), false);
                const OperationId op = graph_.createOperation(::wolvrix::lib::dialect::grh::op::constant,
                                                              graph_.makeInternalOpSym());
                graph_.addResult(op, result);
                graph_.setAttr(op, "constValue", std::string(buf));
                return result;
            }

            ValueId makeArrayRead(const std::string &regSym, ValueId index, int64_t elemWidth)
            {
                const ValueId result = graph_.createValue(
                    graph_.makeInternalValSym(), static_cast<int32_t>(elemWidth), false);
                const OperationId op = graph_.createOperation(
                    ::wolvrix::lib::dialect::grh::op::registerReadArrayPort, graph_.makeInternalOpSym());
                graph_.addOperand(op, index);
                graph_.addResult(op, result);
                graph_.setAttr(op, "regSymbol", regSym);
                return result;
            }

            // idx < limit ? idx : fallback (index-space clamp, all width pw)
            ValueId makeIndexClamp(ValueId idx, int64_t limit, int64_t fallback, int64_t pw)
            {
                const ValueId limitConst = makeConst(static_cast<uint64_t>(limit), pw);
                const ValueId ltResult = graph_.createValue(graph_.makeInternalValSym(), 1, false);
                const OperationId lt = graph_.createOperation(::wolvrix::lib::dialect::grh::op::lt,
                                                              graph_.makeInternalOpSym());
                graph_.addOperand(lt, idx);
                graph_.addOperand(lt, limitConst);
                graph_.addResult(lt, ltResult);
                const ValueId fallbackConst = makeConst(static_cast<uint64_t>(fallback), pw);
                const ValueId muxResult = graph_.createValue(
                    graph_.makeInternalValSym(), static_cast<int32_t>(pw), false);
                const OperationId mux = graph_.createOperation(::wolvrix::lib::dialect::grh::op::mux,
                                                               graph_.makeInternalOpSym());
                graph_.addOperand(mux, ltResult);
                graph_.addOperand(mux, idx);
                graph_.addOperand(mux, fallbackConst);
                graph_.addResult(mux, muxResult);
                return muxResult;
            }

            // ---- pattern R: constant-index read mux tree -> dynamic read ----

            void foldReadTrees()
            {
                std::vector<OperationId> muxOps;
                for (const OperationId id : graph_.operations())
                {
                    if (id.valid() && erased_.count(id) == 0 &&
                        graph_.opKind(id) == ::wolvrix::lib::dialect::grh::op::mux)
                    {
                        muxOps.push_back(id);
                    }
                }
                for (const OperationId root : muxOps)
                {
                    if (erased_.count(root) != 0)
                    {
                        continue;
                    }
                    const auto rootResults = graph_.opResults(root);
                    if (rootResults.size() != 1 || graph_.opOperands(root).size() != 3)
                    {
                        continue;
                    }
                    const ValueId rootResult = rootResults[0];
                    if (foldedTreeResults_.count(rootResult) != 0)
                    {
                        continue; // inner node of an already folded tree
                    }
                    if (graph_.valueIsOutput(rootResult) || graph_.valueIsInout(rootResult))
                    {
                        continue;
                    }
                    if (!graph_.valueShape(rootResult).empty())
                    {
                        continue;
                    }
                    const int64_t elemWidth = graph_.valueWidth(rootResult);
                    if (elemWidth <= 0)
                    {
                        continue;
                    }

                    std::vector<uint64_t> conds;
                    std::vector<ValueId> treeResults;
                    ValueId ptr;
                    std::string regSym;
                    const RegisterInfo *info = nullptr;
                    int64_t tailIndex = -1;
                    bool ok = true;
                    OperationId cur = root;
                    while (true)
                    {
                        const auto curOperands = graph_.opOperands(cur);
                        if (curOperands.size() != 3)
                        {
                            ok = false;
                            break;
                        }
                        const auto eqc = asEqConst(curOperands[0]);
                        if (!eqc)
                        {
                            ok = false;
                            break;
                        }
                        if (conds.empty())
                        {
                            ptr = strip(eqc->ptr);
                            if (graph_.valueSigned(ptr) || !graph_.valueShape(ptr).empty())
                            {
                                ok = false;
                                break;
                            }
                        }
                        else if (!sameValue(eqc->ptr, ptr, 4))
                        {
                            ok = false;
                            break;
                        }
                        const ValueId leafValue = eqc->isEq ? curOperands[1] : curOperands[2];
                        const ValueId contValue = eqc->isEq ? curOperands[2] : curOperands[1];
                        const auto leaf = asElemRead(leafValue, elemWidth);
                        if (!leaf || static_cast<uint64_t>(leaf->index) != eqc->constant)
                        {
                            ok = false;
                            break;
                        }
                        if (regSym.empty())
                        {
                            regSym = leaf->regSym;
                            info = findRegister(regSym);
                            if (!info || info->elemWidth != elemWidth)
                            {
                                ok = false;
                                break;
                            }
                        }
                        else if (leaf->regSym != regSym)
                        {
                            ok = false;
                            break;
                        }
                        conds.push_back(eqc->constant);
                        treeResults.push_back(graph_.opResults(cur)[0]);
                        if (conds.size() > (1 << 16))
                        {
                            ok = false;
                            break;
                        }
                        const ValueId contStripped = strip(contValue);
                        const OperationId next = defOf(contStripped);
                        if (next.valid() && graph_.opKind(next) == ::wolvrix::lib::dialect::grh::op::mux)
                        {
                            cur = next;
                            continue;
                        }
                        const auto tail = asElemRead(contStripped, elemWidth);
                        if (!tail || tail->regSym != regSym)
                        {
                            ok = false;
                            break;
                        }
                        tailIndex = tail->index;
                        break;
                    }
                    if (!ok || !info || conds.empty())
                    {
                        continue;
                    }
                    const int64_t elemCount = info->elemCount;
                    if (static_cast<int64_t>(conds.size()) + 1 != elemCount)
                    {
                        continue; // full coverage required
                    }
                    std::vector<uint8_t> seen(static_cast<std::size_t>(elemCount), 0);
                    bool covered = true;
                    for (const uint64_t c : conds)
                    {
                        if (c >= static_cast<uint64_t>(elemCount) || seen[c] != 0)
                        {
                            covered = false;
                            break;
                        }
                        seen[c] = 1;
                    }
                    if (!covered || tailIndex < 0 || tailIndex >= elemCount || seen[tailIndex] != 0)
                    {
                        continue;
                    }
                    const int64_t pw = graph_.valueWidth(ptr);
                    if (pw <= 0 || pw > 62)
                    {
                        continue;
                    }
                    ValueId index = ptr;
                    if ((uint64_t{1} << pw) > static_cast<uint64_t>(elemCount))
                    {
                        index = makeIndexClamp(ptr, elemCount, tailIndex, pw);
                    }
                    const ValueId read = makeArrayRead(regSym, index, elemWidth);
                    ::wolvrix::lib::dialect::grh::replaceAllUsesWithView(graph_, rootResult, read);
                    for (const ValueId v : treeResults)
                    {
                        foldedTreeResults_.insert(v);
                    }
                    sweepSeeds_.push_back(root);
                    ++readTreesFolded_;
                }
            }

            // ---- pattern W: per-element write decoder -> dynamic write ports ----

            struct WriteLevel
            {
                ValueId enableTerm; // invalid when the condition is a bare equality
                ValueId ptr;
                ValueId data;
            };

            struct ChainWrite
            {
                OperationId op;
                ValueId enable;
                std::vector<WriteLevel> levels;
                bool tailHold = false;
                ValueId tailConstVal;
                std::string tailConstText;
            };

            struct ConstWrite
            {
                OperationId op;
                ValueId enable;
                ValueId dataVal;
                std::string text;
            };

            void foldWriteGroups()
            {
                std::map<std::string, std::vector<OperationId>> groups;
                for (const OperationId id : graph_.operations())
                {
                    if (!id.valid() || erased_.count(id) != 0)
                    {
                        continue;
                    }
                    if (!::wolvrix::lib::dialect::grh::isRegisterWritePortKind(graph_.opKind(id)))
                    {
                        continue;
                    }
                    const auto attr = findAttr(graph_, id, "regSymbol");
                    if (!attr)
                    {
                        continue;
                    }
                    if (const auto sym = attr->get<std::string>())
                    {
                        groups[std::string(*sym)].push_back(id);
                    }
                }
                for (auto &[sym, ops] : groups)
                {
                    const auto order = [&](const OperationId id) {
                        const auto attr = findAttr(graph_, id, "writerOrder");
                        const auto priority = attr ? attr->get<int64_t>() : std::nullopt;
                        if (!priority || *priority < 0) throw std::invalid_argument("Writer requires nonnegative writerOrder");
                        return *priority;
                    };
                    std::sort(ops.begin(), ops.end(), [&](const auto lhs, const auto rhs) {
                        return order(lhs) < order(rhs);
                    });
                    foldOneWriteGroup(sym, ops);
                }
                if (std::getenv("WOLVRIX_MUXFOLD_DEBUG") != nullptr)
                {
                    for (auto &[sym, ops] : groups)
                    {
                        if (ops.size() >= 32)
                        {
                            debugAnalyzeGroup(sym, ops);
                        }
                    }
                }
            }

            // Debug-only (WOLVRIX_MUXFOLD_DEBUG): report why a large write
            // group did not fold — entry coverage, chain/const split, and the
            // first condition/tail form that is not a plain decoder.
            void debugAnalyzeGroup(const std::string &regSym, const std::vector<OperationId> &ops)
            {
                const RegisterInfo *info = findRegister(regSym);
                const int64_t elemCount = info ? info->elemCount : -1;
                std::unordered_set<int64_t> entries;
                std::string firstFail;
                int64_t chains = 0;
                int64_t consts = 0;
                int64_t cleanChains = 0;
                bool hasFoldedMarker = false;
                for (const OperationId id : ops)
                {
                    if (erased_.count(id) != 0)
                    {
                        continue;
                    }
                    const Operation op = graph_.getOperation(id);
                    if (op.kind() != ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort)
                    {
                        firstFail = std::string("non-array-write:") +
                                    std::string(wolvrix::lib::core::toString(op.kind()));
                        break;
                    }
                    if (op.operands().size() < 4)
                    {
                        firstFail = "arity";
                        break;
                    }
                    const auto idxC = asConstUint(op.operands()[1]);
                    if (!idxC)
                    {
                        hasFoldedMarker = true; // already-dynamic write port
                        continue;
                    }
                    entries.insert(static_cast<int64_t>(*idxC));
                    const ValueId data = strip(op.operands()[2]);
                    if (asConstText(data))
                    {
                        ++consts;
                        continue;
                    }
                    ++chains;
                    std::string thisFail;
                    ValueId cur = data;
                    while (true)
                    {
                        const OperationId curDef = defOf(cur);
                        if (!curDef.valid() || graph_.opKind(curDef) != ::wolvrix::lib::dialect::grh::op::mux)
                        {
                            break;
                        }
                        const Operation muxOp = graph_.getOperation(curDef);
                        if (muxOp.operands().size() != 3)
                        {
                            thisFail = "mux-arity";
                            break;
                        }
                        const ValueId cond = strip(muxOp.operands()[0]);
                        if (asEqConst(cond))
                        {
                            cur = strip(muxOp.operands()[2]);
                            continue;
                        }
                        const OperationId condDef = defOf(cond);
                        bool andWithEq = false;
                        if (condDef.valid() && graph_.opKind(condDef) == ::wolvrix::lib::dialect::grh::op::bitAnd)
                        {
                            const Operation andOp = graph_.getOperation(condDef);
                            for (const ValueId a : andOp.operands())
                            {
                                if (asEqConst(a))
                                {
                                    andWithEq = true;
                                    break;
                                }
                            }
                        }
                        if (andWithEq)
                        {
                            cur = strip(muxOp.operands()[2]);
                            continue;
                        }
                        thisFail = std::string("cond:") +
                                   (condDef.valid()
                                        ? std::string(wolvrix::lib::core::toString(graph_.opKind(condDef)))
                                        : std::string("leaf"));
                        break;
                    }
                    if (thisFail.empty())
                    {
                        if (asElemRead(cur, info ? info->elemWidth : 0))
                        {
                            ++cleanChains;
                        }
                        else if (asConstText(cur))
                        {
                            ++cleanChains;
                        }
                        else
                        {
                            const OperationId tailDef = defOf(cur);
                            thisFail = std::string("tail:") +
                                       (tailDef.valid()
                                            ? std::string(wolvrix::lib::core::toString(graph_.opKind(tailDef)))
                                            : std::string("leaf"));
                        }
                    }
                    if (firstFail.empty() && !thisFail.empty())
                    {
                        firstFail = thisFail;
                    }
                }
                if (firstFail.empty() && chains > 0 && cleanChains == chains)
                {
                    firstFail = "uniformity-or-coverage";
                }
                debugLines.push_back(
                    "mux-tree-fold group [" + regSym + "] writes=" + std::to_string(ops.size()) +
                    " entries=" + std::to_string(entries.size()) + "/" + std::to_string(elemCount) +
                    " consts=" + std::to_string(consts) + " chains=" + std::to_string(chains) +
                    (hasFoldedMarker ? " [dyn-present]" : "") + " first=" + firstFail);
            }

            void foldOneWriteGroup(const std::string &regSym, const std::vector<OperationId> &ops)
            {
                const RegisterInfo *info = findRegister(regSym);
                if (!info)
                {
                    return;
                }
                const int64_t elemCount = info->elemCount;
                const int64_t elemWidth = info->elemWidth;
                if (elemCount < 2 || elemCount > (1 << 16) ||
                    static_cast<int64_t>(ops.size()) < elemCount)
                {
                    return;
                }

                std::vector<std::optional<ChainWrite>> chainByEntry(static_cast<std::size_t>(elemCount));
                std::vector<std::optional<ConstWrite>> constByEntry(static_cast<std::size_t>(elemCount));
                std::vector<ValueId> events;
                std::optional<std::vector<std::string>> eventEdges;
                bool signatureKnown = false;

                for (const OperationId id : ops)
                {
                    if (graph_.opKind(id) != ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort)
                    {
                        return; // non-array write in the group: leave the register alone
                    }
                    const auto operands = graph_.opOperands(id);
                    const auto indexCount = ::wolvrix::lib::dialect::grh::arrayPortIndexCount(graph_, id);
                    if (!indexCount || *indexCount != 1)
                    {
                        return;
                    }
                    const auto eventStart = ::wolvrix::lib::dialect::grh::firstEventOperandIndex(graph_, id);
                    if (!eventStart || *eventStart != 3)
                    {
                        return; // [updateCond, i0, data, events...] layout required
                    }
                    const auto edgeAttr = findAttr(graph_, id, "eventEdge");
                    if (!edgeAttr)
                    {
                        return;
                    }
                    const auto edges = edgeAttr->get<std::vector<std::string>>();
                    if (!edges)
                    {
                        return;
                    }
                    const auto opEvents = operands.subspan(*eventStart);
                    if (opEvents.size() != edges->size())
                    {
                        return;
                    }
                    if (!signatureKnown)
                    {
                        events.assign(opEvents.begin(), opEvents.end());
                        eventEdges.emplace(edges->begin(), edges->end());
                        signatureKnown = true;
                    }
                    else
                    {
                        if (opEvents.size() != events.size() || !std::equal(edges->begin(), edges->end(), eventEdges->begin(), eventEdges->end()))
                        {
                            return;
                        }
                        bool sameEvents = true;
                        for (std::size_t i = 0; i < events.size(); ++i)
                        {
                            if (!sameValue(opEvents[i], events[i], 2))
                            {
                                sameEvents = false;
                                break;
                            }
                        }
                        if (!sameEvents)
                        {
                            return;
                        }
                    }
                    const auto indexConst = asConstUint(operands[1]);
                    if (!indexConst || *indexConst >= static_cast<uint64_t>(elemCount))
                    {
                        return;
                    }
                    const int64_t entry = static_cast<int64_t>(*indexConst);
                    const ValueId enable = strip(operands[0]);
                    const ValueId data = strip(operands[2]);

                    if (const auto constText = asConstText(data))
                    {
                        if (graph_.valueWidth(data) != elemWidth || constByEntry[entry])
                        {
                            return;
                        }
                        constByEntry[entry] = ConstWrite{id, enable, data, *constText};
                        continue;
                    }

                    ChainWrite chain;
                    chain.op = id;
                    chain.enable = enable;
                    ValueId cur = data;
                    while (true)
                    {
                        const OperationId curDef = defOf(cur);
                        if (!curDef.valid() || graph_.opKind(curDef) != ::wolvrix::lib::dialect::grh::op::mux)
                        {
                            break;
                        }
                        const auto muxOperands = graph_.opOperands(curDef);
                        if (muxOperands.size() != 3)
                        {
                            return;
                        }
                        const ValueId condValue = strip(muxOperands[0]);
                        auto eqc = asEqConst(condValue);
                        ValueId enableTerm;
                        if (!eqc)
                        {
                            const OperationId condDef = defOf(condValue);
                            if (!condDef.valid() || graph_.opKind(condDef) != ::wolvrix::lib::dialect::grh::op::bitAnd)
                            {
                                return;
                            }
                            const auto andOperands = graph_.opOperands(condDef);
                            if (andOperands.size() != 2)
                            {
                                return;
                            }
                            eqc = asEqConst(andOperands[0]);
                            if (eqc)
                            {
                                enableTerm = strip(andOperands[1]);
                            }
                            else
                            {
                                eqc = asEqConst(andOperands[1]);
                                if (eqc)
                                {
                                    enableTerm = strip(andOperands[0]);
                                }
                            }
                            if (!eqc)
                            {
                                return;
                            }
                        }
                        if (!eqc->isEq || static_cast<int64_t>(eqc->constant) != entry)
                        {
                            return; // condition must decode this entry's address
                        }
                        if (graph_.valueSigned(strip(eqc->ptr)) ||
                            !graph_.valueShape(strip(eqc->ptr)).empty())
                        {
                            return;
                        }
                        chain.levels.push_back(WriteLevel{enableTerm, strip(eqc->ptr),
                                                          strip(muxOperands[1])});
                        if (chain.levels.size() > 64)
                        {
                            return;
                        }
                        cur = strip(muxOperands[2]);
                    }
                    if (chain.levels.empty() || chainByEntry[entry])
                    {
                        return;
                    }
                    if (const auto hold = asElemRead(cur, elemWidth))
                    {
                        if (hold->regSym != regSym || hold->index != entry)
                        {
                            return; // hold branch must read back the same element
                        }
                        chain.tailHold = true;
                    }
                    else if (const auto tailText = asConstText(cur))
                    {
                        if (graph_.valueWidth(cur) != elemWidth)
                        {
                            return;
                        }
                        chain.tailHold = false;
                        chain.tailConstVal = cur;
                        chain.tailConstText = *tailText;
                    }
                    else
                    {
                        return;
                    }
                    chainByEntry[entry] = std::move(chain);
                }

                if (!signatureKnown)
                {
                    return;
                }
                std::size_t chainCount = 0;
                std::size_t constCount = 0;
                for (const auto &slot : chainByEntry)
                {
                    if (slot)
                    {
                        ++chainCount;
                    }
                }
                for (const auto &slot : constByEntry)
                {
                    if (slot)
                    {
                        ++constCount;
                    }
                }
                if (chainCount != static_cast<std::size_t>(elemCount) ||
                    (constCount != 0 && constCount != static_cast<std::size_t>(elemCount)))
                {
                    return;
                }

                // Uniformity across entries: the reference chain (entry 0) sets
                // the port list; every other entry must match structurally.
                const ChainWrite &ref = *chainByEntry[0];
                const std::size_t portCount = ref.levels.size();
                for (const auto &slot : chainByEntry)
                {
                    const ChainWrite &chain = *slot;
                    if (!sameValue(chain.enable, ref.enable, 4) ||
                        chain.levels.size() != portCount)
                    {
                        return;
                    }
                    for (std::size_t i = 0; i < portCount; ++i)
                    {
                        const WriteLevel &level = chain.levels[i];
                        const WriteLevel &refLevel = ref.levels[i];
                        if (level.enableTerm.valid() != refLevel.enableTerm.valid())
                        {
                            return;
                        }
                        if (level.enableTerm.valid() &&
                            !sameValue(level.enableTerm, refLevel.enableTerm, 6))
                        {
                            return;
                        }
                        if (!sameValue(level.ptr, refLevel.ptr, 6) ||
                            !sameValue(level.data, refLevel.data, 6))
                        {
                            return;
                        }
                    }
                    if (chain.tailHold != ref.tailHold)
                    {
                        return;
                    }
                    if (!chain.tailHold && chain.tailConstText != ref.tailConstText)
                    {
                        return;
                    }
                }
                ValueId resetEnable;
                ValueId resetData;
                if (constCount != 0)
                {
                    resetEnable = constByEntry[0]->enable;
                    resetData = constByEntry[0]->dataVal;
                    const std::string &resetText = constByEntry[0]->text;
                    for (const auto &slot : constByEntry)
                    {
                        if (!sameValue(slot->enable, resetEnable, 4) || slot->text != resetText)
                        {
                            return;
                        }
                    }
                }

                // ---- rewrite ----
                for (const auto &slot : chainByEntry)
                {
                    for (const ValueId operand : graph_.opOperands(slot->op))
                    {
                        const OperationId producer = defOf(operand);
                        if (producer.valid())
                        {
                            sweepSeeds_.push_back(producer);
                        }
                    }
                    erased_.insert(slot->op);
                    graph_.eraseOp(slot->op);
                }
                for (const auto &slot : constByEntry)
                {
                    if (!slot)
                    {
                        continue;
                    }
                    for (const ValueId operand : graph_.opOperands(slot->op))
                    {
                        const OperationId producer = defOf(operand);
                        if (producer.valid())
                        {
                            sweepSeeds_.push_back(producer);
                        }
                    }
                    erased_.insert(slot->op);
                    graph_.eraseOp(slot->op);
                }

                bool enableIsOne = false;
                if (const auto c = asConstUint(ref.enable))
                {
                    int64_t enableWidth = graph_.valueWidth(ref.enable);
                    enableIsOne = *c == 1 && enableWidth == 1;
                }

                auto makeEvents = [this, &events, &eventEdges](OperationId op)
                {
                    for (const ValueId event : events)
                    {
                        graph_.addOperand(op, event);
                    }
                    graph_.setAttr(op, "eventEdge", *eventEdges);
                };

                // Lowest priority first: const-default fill (zero-default form).
                if (!ref.tailHold)
                {
                    const OperationId fill = graph_.createOperation(
                        ::wolvrix::lib::dialect::grh::op::registerFillPort, graph_.makeInternalOpSym());
                    graph_.addOperand(fill, ref.enable);
                    graph_.addOperand(fill, ref.tailConstVal);
                    makeEvents(fill);
                    graph_.setAttr(fill, "regSymbol", regSym);
                    writerOrder_.assign(graph_, fill, regSym);
                }
                // Dynamic ports use ascending writerOrder from the innermost
                // mux level outward.
                for (std::size_t i = portCount; i-- > 0;)
                {
                    const WriteLevel &level = ref.levels[i];
                    ValueId enable = ref.enable;
                    if (level.enableTerm.valid())
                    {
                        if (enableIsOne)
                        {
                            enable = level.enableTerm;
                        }
                        else
                        {
                            enable = graph_.createValue(graph_.makeInternalValSym(), 1, false);
                            const OperationId andOp = graph_.createOperation(
                                ::wolvrix::lib::dialect::grh::op::bitAnd, graph_.makeInternalOpSym());
                            graph_.addOperand(andOp, ref.enable);
                            graph_.addOperand(andOp, level.enableTerm);
                            graph_.addResult(andOp, enable);
                        }
                    }
                    const OperationId write = graph_.createOperation(
                        ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort, graph_.makeInternalOpSym());
                    graph_.addOperand(write, enable);
                    graph_.addOperand(write, level.ptr);
                    graph_.addOperand(write, level.data);
                    makeEvents(write);
                    graph_.setAttr(write, "regSymbol", regSym);
                    writerOrder_.assign(graph_, write, regSym);
                }
                // Highest priority: uniform const (reset) fill.
                if (constCount != 0)
                {
                    const OperationId fill = graph_.createOperation(
                        ::wolvrix::lib::dialect::grh::op::registerFillPort, graph_.makeInternalOpSym());
                    graph_.addOperand(fill, resetEnable);
                    graph_.addOperand(fill, resetData);
                    makeEvents(fill);
                    graph_.setAttr(fill, "regSymbol", regSym);
                    writerOrder_.assign(graph_, fill, regSym);
                }
                ++writeGroupsFolded_;
            }

            // Guarded assignments produced by register-write-normalize. Unlike
            // pattern W, one entry may have several mutually exclusive writes,
            // and reset / whole writes form barriers rather than rejecting the
            // entire register. Keep the explicit writerOrder at each barrier.
            struct GuardedPort
            {
                OperationId source;
                ValueId pointer, enable, data;
                std::unordered_set<uint64_t> rows;
            };

            using Clause = std::vector<ValueId>;
            using Clauses = std::vector<Clause>;

            struct DataArm
            {
                ValueId data;
                std::vector<write_detail::Literal> path;
            };

            bool dataArms(ValueId data, std::vector<write_detail::Literal> &path,
                          std::vector<DataArm> &arms, unsigned &budget)
            {
                if (!budget || path.size() > 64) return false;
                --budget;
                data = strip(data);
                const auto def = defOf(data);
                if (def.valid() && graph_.opKind(def) == ::wolvrix::lib::dialect::grh::op::mux)
                {
                    const auto operands = graph_.opOperands(def);
                    if (operands.size() != 3 || graph_.valueWidth(operands[0]) != 1) return false;
                    path.emplace_back(operands[0], true);
                    if (!dataArms(operands[1], path, arms, budget)) return false;
                    path.back().second = false;
                    if (!dataArms(operands[2], path, arms, budget)) return false;
                    path.pop_back();
                    return true;
                }
                arms.push_back({data, path});
                return arms.size() <= 64;
            }

            std::optional<Clauses> guardClauses(ValueId value, int depth = 0)
            {
                if (depth > 128) return std::nullopt;
                value = strip(value);
                if (const auto c = asConstUint(value))
                    return *c ? Clauses{Clause{}} : Clauses{};
                const auto def = defOf(value);
                if (!def.valid()) return Clauses{Clause{value}};
                const auto kind = graph_.opKind(def);
                const auto args = graph_.opOperands(def);
                const bool isAnd = kind == ::wolvrix::lib::dialect::grh::op::bitAnd || kind == ::wolvrix::lib::dialect::grh::op::logicAnd;
                const bool isOr = kind == ::wolvrix::lib::dialect::grh::op::bitOr || kind == ::wolvrix::lib::dialect::grh::op::logicOr;
                if ((!isAnd && !isOr) || args.size() != 2 || graph_.valueWidth(value) != 1)
                    return Clauses{Clause{value}};
                auto left = guardClauses(args[0], depth + 1);
                auto right = guardClauses(args[1], depth + 1);
                if (!left || !right) return std::nullopt;
                if (isOr)
                {
                    if (left->size() + right->size() > 64) return std::nullopt;
                    left->insert(left->end(), right->begin(), right->end());
                    return left;
                }
                if (left->size() * right->size() > 64) return std::nullopt;
                Clauses result;
                for (const auto &a : *left)
                    for (const auto &b : *right)
                    {
                        Clause clause = a;
                        clause.insert(clause.end(), b.begin(), b.end());
                        result.push_back(std::move(clause));
                    }
                return result;
            }

            std::optional<Clauses> minimalGuardClauses(ValueId value)
            {
                auto expanded = guardClauses(value);
                if (!expanded) return std::nullopt;
                const auto less = [](ValueId a, ValueId b) { return a.index < b.index; };
                Clauses result;
                for (auto clause : *expanded)
                {
                    for (auto &term : clause) term = strip(term);
                    std::sort(clause.begin(), clause.end(), less);
                    clause.erase(std::unique(clause.begin(), clause.end()), clause.end());
                    std::vector<write_detail::Literal> facts;
                    for (auto term : clause) facts.emplace_back(term, true);
                    if (write_detail::contradictory(graph_, facts)) continue;
                    const auto includes = [&](const Clause &a, const Clause &b) {
                        return std::includes(a.begin(), a.end(), b.begin(), b.end(), less);
                    };
                    if (std::any_of(result.begin(), result.end(), [&](const Clause &prior) {
                        return includes(clause, prior);
                    })) continue;
                    std::erase_if(result, [&](const Clause &prior) { return includes(prior, clause); });
                    result.push_back(std::move(clause));
                }
                return result;
            }

            ValueId substituteRow(ValueId value, uint64_t row, ValueId pointer,
                                  std::unordered_map<ValueId, ValueId, ValueIdHash> &memo, int depth = 0)
            {
                value = strip(value);
                if (const auto it = memo.find(value); it != memo.end()) return it->second;
                if (depth > 128) return value;
                ValueId result = value;
                if (graph_.valueWidth(value) == 1)
                {
                    if (const auto c = asConstUint(value)) result = booleans_.literal(*c != 0);
                    else if (const auto def = defOf(value); def.valid())
                    {
                        const auto args = graph_.opOperands(def);
                        const auto kind = graph_.opKind(def);
                        if (auto eq = asEqConst(value); eq && eq->constant == row &&
                            graph_.valueWidth(eq->ptr) == graph_.valueWidth(pointer) &&
                            !graph_.valueSigned(eq->ptr))
                        {
                            auto a = strip(eq->ptr), b = pointer;
                            if (sameValue(a, b, 32)) result = booleans_.literal(eq->isEq);
                            else
                            {
                                if (b.index < a.index) std::swap(a, b);
                                result = booleans_.gate(eq->isEq ? ::wolvrix::lib::dialect::grh::op::eq : ::wolvrix::lib::dialect::grh::op::ne, a, b);
                            }
                        }
                        else if ((kind == ::wolvrix::lib::dialect::grh::op::bitNot || kind == ::wolvrix::lib::dialect::grh::op::logicNot) &&
                                 args.size() == 1 && graph_.valueWidth(args[0]) == 1)
                            result = booleans_.negate(substituteRow(args[0], row, pointer, memo, depth + 1));
                        else if ((kind == ::wolvrix::lib::dialect::grh::op::bitAnd || kind == ::wolvrix::lib::dialect::grh::op::logicAnd ||
                                  kind == ::wolvrix::lib::dialect::grh::op::bitOr || kind == ::wolvrix::lib::dialect::grh::op::logicOr) && args.size() == 2)
                        {
                            // Copy IDs before the recursive calls append gates.
                            const auto a = args[0], b = args[1];
                            const auto lhs = substituteRow(a, row, pointer, memo, depth + 1);
                            const auto rhs = substituteRow(b, row, pointer, memo, depth + 1);
                            result = booleans_.combine(kind == ::wolvrix::lib::dialect::grh::op::bitAnd || kind == ::wolvrix::lib::dialect::grh::op::logicAnd
                                                      ? ::wolvrix::lib::dialect::grh::op::bitAnd : ::wolvrix::lib::dialect::grh::op::bitOr, lhs, rhs);
                        }
                    }
                }
                memo.emplace(value, result);
                return result;
            }

            uint64_t pointerMaximum(ValueId value, int depth = 0)
            {
                value = strip(value);
                if (auto c = asConstUint(value)) return *c;
                const auto width = graph_.valueWidth(value);
                uint64_t bound = width < 63 ? (UINT64_C(1) << width) - 1 : UINT64_MAX;
                const auto def = defOf(value);
                if (!def.valid() || depth > 16) return bound;
                const auto args = graph_.opOperands(def);
                if (graph_.opKind(def) == ::wolvrix::lib::dialect::grh::op::concat && width < 63)
                {
                    bound = 0;
                    for (auto arg : args)
                        bound = (bound << graph_.valueWidth(arg)) | pointerMaximum(arg, depth + 1);
                }
                return bound;
            }

            std::optional<std::vector<GuardedPort>> planGuardedSegment(
                const std::vector<OperationId> &writes, int64_t elementCount, std::string &failure)
            {
                const auto reject = [&](std::string why) -> std::optional<std::vector<GuardedPort>> {
                    failure = std::move(why);
                    return std::nullopt;
                };
                if (writes.size() < 2) return reject("segment-too-small");
                std::vector<GuardedPort> ports;
                std::map<uint64_t, std::vector<std::size_t>> orderByRow;
                const auto reference = writes.front();
                const auto start = ::wolvrix::lib::dialect::grh::firstEventOperandIndex(graph_, reference);
                if (!start) return reject("missing-event-signature");
                // The arm planner appends gates. Retain only the event
                // signature across later graph growth.
                const auto referenceArgs = graph_.opOperands(reference);
                const std::vector<ValueId> referenceOperands(referenceArgs.begin(), referenceArgs.end());
                const auto referenceAttr = findAttr(graph_, reference, "eventEdge");
                if (!referenceAttr) return reject("missing-event-signature");
                const auto referenceView = referenceAttr->get<std::vector<std::string>>();
                if (!referenceView) return reject("missing-event-signature");
                const std::vector<std::string> referenceEdges(referenceView->begin(), referenceView->end());
                for (auto id : writes)
                {
                    const auto borrowedOperands = graph_.opOperands(id);
                    const auto eventStart = ::wolvrix::lib::dialect::grh::firstEventOperandIndex(graph_, id);
                    const auto edgeAttribute = findAttr(graph_, id, "eventEdge");
                    const auto edges = edgeAttribute ? edgeAttribute->get<std::vector<std::string>>() : std::nullopt;
                    if (!eventStart || *start != *eventStart ||
                        !edges || !std::equal(edges->begin(), edges->end(), referenceEdges.begin(), referenceEdges.end()) ||
                        borrowedOperands.size() != referenceOperands.size()) return reject("event-signature-mismatch");
                    for (std::size_t i = *start; i < borrowedOperands.size(); ++i)
                        if (!sameValue(borrowedOperands[i], referenceOperands[i], 16)) return reject("event-value-mismatch");
                    const auto row = asConstUint(borrowedOperands[1]);
                    if (!row || *row >= static_cast<uint64_t>(elementCount)) return reject("invalid-static-row");
                    std::vector<DataArm> arms;
                    std::vector<write_detail::Literal> path;
                    unsigned budget = 256;
                    if (!dataArms(borrowedOperands[2], path, arms, budget)) return reject("data-expansion-budget");
                    const auto writeEnable = borrowedOperands[0];
                    for (const auto &arm : arms)
                    {
                        auto guard = writeEnable;
                        for (const auto &[condition, positive] : arm.path)
                            guard = booleans_.combine(::wolvrix::lib::dialect::grh::op::bitAnd, guard,
                                positive ? condition : booleans_.negate(condition));
                        const auto clauses = minimalGuardClauses(guard);
                        if (!clauses) return reject("guard-expansion-budget");
                        for (const auto &clause : *clauses)
                        {
                            std::optional<EqConstMatch> anchor;
                            for (auto term : clause)
                            {
                                auto eq = asEqConst(term);
                                if (eq && eq->isEq && eq->constant == *row &&
                                    !graph_.valueSigned(eq->ptr) && graph_.valueShape(eq->ptr).empty())
                                { anchor = eq; break; }
                            }
                            if (!anchor) return reject("no-address-equality-row-" + std::to_string(*row));
                            const auto pointer = strip(anchor->ptr);
                            auto enable = booleans_.literal(true);
                            std::unordered_map<ValueId, ValueId, ValueIdHash> memo;
                            std::vector<ValueId> terms;
                            for (auto term : clause)
                                terms.push_back(substituteRow(term, *row, pointer, memo));
                            std::sort(terms.begin(), terms.end(), [](ValueId a, ValueId b) { return a.index < b.index; });
                            terms.erase(std::unique(terms.begin(), terms.end()), terms.end());
                            for (auto term : terms)
                                enable = booleans_.combine(::wolvrix::lib::dialect::grh::op::bitAnd, enable, term);
                            std::size_t slot = 0;
                            for (; slot < ports.size(); ++slot)
                                if (sameValue(pointer, ports[slot].pointer, 32) &&
                                    enable == ports[slot].enable && sameValue(arm.data, ports[slot].data, 32)) break;
                            if (slot == ports.size())
                            {
                                if (ports.size() >= 128) return reject("source-budget-row-" + std::to_string(*row));
                                ports.push_back({id, pointer, enable, arm.data, {}});
                            }
                            ports[slot].rows.insert(*row);
                            orderByRow[*row].push_back(slot);
                        }
                    }
                }
                if (ports.empty()) return reject("no-live-sources");
                if (ports.size() >= writes.size()) return reject("no-port-reduction");
                for (const auto &port : ports)
                {
                    const uint64_t maximum = pointerMaximum(port.pointer);
                    const uint64_t count = maximum >= static_cast<uint64_t>(elementCount - 1)
                                               ? elementCount : maximum + 1;
                    if (port.rows.size() != count)
                        return reject("row-coverage-" + std::to_string(port.rows.size()) + "/" + std::to_string(count) +
                            " pointer=" + graph_.valueDisplayName(port.pointer) +
                            " enable=" + graph_.valueDisplayName(port.enable) +
                            " data=" + graph_.valueDisplayName(port.data));
                    for (uint64_t row = 0; row < count; ++row)
                        if (!port.rows.contains(row)) return reject("missing-row-" + std::to_string(row));
                }
                // Folding must admit one common priority order across rows.
                std::vector<std::set<std::size_t>> next(ports.size());
                std::vector<unsigned> indegree(ports.size());
                for (const auto &[row, order] : orderByRow)
                    for (std::size_t i = 1; i < order.size(); ++i)
                        if (order[i - 1] != order[i] && next[order[i - 1]].insert(order[i]).second)
                            ++indegree[order[i]];
                std::set<std::size_t> ready;
                for (std::size_t i = 0; i < ports.size(); ++i) if (!indegree[i]) ready.insert(i);
                std::vector<GuardedPort> ordered;
                while (!ready.empty())
                {
                    const auto id = *ready.begin();
                    ready.erase(ready.begin());
                    ordered.push_back(ports[id]);
                    for (auto successor : next[id]) if (!--indegree[successor]) ready.insert(successor);
                }
                if (ordered.size() != ports.size()) return reject("priority-cycle");
                return ordered;
            }

            void foldGuardedWriteGroups()
            {
                std::map<std::string, std::vector<OperationId>> groups;
                for (auto id : graph_.operations())
                {
                    if (!id.valid() || erased_.contains(id) ||
                        !::wolvrix::lib::dialect::grh::isRegisterWritePortKind(graph_.opKind(id))) continue;
                    const auto attr = findAttr(graph_, id, "regSymbol");
                    if (const auto symbol = attr ? attr->get<std::string>() : std::nullopt)
                        groups[std::string(*symbol)].push_back(id);
                }
                for (auto &[symbol, writes] : groups)
                {
                    const auto order = [&](const OperationId id) {
                        const auto attr = findAttr(graph_, id, "writerOrder");
                        const auto priority = attr ? attr->get<int64_t>() : std::nullopt;
                        if (!priority || *priority < 0) throw std::invalid_argument("Writer requires nonnegative writerOrder");
                        return *priority;
                    };
                    std::sort(writes.begin(), writes.end(), [&](const auto lhs, const auto rhs) {
                        return order(lhs) < order(rhs);
                    });
                    const auto *reg = findRegister(symbol);
                    if (!reg) continue;
                    std::vector<GuardedPort> replacement;
                    std::vector<OperationId> segment;
                    bool changed = false;
                    const auto flush = [&] {
                        std::string failure;
                        if (auto folded = planGuardedSegment(segment, reg->elemCount, failure))
                        {
                            replacement.insert(replacement.end(), folded->begin(), folded->end());
                            changed = true;
                        }
                        else
                        {
                            if (std::getenv("WOLVRIX_MUXFOLD_DEBUG") && segment.size() >= 32)
                                debugLines.push_back("guarded-write " + symbol + " writes=" +
                                    std::to_string(segment.size()) + " first=" + failure);
                            for (auto id : segment) replacement.push_back({id, {}, {}, {}, {}});
                        }
                        segment.clear();
                    };
                    for (auto id : writes)
                    {
                        const auto operands = graph_.opOperands(id);
                        if (graph_.opKind(id) == ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort &&
                            ::wolvrix::lib::dialect::grh::arrayPortIndexCount(graph_, id) == 1 &&
                            operands.size() >= 3 && asConstUint(operands[1]))
                            segment.push_back(id);
                        else
                        {
                            flush();
                            replacement.push_back({id, {}, {}, {}, {}});
                        }
                    }
                    flush();
                    if (!changed) continue;
                    for (const auto &port : replacement)
                    {
                        const auto source = graph_.getOperation(port.source);
                        std::vector<ValueId> args(source.operands().begin(), source.operands().end());
                        if (port.pointer.valid())
                        { args[0] = port.enable; args[1] = port.pointer; args[2] = port.data; }
                        const auto rewritten = write_detail::copyWrite(graph_, source, args);
                        graph_.eraseAttr(rewritten, "writerOrder");
                        writerOrder_.assign(graph_, rewritten, symbol);
                    }
                    for (auto id : writes) { erased_.insert(id); graph_.eraseOp(id); }
                    ++writeGroupsFolded_;
                }
            }

            // ---- pattern P: padded-concat dynamic read -> clamped array read ----

            // Map a concat input (an element-width slice) to its source register
            // element; returns the element index, or -1 when unrecognized.
            // Constant inputs return -2 with constOut set (zero-pad form).
            int64_t traceElementSource(ValueId input, int64_t elemWidth,
                                       std::string &regSym, const RegisterInfo *&info,
                                       ValueId &constOut)
            {
                const ValueId stripped = strip(input);
                if (const auto constText = asConstText(stripped))
                {
                    if (graph_.valueWidth(stripped) == elemWidth)
                    {
                        constOut = stripped;
                        return -2;
                    }
                    return -1;
                }
                if (const auto elem = asElemRead(stripped, elemWidth))
                {
                    if (regSym.empty())
                    {
                        regSym = elem->regSym;
                        info = findRegister(regSym);
                        if (!info)
                        {
                            return -1;
                        }
                    }
                    else if (elem->regSym != regSym)
                    {
                        return -1;
                    }
                    return elem->index;
                }
                // slice of a replicated assembled element: {K{entry}}[c].field
                const OperationId def = defOf(stripped);
                if (!def.valid() || graph_.opKind(def) != ::wolvrix::lib::dialect::grh::op::sliceStatic)
                {
                    return -1;
                }
                const auto sliceOperands = graph_.opOperands(def);
                if (sliceOperands.size() != 1)
                {
                    return -1;
                }
                const auto startAttr = findAttr(graph_, def, "sliceStart");
                const auto endAttr = findAttr(graph_, def, "sliceEnd");
                if (!startAttr || !endAttr)
                {
                    return -1;
                }
                const auto startPtr = startAttr->get<int64_t>();
                const auto endPtr = endAttr->get<int64_t>();
                if (!startPtr || !endPtr || *startPtr < 0 || *endPtr - *startPtr + 1 != elemWidth)
                {
                    return -1;
                }
                const ValueId repValue = strip(sliceOperands[0]);
                const OperationId repDef = defOf(repValue);
                if (!repDef.valid() || graph_.opKind(repDef) != ::wolvrix::lib::dialect::grh::op::replicate)
                {
                    return -1;
                }
                const auto repOperands = graph_.opOperands(repDef);
                if (repOperands.size() != 1)
                {
                    return -1;
                }
                const ValueId assembled = strip(repOperands[0]);
                const int64_t assembledWidth = graph_.valueWidth(assembled);
                if (assembledWidth <= 0 || elemWidth > assembledWidth)
                {
                    return -1;
                }
                const int64_t fieldOffset = *startPtr % assembledWidth;
                const ValueId leaf = findLeafAt(assembled, fieldOffset, fieldOffset + elemWidth);
                if (!leaf.valid())
                {
                    return -1;
                }
                if (const auto constText = asConstText(leaf))
                {
                    (void)constText;
                    constOut = leaf;
                    return -2;
                }
                if (const auto elem = asElemRead(leaf, elemWidth))
                {
                    if (regSym.empty())
                    {
                        regSym = elem->regSym;
                        info = findRegister(regSym);
                        if (!info)
                        {
                            return -1;
                        }
                    }
                    else if (elem->regSym != regSym)
                    {
                        return -1;
                    }
                    return elem->index;
                }
                return -1;
            }

            // Find the concat leaf covering [lo, hi) exactly within value's flat
            // layout; invalid when the range does not align to a single leaf.
            ValueId findLeafAt(ValueId value, int64_t lo, int64_t hi)
            {
                value = strip(value);
                const int64_t width = graph_.valueWidth(value);
                if (width < hi || lo < 0)
                {
                    return ValueId::invalid();
                }
                const OperationId def = defOf(value);
                if (def.valid() && graph_.opKind(def) == ::wolvrix::lib::dialect::grh::op::concat)
                {
                    int64_t offset = width;
                    for (const ValueId child : graph_.opOperands(def))
                    {
                        const int64_t childWidth = graph_.valueWidth(strip(child));
                        offset -= childWidth;
                        if (lo >= offset && hi <= offset + childWidth)
                        {
                            return findLeafAt(child, lo - offset, hi - offset);
                        }
                    }
                    return ValueId::invalid();
                }
                if (lo == 0 && hi == width)
                {
                    return value;
                }
                return ValueId::invalid();
            }

            // Is the value an all-zero constant literal?
            bool isZeroConst(ValueId value) const
            {
                const auto text = asConstText(value);
                if (!text)
                {
                    return false;
                }
                std::string_view digits = *text;
                const std::size_t tick = digits.find('\'');
                if (tick != std::string_view::npos)
                {
                    digits.remove_prefix(tick + 1);
                    if (!digits.empty() && digits.front() == 's')
                    {
                        digits.remove_prefix(1);
                    }
                    if (!digits.empty() &&
                        (digits.front() == 'b' || digits.front() == 'o' ||
                         digits.front() == 'd' || digits.front() == 'h'))
                    {
                        digits.remove_prefix(1);
                    }
                }
                return !digits.empty() &&
                       digits.find_first_not_of('0') == std::string_view::npos;
            }

            // stage-07.1: array-width pad-concat read produced by field-wise
            // ingest: grh.sliceArray(grh.concat(padRun..., wholeArrayRead), idx, w)
            // where the LSB input is the whole-array read of a rank-1 register
            // (lanes [0, N)) and every MSB input is a uniform pad run — a
            // grh.replicate of one element-wide value, or an all-zero constant.
            // Folds to a clamped or muxed array read.
            bool tryFoldArrayPadConcat(OperationId id, ValueId result, ValueId index,
                                       OperationId baseDef, int64_t elemWidth)
            {
                std::vector<ValueId> inputs;
                std::function<void(ValueId)> flatten = [&](ValueId value) {
                    value = strip(value);
                    const OperationId def = defOf(value);
                    if (def.valid() && graph_.opKind(def) == ::wolvrix::lib::dialect::grh::op::concat)
                    {
                        for (const ValueId child : graph_.opOperands(def))
                        {
                            flatten(child);
                        }
                        return;
                    }
                    inputs.push_back(value);
                };
                for (const ValueId child : graph_.opOperands(baseDef))
                {
                    flatten(child);
                }
                if (inputs.size() < 2)
                {
                    return false;
                }
                // LSB input: whole-array read of the source register.
                const ValueId lsb = inputs.back();
                const OperationId lsbDef = defOf(lsb);
                if (!lsbDef.valid() || graph_.opKind(lsbDef) != ::wolvrix::lib::dialect::grh::op::registerReadPort)
                {
                    return false;
                }
                const auto regAttr = findAttr(graph_, lsbDef, "regSymbol");
                if (!regAttr)
                {
                    return false;
                }
                const auto regSymbol = regAttr->get<std::string>();
                if (!regSymbol)
                {
                    return false;
                }
                // Pad constants and clamping can thaw or grow the graph.
                const std::string regSym(*regSymbol);
                const RegisterInfo *info = findRegister(regSym);
                if (!info || info->elemWidth != elemWidth ||
                    graph_.valueWidth(lsb) != info->elemCount * elemWidth)
                {
                    return false;
                }
                // MSB inputs: uniform pad runs; all runs must agree on the
                // pad value (samePad at run granularity).
                int64_t padElem = -1;
                ValueId padValue = ValueId::invalid();
                bool havePad = false;
                for (std::size_t j = 0; j + 1 < inputs.size(); ++j)
                {
                    const ValueId run = inputs[j];
                    const int64_t runWidth = graph_.valueWidth(run);
                    if (runWidth <= 0 || runWidth % elemWidth != 0)
                    {
                        return false;
                    }
                    const OperationId runDef = defOf(run);
                    if (runDef.valid() && graph_.opKind(runDef) == ::wolvrix::lib::dialect::grh::op::replicate)
                    {
                        const auto repOperands = graph_.opOperands(runDef);
                        if (repOperands.size() != 1)
                        {
                            return false;
                        }
                        const auto repAttr = findAttr(graph_, runDef, "rep");
                        if (!repAttr)
                        {
                            return false;
                        }
                        const auto repCount = repAttr->get<int64_t>();
                        if (!repCount || *repCount <= 0 || *repCount * elemWidth != runWidth)
                        {
                            return false;
                        }
                        const ValueId elem = strip(repOperands[0]);
                        if (graph_.valueWidth(elem) != elemWidth)
                        {
                            return false;
                        }
                        if (!havePad)
                        {
                            padValue = elem;
                            havePad = true;
                            if (const auto elemRead = asElemRead(elem, elemWidth);
                                elemRead && elemRead->regSym == regSym)
                            {
                                padElem = elemRead->index;
                            }
                        }
                        else if (!sameValue(elem, padValue, 2))
                        {
                            return false;
                        }
                        continue;
                    }
                    if (isZeroConst(run))
                    {
                        if (!havePad)
                        {
                            padValue = makeConst(0, elemWidth);
                            havePad = true;
                        }
                        else if (!isZeroConst(padValue))
                        {
                            return false;
                        }
                        continue;
                    }
                    return false;
                }
                if (!havePad)
                {
                    return false;
                }
                const int64_t pw = graph_.valueWidth(index);
                if (pw <= 0 || pw > 62)
                {
                    return false;
                }
                ValueId folded;
                if (padElem >= 0)
                {
                    // element pad: index clamp  arr[idx < N ? idx : padElem]
                    const ValueId clamped = makeIndexClamp(index, info->elemCount, padElem, pw);
                    folded = makeArrayRead(regSym, clamped, elemWidth);
                }
                else
                {
                    // const/generic pad: idx < N ? arr[idx] : pad
                    const ValueId directRead = makeArrayRead(regSym, index, elemWidth);
                    const ValueId limitConst =
                        makeConst(static_cast<uint64_t>(info->elemCount), pw);
                    const ValueId ltResult =
                        graph_.createValue(graph_.makeInternalValSym(), 1, false);
                    const OperationId lt = graph_.createOperation(::wolvrix::lib::dialect::grh::op::lt,
                                                                  graph_.makeInternalOpSym());
                    graph_.addOperand(lt, index);
                    graph_.addOperand(lt, limitConst);
                    graph_.addResult(lt, ltResult);
                    folded = graph_.createValue(graph_.makeInternalValSym(),
                                                static_cast<int32_t>(elemWidth), false);
                    const OperationId mux = graph_.createOperation(::wolvrix::lib::dialect::grh::op::mux,
                                                                   graph_.makeInternalOpSym());
                    graph_.addOperand(mux, ltResult);
                    graph_.addOperand(mux, directRead);
                    graph_.addOperand(mux, padValue);
                    graph_.addResult(mux, folded);
                }
                ::wolvrix::lib::dialect::grh::replaceAllUsesWithView(graph_, result, folded);
                sweepSeeds_.push_back(id);
                sweepSeeds_.push_back(baseDef);
                return true;
            }

            void foldPadReads()
            {
                std::vector<OperationId> candidates;
                for (const OperationId id : graph_.operations())
                {
                    if (id.valid() && erased_.count(id) == 0 &&
                        graph_.opKind(id) == ::wolvrix::lib::dialect::grh::op::sliceArray)
                    {
                        candidates.push_back(id);
                    }
                }
                for (const OperationId id : candidates)
                {
                    if (erased_.count(id) != 0)
                    {
                        continue;
                    }
                    const auto operands = graph_.opOperands(id);
                    const auto results = graph_.opResults(id);
                    if (operands.size() != 2 || results.size() != 1)
                    {
                        continue;
                    }
                    const ValueId result = results[0];
                    if (graph_.valueIsOutput(result) || graph_.valueIsInout(result) ||
                        !graph_.valueShape(result).empty())
                    {
                        continue;
                    }
                    const int64_t elemWidth = graph_.valueWidth(result);
                    if (elemWidth <= 0)
                    {
                        continue;
                    }
                    ValueId index = strip(operands[1]);
                    if (graph_.valueSigned(index) || !graph_.valueShape(index).empty())
                    {
                        continue;
                    }
                    const ValueId base = strip(operands[0]);
                    const OperationId baseDef = defOf(base);
                    if (!baseDef.valid())
                    {
                        continue;
                    }
                    if (graph_.opKind(baseDef) == ::wolvrix::lib::dialect::grh::op::registerReadPort)
                    {
                        // dynamic read directly on a whole-register read
                        const auto attr = findAttr(graph_, baseDef, "regSymbol");
                        if (!attr)
                        {
                            continue;
                        }
                        const auto sym = attr->get<std::string>();
                        if (!sym)
                        {
                            continue;
                        }
                        const RegisterInfo *info = findRegister(*sym);
                        if (!info || info->elemWidth != elemWidth)
                        {
                            continue;
                        }
                        const std::string symbol(*sym);
                        const ValueId read = makeArrayRead(symbol, index, elemWidth);
                        ::wolvrix::lib::dialect::grh::replaceAllUsesWithView(graph_, result, read);
                        sweepSeeds_.push_back(id);
                        ++padReadsFolded_;
                        continue;
                    }
                    if (graph_.opKind(baseDef) != ::wolvrix::lib::dialect::grh::op::concat)
                    {
                        continue;
                    }
                    const auto concatOperands = graph_.opOperands(baseDef);
                    const int64_t concatInputs = static_cast<int64_t>(concatOperands.size());
                    if (concatInputs < 2)
                    {
                        continue;
                    }
                    // element map: concat input 0 is the highest element
                    std::vector<int64_t> elementMap(static_cast<std::size_t>(concatInputs), -1);
                    std::vector<ValueId> constMap(static_cast<std::size_t>(concatInputs));
                    std::string regSym;
                    const RegisterInfo *info = nullptr;
                    bool ok = true;
                    for (int64_t j = 0; j < concatInputs; ++j)
                    {
                        const int64_t element = concatInputs - 1 - j;
                        ValueId constVal;
                        const int64_t source = traceElementSource(
                            concatOperands[static_cast<std::size_t>(j)], elemWidth,
                            regSym, info, constVal);
                        if (source == -1)
                        {
                            ok = false;
                            break;
                        }
                        elementMap[static_cast<std::size_t>(element)] = source;
                        constMap[static_cast<std::size_t>(element)] = constVal;
                    }
                    if (!ok || !info)
                    {
                        // stage-07.1: element-width mapping failed — the
                        // concat may be the array-width pad form produced by
                        // field-wise ingest (pad runs + whole-array read).
                        if (tryFoldArrayPadConcat(id, result, index, baseDef, elemWidth))
                        {
                            ++padReadsFolded_;
                        }
                        continue;
                    }
                    const int64_t elemCount = info->elemCount;
                    auto samePad = [&](int64_t from) -> std::optional<int64_t>
                    {
                        // all entries [from, concatInputs) identical?
                        const int64_t firstElem = elementMap[static_cast<std::size_t>(from)];
                        const ValueId firstConst = constMap[static_cast<std::size_t>(from)];
                        for (int64_t k = from + 1; k < concatInputs; ++k)
                        {
                            const int64_t elem = elementMap[static_cast<std::size_t>(k)];
                            const ValueId cst = constMap[static_cast<std::size_t>(k)];
                            if (firstElem == -2)
                            {
                                if (elem != -2 || !sameValue(cst, firstConst, 2))
                                {
                                    return std::nullopt;
                                }
                            }
                            else if (elem != firstElem)
                            {
                                return std::nullopt;
                            }
                        }
                        return firstElem;
                    };
                    // identity map: concat == whole array reassembled
                    if (concatInputs == elemCount)
                    {
                        bool identity = true;
                        for (int64_t k = 0; k < concatInputs; ++k)
                        {
                            if (elementMap[static_cast<std::size_t>(k)] != k)
                            {
                                identity = false;
                                break;
                            }
                        }
                        if (!identity)
                        {
                            continue;
                        }
                        const ValueId read = makeArrayRead(regSym, index, elemWidth);
                        ::wolvrix::lib::dialect::grh::replaceAllUsesWithView(graph_, result, read);
                        sweepSeeds_.push_back(id);
                        sweepSeeds_.push_back(baseDef);
                        ++padReadsFolded_;
                        continue;
                    }
                    if (concatInputs <= elemCount)
                    {
                        continue;
                    }
                    // padded: identity on [0, N), uniform pad on [N, M)
                    bool padOk = true;
                    for (int64_t k = 0; k < elemCount; ++k)
                    {
                        if (elementMap[static_cast<std::size_t>(k)] != k)
                        {
                            padOk = false;
                            break;
                        }
                    }
                    if (!padOk)
                    {
                        continue;
                    }
                    const auto padSource = samePad(elemCount);
                    if (!padSource)
                    {
                        continue;
                    }
                    const int64_t pw = graph_.valueWidth(index);
                    if (pw <= 0 || pw > 62)
                    {
                        continue;
                    }
                    ValueId folded;
                    if (*padSource == -2)
                    {
                        // zero/const pad: data-side mux  idx < N ? arr[idx] : padConst
                        const ValueId directRead = makeArrayRead(regSym, index, elemWidth);
                        const ValueId limitConst = makeConst(static_cast<uint64_t>(elemCount), pw);
                        const ValueId ltResult = graph_.createValue(
                            graph_.makeInternalValSym(), 1, false);
                        const OperationId lt = graph_.createOperation(::wolvrix::lib::dialect::grh::op::lt,
                                                                      graph_.makeInternalOpSym());
                        graph_.addOperand(lt, index);
                        graph_.addOperand(lt, limitConst);
                        graph_.addResult(lt, ltResult);
                        folded = graph_.createValue(graph_.makeInternalValSym(),
                                                    static_cast<int32_t>(elemWidth), false);
                        const OperationId mux = graph_.createOperation(::wolvrix::lib::dialect::grh::op::mux,
                                                                       graph_.makeInternalOpSym());
                        graph_.addOperand(mux, ltResult);
                        graph_.addOperand(mux, directRead);
                        graph_.addOperand(mux, constMap[static_cast<std::size_t>(elemCount)]);
                        graph_.addResult(mux, folded);
                    }
                    else
                    {
                        // element pad: index clamp  arr[idx < N ? idx : padElem]
                        const ValueId clamped = makeIndexClamp(index, elemCount, *padSource, pw);
                        folded = makeArrayRead(regSym, clamped, elemWidth);
                    }
                    ::wolvrix::lib::dialect::grh::replaceAllUsesWithView(graph_, result, folded);
                    sweepSeeds_.push_back(id);
                    sweepSeeds_.push_back(baseDef);
                    ++padReadsFolded_;
                }
            }

            // ---- dead cone sweep ----

            void sweepDead()
            {
                ingest::node::DeadRootBatch deadRoots(graph_);
                // The fold rewires/orphans whole cones (e.g. a padded concat
                // built per field where only one field is read); one full scan
                // seeds every already-dead pure-comb op so the worklist sweep
                // collects them all. Runs after xmr-resolve, so no cross-module
                // reference can point into these wires. No visited set: an op
                // must be recheckable — its results may lose their last user
                // only after a later erasure in this same sweep.
                std::vector<OperationId> worklist = sweepSeeds_;
                for (const OperationId id : graph_.operations())
                {
                    if (id.valid() && erased_.count(id) == 0 &&
                        isSweepableKind(graph_.opKind(id)))
                    {
                        worklist.push_back(id);
                    }
                }
                while (!worklist.empty())
                {
                    const OperationId id = worklist.back();
                    worklist.pop_back();
                    if (!id.valid() || erased_.count(id) != 0)
                    {
                        continue;
                    }
                    const OperationKind kind = graph_.opKind(id);
                    if (!isSweepableKind(kind))
                    {
                        continue;
                    }
                    const auto resultSpan = graph_.opResults(id);
                    if (resultSpan.empty())
                    {
                        continue;
                    }
                    bool dead = true;
                    for (const ValueId result : resultSpan)
                    {
                        if (!graph_.valueUsers(result).empty() ||
                            graph_.valueIsInput(result) || graph_.valueIsOutput(result) ||
                            graph_.valueIsInout(result))
                        {
                            dead = false;
                            break;
                        }
                    }
                    if (!dead)
                    {
                        continue;
                    }
                    std::vector<ValueId> results(resultSpan.begin(), resultSpan.end());
                    std::vector<ValueId> operands;
                    {
                        const auto operandSpan = graph_.opOperands(id);
                        operands.assign(operandSpan.begin(), operandSpan.end());
                    }
                    for (const ValueId operand : operands)
                    {
                        const OperationId producer = defOf(operand);
                        if (producer.valid())
                        {
                            worklist.push_back(producer);
                        }
                    }
                    erased_.insert(id);
                    deadRoots.record(id);
                    graph_.eraseOp(id);
                    for (const ValueId result : results)
                    {
                        const SymbolId valueSym = graph_.valueSymbol(result);
                        if (valueSym.valid() && graph_.isDeclaredSymbol(valueSym))
                        {
                            graph_.removeDeclaredSymbol(valueSym);
                        }
                        graph_.eraseValue(result);
                        ++sweptOps_;
                    }
                }
                deadRoots.flush();
            }

            Graph &graph_;
            ::wolvrix::lib::dialect::grh::WriterOrder writerOrder_;
            write_detail::BooleanBuilder booleans_;
            bool guardedWrites_;
            std::unordered_map<std::string, RegisterInfo> regs_;
            std::unordered_set<OperationId, OperationIdHash> erased_;
            std::unordered_set<ValueId, ValueIdHash> foldedTreeResults_;
            std::vector<OperationId> sweepSeeds_;
            int64_t readTreesFolded_ = 0;
            int64_t writeGroupsFolded_ = 0;
            int64_t padReadsFolded_ = 0;
            int64_t sweptOps_ = 0;

        public:
            std::vector<std::string> debugLines;
        };

    } // namespace

    MuxTreeFoldPass::MuxTreeFoldPass(bool guardedWrites)
        : core::Pass("mux-tree-fold", "mux-tree-fold",
               "Fold constant-index mux trees / per-element write decoders / padded-concat "
               "reads back into dynamic array accesses", detail::validateRtlInputWithoutSemanticPartitions), guardedWrites_(guardedWrites)
    {
    }

    core::PassResult MuxTreeFoldPass::run()
    {
        core::PassResult result;
        for (Graph* selected : graphs())
        {
            Graph &graph = *selected;
            Folder folder(graph, guardedWrites_);
            const bool folded = folder.run();
            if (folded)
            {
                result.changed = true;
                logInfo("mux-tree-fold [" + graph.symbol() + "] readTrees=" +
                        std::to_string(folder.readTreesFolded()) +
                        " writeGroups=" + std::to_string(folder.writeGroupsFolded()) +
                        " padReads=" + std::to_string(folder.padReadsFolded()) +
                        " swept=" + std::to_string(folder.sweptOps()));
            }
            for (const std::string &line : folder.debugLines)
            {
                logInfo(line);
            }
        }
        return result;
    }

} // namespace wolvrix::lib::transform
