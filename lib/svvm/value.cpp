#include "runtime.hpp"
#include "slang/util/SmallVector.h"

namespace wolvrix::svvm::runtime {
static logic_t wildcardEqual(const SVInt& lhs, const SVInt& rhs) {
    // A known differing bit decides the result even if another bit is X.
    if (lhs.hasUnknown() && !caseXWildcardEqual(lhs, rhs)) return logic_t(0);
    return condWildcardEqual(lhs, rhs);
}

// Set membership uses one-sided wildcards. An unknown comparison can
// still be overridden by a later definite match.
static logic_t matchMember(const V& value, const V& item) {
    if (item.isContainer()) {
        logic_t result(0);
        for (const auto& element : item) {
            result = result | matchMember(value, element);
            if (result) break;
        }
        return result;
    }
    if (value.isInteger() && item.isInteger()) return wildcardEqual(value.integer(), item.integer());
    return logic_t(value == item);
}

logic_t Runtime::matchInside(const V& value, const E& choice, Env f) {
    if (choice.kind != K::ValueRange) return matchMember(value, eval(choice, f));
    const auto& range = choice.as<ValueRangeExpression>();
    if (range.rangeKind != ValueRangeKind::Simple)
        fail(choice.sourceRange.start(), "inside tolerance range");
    const auto bound = [&](const E& expr, bool lower) {
        if (expr.unwrapImplicitConversions().kind == K::UnboundedLiteral) return logic_t(1);
        const auto limit = eval(expr, f);
        if (value.isInteger() && limit.isInteger())
            return lower ? value.integer() >= limit.integer() : value.integer() <= limit.integer();
        return logic_t(lower ? value >= limit : value <= limit);
    };
    const auto low = bound(range.left(), true);
    return low & bound(range.right(), false);
}

V Runtime::initial(const Type& type) {
    if (type.isClass() || type.isCHandle() || type.isVirtualInterface()) return id(0);
    if (type.isEvent()) return id(nextEvent++);
    return type.getDefaultValue();
}

void Runtime::initStatic(const VariableSymbol& var) {
    if (!initialized.insert(&var).second) return;
    if (!globals.contains(&var)) globals[&var] = initial(var.getType());
    if (auto* init = var.getInitializer()) {
        if (verbose) std::cerr << "init " << var.name << " " << site(var.location) << '\n';
        globals[&var] = eval(*init, std::make_shared<Frame>());
    }
}

V& Runtime::slot(const ValueSymbol& v, Env f) {
    if (v.kind == SymbolKind::ModportPort) {
        auto* sym = v.as<ModportPortSymbol>().internalSymbol;
        if (sym && sym->isValue()) return slot(sym->as<ValueSymbol>(), f);
    }
    if (auto it = aliases.find(&v); it != aliases.end()) {
        if (auto* target = ref(*it->second, f)) return *target;
        fail(v.location, "interface port must connect to a variable");
    }
    for (auto q = f; q; q = q->outer) {
        if (auto it = q->refs.find(&v); it != q->refs.end()) return *it->second;
        if (auto it = q->slots.find(&v); it != q->slots.end()) return it->second;
    }
    if (auto it = globals.find(&v); it != globals.end()) return it->second;
    // Inline constraints can refer to a property of the calling sequence.
    if (v.kind == SymbolKind::ClassProperty) {
        for (auto q = f; q; q = q->outer) {
            if (!q->self) continue;
            auto& fields = heap.at(q->self).fields;
            if (auto it = fields.find(&v); it != fields.end()) return it->second;
        }
    }
    if (v.kind == SymbolKind::Variable && v.as<VariableSymbol>().lifetime == VariableLifetime::Static) {
        initStatic(v.as<VariableSymbol>());
        return globals.at(&v);
    }
    fail(v.location, "unbound variable " + std::string(v.name));
}

V* Runtime::ref(const E& e, Env f, bool create) {
    switch (e.kind) {
        case K::NamedValue:
        case K::HierarchicalValue: {
            auto& v = e.as<ValueExpressionBase>();
            if (v.virtualInterface) return interfaceMember(*v.virtualInterface, v.symbol, f);
            if (e.kind == K::HierarchicalValue && xmrs.contains(&v.symbol))
                fail(e.sourceRange.start(), "DUT XMR cannot alias a TB variable: " + v.symbol.getHierarchicalPath());
            return &slot(v.symbol, f);
        }
        case K::Assignment:
            return ref(e.as<AssignmentExpression>().left(), f, create);
        case K::Conversion:
            return ref(e.as<ConversionExpression>().operand(), f, create);
        case K::MemberAccess: {
            auto& m = e.as<MemberAccessExpression>();
            if (m.value().type->isVirtualInterface()) return interfaceMember(m.value(), m.member, f);
            if (m.member.kind == SymbolKind::ClassProperty) {
                if (globals.contains(&m.member)) return &globals.at(&m.member);
                auto obj = integer(eval(m.value(), f));
                if (!obj) fail(e.sourceRange.start(), "null member " + std::string(m.member.name));
                return &heap.at(obj).fields.at(&m.member);
            }
            auto* parent = ref(m.value(), f, create);
            if (!parent || !parent->isUnpacked()) return nullptr;
            return &parent->elements()[m.member.as<FieldSymbol>().fieldIndex];
        }
        case K::ElementSelect: {
            auto& s = e.as<ElementSelectExpression>();
            // Packed elements do not have a slot. Defer evaluating their
            // base (which can itself contain an index) to store.
            if (s.value().type->isIntegral() || s.value().type->isString()) return nullptr;
            auto* base = ref(s.value(), f, create);
            if (!base) return nullptr;
            auto key = base->isQueue() && s.selector().kind == K::UnboundedLiteral
                           ? num(int64_t(base->queue()->size()) - 1)
                           : eval(s.selector(), f);
            if (key.hasUnknown()) return nullptr;
            if (base->isMap()) {
                auto& map = *base->map();
                auto it = map.find(key);
                if (it != map.end()) return &it->second;
                if (!create) return nullptr;
                return &map.emplace(key, initial(*e.type)).first->second;
            }
            auto index = key.integer().as<int32_t>();
            if (!index) return nullptr;
            auto idx = *index;
            if (base->isQueue()) {
                auto& q = *base->queue();
                if (create && idx == int64_t(q.size())) q.push_back(initial(*e.type));
                return size_t(idx) < q.size() ? &q[idx] : nullptr;
            }
            if (base->isUnpacked()) {
                if (s.value().type->hasFixedRange()) {
                    auto declared = s.value().type->getFixedRange();
                    if (!declared.containsPoint(idx)) return nullptr;
                    idx = declared.reverse().translateIndex(idx);
                }
                return size_t(idx) < base->size() ? &base->elements()[idx] : nullptr;
            }
            fail(e.sourceRange.start(), "cannot index " + base->toString());
        }
        default:
            return nullptr;
    }
}

static std::optional<ConstantRange> packedElement(const ElementSelectExpression& s, int32_t index) {
    auto declared = s.value().type->getFixedRange();
    if (!declared.containsPoint(index)) return std::nullopt;
    auto width = int32_t(s.type->getBitWidth());
    auto lsb = declared.translateIndex(index) * width;
    return ConstantRange(lsb + width - 1, lsb);
}

static std::optional<ConstantRange> partRange(Runtime& vm, const RangeSelectExpression& s, Env f) {
    auto declared = s.value().type->getFixedRange();
    auto left = vm.eval(s.left(), f).integer().as<int32_t>();
    auto right = vm.eval(s.right(), f).integer().as<int32_t>();
    if (!left || !right) return std::nullopt;
    ConstantRange range(*left, *right);
    if (s.getSelectionKind() != RangeSelectionKind::Simple) {
        auto indexed = ConstantRange::getIndexedRange(
            *left, *right, declared.isLittleEndian(), s.getSelectionKind() == RangeSelectionKind::IndexedUp);
        if (!indexed) return std::nullopt;
        range = *indexed;
    }
    if (!declared.overlaps(range)) return std::nullopt;
    int32_t width = s.value().type->isPackedArray()
                        ? int32_t(s.value().type->getArrayElementType()->getBitWidth())
                        : 1;
    return ConstantRange(declared.translateIndex(range.left) * width + width - 1,
                         declared.translateIndex(range.right) * width);
}

static bool isUnpackedElement(const E& e) {
    return e.kind == K::ElementSelect && e.as<ElementSelectExpression>().value().type->isUnpackedArray();
}

V Runtime::accessXmr(const ValueSymbol& sym, SourceLocation loc, const V* write) {
    auto& probe = xmrs.at(&sym);
    auto* dut = probe.model;
    if (!dut) fail(loc, "unbound DUT XMR " + sym.getHierarchicalPath());
    const auto width = sym.getType().getBitWidth();
    SmallVector<uint64_t, 4> words;
    words.resize((width + 63) / 64);
    if (write) {
        auto bits = write->convertToInt(width, false, true);
        if (bits.hasUnknown()) fail(loc, "X/Z deposit on two-state DUT XMR " + sym.getHierarchicalPath());
        std::copy_n(bits.integer().getRawPtr(), words.size(), words.begin());
    }
    if (!modelXmr.at(probe.module)(dut->instance.get(), probe.index, words.data(), words.size(), write != nullptr))
        fail(loc, std::string(write ? "DUT XMR is not writable: " : "cannot read DUT XMR: ") +
                  sym.getHierarchicalPath());
    if (write) {
        dut->resample = true;
        return {};
    }
    return SVInt(width, std::as_bytes(std::span(words)), sym.getType().isSigned());
}

void Runtime::store(const E& e, Env f, V v) {
    if (!xmrs.empty()) {
        const E* base = &e;
        if (e.kind == K::ElementSelect) base = &e.as<ElementSelectExpression>().value();
        if (e.kind == K::RangeSelect) base = &e.as<RangeSelectExpression>().value();
        auto* target = base->as_if<HierarchicalValueExpression>();
        if (target && xmrs.contains(&target->symbol)) {
            auto loc = e.sourceRange.start();
            if (base != &e) {
                std::optional<ConstantRange> range;
                if (e.kind == K::ElementSelect) {
                    auto& s = e.as<ElementSelectExpression>();
                    if (auto index = eval(s.selector(), f).integer().as<int32_t>()) range = packedElement(s, *index);
                } else range = partRange(*this, e.as<RangeSelectExpression>(), f);
                if (!range) return;
                auto old = accessXmr(target->symbol, loc);
                old.integer().set(range->left, range->right, v.integer());
                v = std::move(old);
            }
            accessXmr(target->symbol, loc, &v);
            return;
        }
    }
    if (e.kind == K::Concatenation && e.type->isIntegral() && v.isInteger()) {
        auto high = e.type->getBitWidth();
        for (auto* part : e.as<ConcatenationExpression>().operands()) {
            auto width = part->type->getBitWidth();
            auto bits = v.integer().slice(high - 1, high - width);
            store(*part, f, V(std::move(bits)).convertToInt(width, part->type->isSigned(),
                                                            part->type->isFourState()));
            high -= width;
        }
        return;
    }
    if (auto* target = ref(e, f)) {
        *target = std::move(v);
        return;
    }
    if (e.kind == K::ElementSelect) {
        auto& s = e.as<ElementSelectExpression>();
        // ref already attempted the access for unpacked arrays. An invalid
        // index has no destination and its expression must not run twice.
        if (isUnpackedElement(e)) return;
        auto* base = ref(s.value(), f);
        auto index = eval(s.selector(), f).integer().as<int32_t>();
        if (!index || (!base && isUnpackedElement(s.value()))) return;
        if (base && base->isInteger()) {
            if (auto r = packedElement(s, *index)) base->integer().set(r->left, r->right, v.integer());
            return;
        }
        if (base && base->isString()) {
            if (size_t(*index) < base->str().size()) base->str()[*index] = char(integer(v));
            return;
        }
    }
    if (e.kind == K::RangeSelect) {
        auto& s = e.as<RangeSelectExpression>();
        auto* base = ref(s.value(), f);
        if (!base && isUnpackedElement(s.value())) return;
        if (base && base->isInteger()) {
            if (auto r = partRange(*this, s, f)) base->integer().set(r->left, r->right, v.integer());
            return;
        }
    }
    fail(e.sourceRange.start(), "invalid target " + std::string(toString(e.kind)));
}

V Runtime::eval(const E& e, Env f) {
    auto loc = e.sourceRange.start();
    tick(loc);
    auto get = [&](const E& x) { return eval(x, f); };
    auto select = [&](const SVInt& base, int32_t high, int32_t low) {
        auto bits = base.slice(high, low);
        bits.setSigned(e.type->isSigned());
        return bits;
    };
    switch (e.kind) {
        case K::IntegerLiteral:
            return e.as<IntegerLiteral>().getValue();
        case K::UnbasedUnsizedIntegerLiteral:
            return e.as<UnbasedUnsizedIntegerLiteral>().getValue();
        case K::RealLiteral:
            return real_t(e.as<RealLiteral>().getValue());
        case K::TimeLiteral:
            return real_t(e.as<TimeLiteral>().getValue());
        case K::StringLiteral:
            return e.as<StringLiteral>().getIntValue();
        case K::NullLiteral:
            return id(0);
        case K::ArbitrarySymbol: {
            auto& sym = *e.as<ArbitrarySymbolExpression>().symbol;
            if (auto it = interfaceIds.find(&sym); it != interfaceIds.end()) return id(it->second);
            fail(loc, "unbound symbol " + std::string(sym.name));
        }
        case K::EmptyArgument:
            return V{};
        case K::NamedValue: {
            auto& sym = e.as<NamedValueExpression>().symbol;
            if (sym.kind == SymbolKind::Parameter) return sym.as<ParameterSymbol>().getValue();
            if (sym.kind == SymbolKind::EnumValue) return sym.as<EnumValueSymbol>().getValue();
            if (sym.name == "this" || sym.name == "super") return id(f->self);
            return *ref(e, f);
        }
        case K::HierarchicalValue: {
            const auto& sym = e.as<HierarchicalValueExpression>().symbol;
            if (sym.kind == SymbolKind::Parameter) return sym.as<ParameterSymbol>().getValue();
            if (xmrs.contains(&sym)) {
                if (auto it = f->slots.find(&sym); it != f->slots.end()) return it->second;
                return accessXmr(sym, loc);
            }
            return *ref(e, f);
        }
        case K::MemberAccess: {
            auto& m = e.as<MemberAccessExpression>();
            if (m.member.kind == SymbolKind::Field && m.value().type->isIntegral()) {
                auto offset = m.member.as<FieldSymbol>().bitOffset;
                return select(get(m.value()).integer(), offset + e.type->getBitWidth() - 1, offset);
            }
            if (auto* p = ref(e, f, false)) return *p;
            fail(loc, "unavailable member " + std::string(m.member.name));
        }
        case K::ElementSelect: {
            auto& s = e.as<ElementSelectExpression>();
            if (s.value().type->isString() || s.value().type->isIntegral()) {
                auto base = get(s.value());
                auto index = get(s.selector()).integer().as<int32_t>();
                if (!index) return initial(*e.type);
                if (base.isString())
                    return SVInt(8, size_t(*index) < base.str().size() ? uint8_t(base.str()[*index]) : 0, false);
                auto r = packedElement(s, *index);
                if (!r) return initial(*e.type);
                return select(base.integer(), r->left, r->right);
            }
            if (auto* p = ref(e, f, false)) return *p;
            return initial(*e.type);
        }
        case K::RangeSelect: {
            auto& s = e.as<RangeSelectExpression>();
            auto base = get(s.value());
            auto r = partRange(*this, s, f);
            if (!r) return initial(*e.type);
            return select(base.integer(), r->left, r->right);
        }
        case K::Conversion: {
            auto& conv = e.as<ConversionExpression>();
            auto v = get(conv.operand());
            if (e.type->isString() && conv.operand().kind == K::StringLiteral)
                return std::string(conv.operand().as<StringLiteral>().getValue());
            if (e.type->isString()) return str(v);
            if (e.type->isIntegral()) {
                if (v.isString()) {
                    std::vector<SVInt> bytes;
                    for (auto ch : v.str())
                        bytes.emplace_back(8, uint8_t(ch), false);
                    v = bytes.empty() ? num(0) : V(SVInt::concat(bytes));
                }
                if (v.isInteger() || v.isReal())
                    return v.convertToInt(e.type->getBitWidth(), e.type->isSigned(), e.type->isFourState());
            }
            if (e.type->isFloating()) return v.convertToReal();
            return v;
        }
        case K::LValueReference:
            return f->lhs;
        case K::Assignment: {
            auto& a = e.as<AssignmentExpression>();
            if (a.timingControl) fail(loc, "assignment with delay");
            if (a.op) f->lhs = get(a.left());
            auto v = get(a.right());
            if (a.isNonBlocking()) {
                auto* target = a.left().getSymbolReference();
                if (target && target->kind == SymbolKind::ClockVar)
                    driveClock(clocks.at(ref(a.left(), f)), v);
                else
                    nba.push_back([this, &a, f, v] { store(a.left(), f, v); });
            } else
                store(a.left(), f, v);
            return v;
        }
        case K::UnaryOp: {
            auto& u = e.as<UnaryExpression>();
            auto v = get(u.operand());
            using U = UnaryOperator;
            switch (u.op) {
                case U::LogicalNot:
                    return v.isInteger() ? V(SVInt(!v.integer())) : flag(!v.isTrue());
                case U::BitwiseXor:
                    return SVInt(v.integer().reductionXor());
                case U::BitwiseAnd:
                    return SVInt(v.integer().reductionAnd());
                case U::BitwiseOr:
                    return SVInt(v.integer().reductionOr());
                case U::Plus:
                    return v;
                case U::Minus:
                    return -v.integer();
                case U::BitwiseNot:
                    return ~v.integer();
                case U::Postincrement:
                case U::Preincrement:
                case U::Postdecrement:
                case U::Predecrement: {
                    auto next = v;
                    if (u.op == U::Postincrement || u.op == U::Preincrement)
                        ++next.integer();
                    else
                        --next.integer();
                    store(u.operand(), f, next);
                    return u.op == U::Preincrement || u.op == U::Predecrement ? next : v;
                }
                default:
                    fail(loc, "unary " + std::string(toString(u.op)));
            }
        }
        case K::BinaryOp: {
            auto& b = e.as<BinaryExpression>();
            auto l = get(b.left());
            if (b.op == BinaryOperator::LogicalAnd && l.isFalse()) return flag(false);
            if (b.op == BinaryOperator::LogicalOr && l.isTrue()) return flag(true);
            auto r = get(b.right());
            if ((b.op == BinaryOperator::WildcardEquality || b.op == BinaryOperator::WildcardInequality) &&
                l.isInteger() && r.isInteger()) {
                auto equal = wildcardEqual(l.integer(), r.integer());
                return SVInt(b.op == BinaryOperator::WildcardEquality ? equal : !equal);
            }
            auto v = OpInfo::eval(b.op, l, r);
            if (!v)
                fail(loc, "binary " + std::string(toString(b.op)) + " on " + l.toString() + " and " +
                              r.toString());
            return v;
        }
        case K::ConditionalOp: {
            auto& c = e.as<ConditionalExpression>();
            for (auto& cond : c.conditions) {
                auto test = get(*cond.expr);
                if (test.isTrue()) continue;
                if (!test.hasUnknown() || !e.type->isIntegral()) return get(c.right());
                auto left = get(c.left());
                auto right = get(c.right());
                auto value = SVInt::conditional(test.integer(), left.integer(), right.integer());
                // Slang's equal-operand shortcut preserves Z. Merge
                // even Z/Z to X for an ambiguous condition.
                if (value.hasUnknown()) value |= SVInt(value.getBitWidth(), 0, value.isSigned());
                return value;
            }
            return get(c.left());
        }
        case K::Inside: {
            auto& in = e.as<InsideExpression>();
            auto v = get(in.left());
            logic_t result(0);
            for (auto* item : in.rangeList()) {
                result = result | matchInside(v, *item, f);
                if (result) break;
            }
            return SVInt(result);
        }
        case K::Streaming: {
            auto& stream = e.as<StreamingConcatenationExpression>();
            if (stream.getSliceSize()) fail(loc, "reversed stream");
            std::string result;
            for (auto& item : stream.streams()) {
                if (item.withExpr) fail(loc, "stream with selection");
                auto v = get(*item.operand);
                if (v.isQueue()) {
                    for (auto& elem : *v.queue())
                        result += str(elem);
                } else
                    result += str(v);
            }
            return result;
        }
        case K::Concatenation: {
            std::string text;
            std::vector<SVInt> bits;
            SVQueue q;
            for (auto* op : e.as<ConcatenationExpression>().operands()) {
                auto val = get(*op);
                if (e.type->isString())
                    text += str(val);
                else if (e.type->isQueue()) {
                    if (val.isQueue())
                        q.insert(q.end(), val.queue()->begin(), val.queue()->end());
                    else
                        q.push_back(val);
                } else
                    bits.emplace_back(val.integer());
            }
            if (e.type->isString()) return text;
            if (e.type->isQueue()) return q;
            return SVInt::concat(bits);
        }
        case K::Replication: {
            auto& r = e.as<ReplicationExpression>();
            auto v = get(r.concat());
            auto n = get(r.count());
            if (v.isString()) {
                std::string result;
                for (auto i = integer(n); i > 0; --i)
                    result += v.str();
                return result;
            }
            return v.integer().replicate(n.integer());
        }
        case K::SimpleAssignmentPattern:
        case K::StructuredAssignmentPattern: {
            V::Elements elements;
            for (auto* item : static_cast<const AssignmentPatternExpressionBase&>(e).elements())
                elements.emplace_back(get(*item));
            if (e.type->isQueue()) return SVQueue(elements.begin(), elements.end());
            return elements;
        }
        case K::NewArray: {
            auto& n = e.as<NewArrayExpression>();
            auto count = integer(get(n.sizeExpr()));
            if (count < 0 || count > 10000000) fail(loc, "invalid dynamic array size");
            V::Elements result;
            if (n.initExpr()) {
                auto src = get(*n.initExpr());
                result.assign(src.elements().begin(), src.elements().end());
            }
            result.resize(count, initial(*e.type->getArrayElementType()));
            return result;
        }
        case K::NewCovergroup:
            return constructCoverage(e, f);
        case K::NewClass:
            return construct(e.as<NewClassExpression>(), f);
        case K::Call:
            return invoke(e.as<CallExpression>(), f);
        default:
            fail(loc, "unsupported expression " + std::string(toString(e.kind)));
    }
}
} // namespace wolvrix::svvm::runtime
