#include "runtime.hpp"

namespace wolvrix::svvm::runtime {
void Runtime::randomizeResidualX() {
    // Preserve X on whole driven signals, including full-width ranges.
    // A partial packed connection or unpacked element leaves the declaration
    // eligible for residual X filling, including X in the selected bits.
    std::unordered_set<const Symbol*> driven;
    auto markDriven = [&](const E& target) {
        const auto width = target.type->getBitWidth();
        auto* symbol = target.getSymbolReference();
        while (symbol && symbol->isValue()) {
            const auto& type = symbol->as<ValueSymbol>().getType();
            if (!type.isIntegral() || type.getBitWidth() != width || !driven.insert(symbol).second)
                break;
            // Follow testbench ports to the actual storage without evaluating selectors.
            auto it = aliases.find(symbol);
            if (it == aliases.end()) break;
            symbol = it->second->getSymbolReference();
        }
    };
    for (auto* assign : continuous)
        markDriven(assign->left());
    for (const auto& dut : bound) {
        for (size_t i = 0; i < dut.ports.size(); ++i) {
            if (dut.api->ports[i].output)
                markDriven(*dut.ports[i]);
        }
    }
    for (const auto& [symbol, value] : globals) {
        if (symbol->kind == SymbolKind::Variable && !driven.contains(symbol) &&
            (!value.isInteger() || value.hasUnknown()))
            randomizeInitial(symbol->as<VariableSymbol>());
    }
}

void Runtime::randomizeInitial(const VariableSymbol& var) {
    if (var.kind != SymbolKind::Variable || aliases.contains(&var) ||
        (!randomizeInitialX && var.getInitializer()))
        return;
    auto* scope = var.getParentScope();
    while (scope && (scope->asSymbol().kind == SymbolKind::GenerateBlock ||
                     scope->asSymbol().kind == SymbolKind::GenerateBlockArray))
        scope = scope->asSymbol().getParentScope();
    if (!scope || scope->asSymbol().kind != SymbolKind::InstanceBody) return;
    auto* inst = scope->asSymbol().as<InstanceBodySymbol>().parentInstance;
    if (!inst || (!inst->isModule() && !inst->isInterface())) return;

    const auto* leaf = &var.getType().getCanonicalType();
    while (leaf->kind == SymbolKind::FixedSizeUnpackedArrayType)
        leaf = &leaf->as<FixedSizeUnpackedArrayType>().elementType.getCanonicalType();
    if (!leaf->isIntegral() || !leaf->isFourState()) return;

    // Match GRHSIM's per-declaration stream without touching $urandom or replay.
    uint64_t state = UINT64_C(14695981039346656037);
    for (const unsigned char c : var.getHierarchicalPath())
        state = (state ^ c) * UINT64_C(1099511628211);
    state ^= *initSeed;
    auto nextWord = [&] {
        auto word = (state += 0x9e3779b97f4a7c15ULL);
        word = (word ^ (word >> 30)) * 0xbf58476d1ce4e5b9ULL;
        word = (word ^ (word >> 27)) * 0x94d049bb133111ebULL;
        return word ^ (word >> 31);
    };
    const auto width = leaf->getBitWidth();
    std::vector<uint64_t> words;
    if (width > 64) words.resize((width + 63) / 64);
    std::vector<logic_t> digits;
    auto fill = [&](auto& self, V& value) -> void {
        if (value.isUnpacked()) {
            for (auto& element : value.elements())
                self(self, element);
            return;
        }
        // Advance the same number of words per row regardless of the X mask.
        uint64_t small = 0;
        if (width <= 64)
            small = nextWord();
        else
            std::ranges::generate(words, nextWord);
        if (randomizeInitialX) {
            const auto& bits = value.integer();
            const auto count = bits.countXs();
            if (!count) return;
            if (count != width) {
                digits.resize(width);
                bool hasZ = false;
                for (bitwidth_t i = 0; i < width; ++i) {
                    auto bit = bits[i];
                    if (exactlyEqual(bit, logic_t::x)) {
                        const auto word = width <= 64 ? small : words[i / 64];
                        bit = logic_t((word >> (i % 64)) & 1);
                    }
                    hasZ |= exactlyEqual(bit, logic_t::z);
                    digits[width - 1 - i] = bit;
                }
                value = SVInt::fromDigits(width, LiteralBase::Binary, leaf->isSigned(), hasZ, digits);
                return;
            }
        }
        value = width <= 64 ? SVInt(width, small, leaf->isSigned())
                            : SVInt(width, std::as_bytes(std::span(words)), leaf->isSigned());
    };
    fill(fill, globals.at(&var));
}

std::mt19937& Runtime::generator(uint64_t receiver) {
    auto& obj = heap.at(receiver);
    if (!obj.rng) obj.rng = std::make_unique<std::mt19937>(random());
    return *obj.rng;
}

bool Runtime::inside(const V& value, const E& choice, Env f) {
    if (choice.kind == K::ValueRange) {
        return bool(matchInside(value, choice, f));
    }
    auto rhs = eval(choice, f);
    if (rhs.isUnpacked()) return std::ranges::find(rhs.elements(), value) != rhs.elements().end();
    if (rhs.isQueue()) return std::ranges::find(*rhs.queue(), value) != rhs.queue()->end();
    return value == rhs;
}

double Runtime::weight(const Constraint& node, Env f, SourceLocation loc) {
    switch (node.kind) {
        case ConstraintKind::List: {
            double product = 1;
            for (auto* item : node.as<ConstraintList>().list) {
                product *= weight(*item, f, loc);
                if (!product) break;
            }
            return product;
        }
        case ConstraintKind::Conditional: {
            auto& cond = node.as<ConditionalConstraint>();
            if (eval(cond.predicate, f).isTrue()) return weight(cond.ifBody, f, loc);
            return cond.elseBody ? weight(*cond.elseBody, f, loc) : 1;
        }
        case ConstraintKind::Implication: {
            auto& cond = node.as<ImplicationConstraint>();
            return eval(cond.predicate, f).isTrue() ? weight(cond.body, f, loc) : 1;
        }
        case ConstraintKind::Expression: {
            auto& rule = node.as<ExpressionConstraint>();
            auto& e = rule.expr;
            if (rule.isSoft) fail(loc, "soft constraints are unsupported");
            if (e.kind != K::Dist) return eval(e, f).isTrue() ? 1 : 0;
            auto& dist = e.as<DistExpression>();
            if (dist.defaultWeight()) fail(loc, "default distribution weight");
            auto value = eval(dist.left(), f);
            double total = 0;
            for (auto& item : dist.items()) {
                // Slang widens the entire dist list to accommodate integer
                // range bounds. Fill literals still refer to the field width.
                auto& base = item.value.unwrapImplicitConversions();
                if (base.kind == K::UnbasedUnsizedIntegerLiteral) {
                    auto width = dist.left().unwrapImplicitConversions().type->getBitWidth();
                    auto rhs = eval(item.value, f).convertToInt(width, false, true);
                    if (value.convertToInt(width, false, true) != rhs) continue;
                } else if (!inside(value, item.value, f)) continue;
                double w = item.weight ? integer(eval(*item.weight->expr, f)) : 1;
                if (w < 0) fail(loc, "negative distribution weight");
                if (item.weight && item.weight->kind == DistExpression::DistWeight::PerRange &&
                    item.value.kind == K::ValueRange) {
                    auto& r = item.value.as<ValueRangeExpression>();
                    w /= 1.0 + integer(eval(r.right(), f)) - integer(eval(r.left(), f));
                }
                total += w;
            }
            return total;
        }
        default:
            fail(loc, "unsupported constraint " + std::string(toString(node.kind)));
    }
}

namespace {
// Reduce only unconditional, order-preserving comparisons against constants.
// All candidates are still checked against every active constraint.
struct Domain {
    const ClassPropertySymbol* var;
    Env owner;
    V* slot;
    int64_t lo, hi;
    std::vector<uint64_t> literals;

    uint64_t size() const {
        if (!literals.empty()) return literals.size();
        return lo > hi ? 0 : uint64_t(hi - lo) + 1;
    }

    uint64_t value(uint64_t index) const {
        return literals.empty() ? uint64_t(lo) + index : literals[index];
    }
};

bool narrow(Runtime& vm, std::vector<Domain>& domains, const E& e, Env f) {
    if (e.kind == K::BinaryOp && e.as<BinaryExpression>().op == BinaryOperator::LogicalAnd) {
        auto& b = e.as<BinaryExpression>();
        bool left = narrow(vm, domains, b.left(), f);
        return narrow(vm, domains, b.right(), f) && left;
    }
    return std::ranges::any_of(domains, [&](Domain& d) {
        if (d.owner != f || !d.literals.empty()) return false;
        using Op = BinaryOperator;
        auto matches = [&](const E& x) {
            auto& base = x.unwrapImplicitConversions();
            if (x.type->isSigned() != d.var->getType().isSigned() ||
                x.type->getBitWidth() < d.var->getType().getBitWidth() || base.getSymbolReference() != d.var)
                return false;
            if (base.kind == K::NamedValue) return true;
            if (base.kind != K::MemberAccess) return false;
            auto& obj = base.as<MemberAccessExpression>().value();
            return obj.kind == K::NamedValue && integer(vm.eval(obj, f)) == int64_t(f->self);
        };
        auto bound = [&](const E& x, Op op) {
            auto& base = x.unwrapImplicitConversions();
            if (base.kind == K::UnboundedLiteral) return true;
            if (!x.type->isIntegral() || x.type->getBitWidth() > 32) return false;
            auto* sym = base.getSymbolReference();
            bool negative = base.kind == K::UnaryOp && base.as<UnaryExpression>().op == UnaryOperator::Minus &&
                            base.as<UnaryExpression>().operand().unwrapImplicitConversions().kind == K::IntegerLiteral;
            if (base.kind != K::IntegerLiteral && !negative &&
                !(base.kind == K::NamedValue && sym->kind == SymbolKind::Parameter))
                return false;
            auto v = vm.eval(x, f);
            if (v.hasUnknown()) return false;
            auto n = integer(v);
            if (op == Op::Equality || op == Op::GreaterThanEqual) d.lo = std::max(d.lo, n);
            if (op == Op::Equality || op == Op::LessThanEqual) d.hi = std::min(d.hi, n);
            if (op == Op::LessThan) d.hi = std::min(d.hi, n - 1);
            if (op == Op::GreaterThan) d.lo = std::max(d.lo, n + 1);
            return op == Op::Equality || op == Op::GreaterThanEqual || op == Op::LessThanEqual ||
                   op == Op::LessThan || op == Op::GreaterThan;
        };
        if (e.kind == K::BinaryOp) {
            auto& b = e.as<BinaryExpression>();
            return matches(b.left()) && bound(b.right(), b.op);
        }
        if (e.kind != K::Inside) return false;
        auto& in = e.as<InsideExpression>();
        if (!matches(in.left()) || in.rangeList().size() != 1) return false;
        auto& item = *in.rangeList()[0];
        if (item.kind != K::ValueRange) return false;
        auto& r = item.as<ValueRangeExpression>();
        if (r.rangeKind != ValueRangeKind::Simple) return false;
        bool left = bound(r.left(), Op::GreaterThanEqual);
        return bound(r.right(), Op::LessThanEqual) && left;
    });
}

bool narrow(Runtime& vm, std::vector<Domain>& domains, const Constraint& node, Env f) {
    if (node.kind == ConstraintKind::List) {
        bool exact = true;
        for (auto* item : node.as<ConstraintList>().list)
            exact = narrow(vm, domains, *item, f) && exact;
        return exact;
    }
    if (node.kind != ConstraintKind::Expression) return false;
    auto& rule = node.as<ExpressionConstraint>();
    return !rule.isSoft && narrow(vm, domains, rule.expr, f);
}

// A bounded path for one-dimensional, equal-length dynamic arrays. Solve
// size constraints first, then draw independent scalar and element values.
// Reject residual dependencies instead of returning a random false failure.
class ArraySolver {
    Runtime& vm;
    Env env;
    SourceLocation loc;
    std::mt19937& rng;
    std::unordered_map<V*, const Type*> fields;
    std::unordered_map<V*, std::vector<V*>> links;
    std::vector<const Constraint*> elements;
    std::unordered_set<V*> assigned;
    V* root = nullptr;
    int64_t low = 0;
    int64_t high = INT64_MAX;

    V* sizeField(const E& expr) {
        auto* call = expr.unwrapImplicitConversions().as_if<CallExpression>();
        if (!call || call->getSubroutineName() != "size" || call->arguments().size() != 1)
            return nullptr;
        auto* field = vm.ref(*call->arguments()[0], env);
        return fields.contains(field) && fields.at(field)->isDynamicallySizedArray() ? field : nullptr;
    }

    void checkFixed(const E& expr) {
        auto& node = expr.unwrapImplicitConversions();
        if (node.kind == K::BinaryOp) {
            auto& b = node.as<BinaryExpression>();
            checkFixed(b.left());
            checkFixed(b.right());
        } else if (node.kind == K::NamedValue) {
            auto* symbol = node.getSymbolReference();
            if (symbol && symbol->kind == SymbolKind::ClassProperty && fields.contains(vm.ref(node, env)))
                vm.fail(node.sourceRange.start(), "dependent random array constraint");
        } else if (node.kind != K::IntegerLiteral && node.kind != K::UnbasedUnsizedIntegerLiteral) {
            vm.fail(node.sourceRange.start(), "expected fixed array constraint operand");
        }
    }

    int64_t fixed(const E& expr) {
        checkFixed(expr);
        return integer(vm.eval(expr, env));
    }

    void sizes(const Constraint& node) {
        if (node.kind == ConstraintKind::List) {
            for (auto* child : node.as<ConstraintList>().list) sizes(*child);
            return;
        }
        if (node.kind == ConstraintKind::Expression) {
            auto& rule = node.as<ExpressionConstraint>();
            if (rule.isSoft) vm.fail(loc, "soft constraints are unsupported");
            auto& e = rule.expr;
            if (auto* b = e.as_if<BinaryExpression>(); b && b->op == BinaryOperator::Equality) {
                if (auto* field = sizeField(b->left())) {
                    if (auto* other = sizeField(b->right())) {
                        links[field].push_back(other);
                        links[other].push_back(field);
                    } else {
                        auto n = fixed(b->right());
                        root = field;
                        low = std::max(low, n);
                        high = std::min(high, n);
                    }
                    return;
                }
            }
            if (auto* in = e.as_if<InsideExpression>()) {
                if (auto* field = sizeField(in->left()); field && in->rangeList().size() == 1) {
                    auto* range = in->rangeList()[0]->as_if<ValueRangeExpression>();
                    if (!range || range->rangeKind != ValueRangeKind::Simple)
                        vm.fail(loc, "expected a single array size interval");
                    root = field;
                    low = std::max(low, fixed(range->left()));
                    high = std::min(high, fixed(range->right()));
                    return;
                }
            }
        }
        elements.push_back(&node);
    }

    uint64_t draw(const DistExpression& dist, uint64_t max) {
        if (dist.defaultWeight()) vm.fail(loc, "default distribution weight");
        std::vector<std::pair<uint64_t, uint64_t>> ranges;
        std::vector<double> weights;
        for (auto& item : dist.items()) {
            int64_t lo, hi;
            if (auto* range = item.value.as_if<ValueRangeExpression>()) {
                if (range->rangeKind != ValueRangeKind::Simple) vm.fail(loc, "array dist range");
                lo = fixed(range->left());
                hi = fixed(range->right());
            } else {
                lo = hi = fixed(item.value);
                if (item.value.unwrapImplicitConversions().kind == K::UnbasedUnsizedIntegerLiteral)
                    lo = hi = uint64_t(lo) & max;
            }
            if (hi < lo) vm.fail(loc, "reversed array distribution range");
            // Clip wider ranges without redistributing their excluded mass.
            auto count = double(hi) - double(lo) + 1;
            lo = std::max<int64_t>(0, lo);
            hi = std::min<int64_t>(max, hi);
            if (hi < lo) continue;
            double w = item.weight ? fixed(*item.weight->expr) : 1;
            if (w < 0) vm.fail(loc, "negative distribution weight");
            if (!w) continue;
            if (item.weight && item.weight->kind == DistExpression::DistWeight::PerRange)
                w /= count;
            w *= hi - lo + 1;
            weights.push_back(w);
            ranges.emplace_back(lo, hi);
        }
        if (ranges.empty()) vm.fail(loc, "empty array distribution");
        auto [lo, hi] = ranges[std::discrete_distribution<size_t>(weights.begin(), weights.end())(rng)];
        return std::uniform_int_distribution<uint64_t>(lo, hi)(rng);
    }

    bool apply(const Constraint& node) {
        if (node.kind == ConstraintKind::List) {
            for (auto* child : node.as<ConstraintList>().list)
                if (!apply(*child)) return false;
            return true;
        }
        if (node.kind == ConstraintKind::Implication) {
            auto& cond = node.as<ImplicationConstraint>();
            checkFixed(cond.predicate);
            return !vm.eval(cond.predicate, env).isTrue() || apply(cond.body);
        }
        if (node.kind == ConstraintKind::Foreach) {
            auto& loop = node.as<ForeachConstraint>();
            auto* array = vm.ref(loop.arrayRef, env);
            if (!fields.contains(array) || !array->isUnpacked() ||
                loop.loopDims.size() != 1 || !loop.loopDims[0].loopVar)
                vm.fail(loc, "expected one random array dimension");
            auto* index = loop.loopDims[0].loopVar;
            for (size_t i = 0; i < array->size(); ++i) {
                env->slots[index] = num(i);
                if (!apply(loop.body)) return false;
            }
            env->slots.erase(index);
            return true;
        }
        if (node.kind != ConstraintKind::Expression || node.as<ExpressionConstraint>().isSoft)
            vm.fail(loc, "unsupported random array constraint");
        auto& e = node.as<ExpressionConstraint>().expr;
        auto* dist = e.as_if<DistExpression>();
        auto* eq = e.as_if<BinaryExpression>();
        if (!dist && (!eq || eq->op != BinaryOperator::Equality))
            vm.fail(loc, "expected random array equality or distribution");
        auto& lhs = (dist ? dist->left() : eq->left()).unwrapImplicitConversions();
        auto* select = lhs.as_if<ElementSelectExpression>();
        auto& base = select ? select->value() : lhs;
        if (base.kind != K::NamedValue) vm.fail(loc, "expected a direct random field");
        if (!fields.contains(vm.ref(base, env))) {
            checkFixed(e);
            return vm.eval(e, env).isTrue();
        }
        if (select) checkFixed(select->selector());
        auto* dest = vm.ref(lhs, env);
        if (!dest || !dest->isInteger() || !assigned.insert(dest).second)
            vm.fail(loc, "expected an independent random array element");
        auto width = dest->integer().getBitWidth();
        auto max = UINT64_MAX >> (64 - width);
        auto raw = dist ? draw(*dist, max) : uint64_t(fixed(eq->right()));
        if (raw > max) return false;
        *dest = SVInt(width, raw, false);
        return true;
    }

public:
    ArraySolver(Runtime& vm, Env env, SourceLocation loc) :
        vm(vm), env(env), loc(loc), rng(vm.generator(env->self)) {}

    bool solve(const std::vector<Domain>& domains, const std::vector<std::pair<const Constraint*, Env>>& rules) {
        if (vm.replay) vm.fail(loc, "packed replay cannot encode dynamic arrays");
        for (auto& d : domains) {
            auto& t = d.var->getType();
            auto* elem = t.isDynamicallySizedArray() ? t.getArrayElementType() : &t;
            if (!elem || !elem->isIntegral() || elem->isEnum() || elem->isSigned() || elem->getBitWidth() > 32)
                vm.fail(loc, "expected unsigned random array fields up to 32 bits");
            fields[d.slot] = &t;
        }
        for (auto& [rule, owner] : rules) sizes(*rule);
        if (!root || high > 4096) vm.fail(loc, "expected bounded random array size up to 4096");
        std::unordered_set<V*> linked;
        auto visit = [&](auto& self, V* field) -> void {
            if (linked.insert(field).second)
                for (auto* other : links[field]) self(self, other);
        };
        visit(visit, root);
        if (low > high) return false;
        auto n = std::uniform_int_distribution<int64_t>(low, high)(rng);
        for (auto& d : domains) {
            auto& type = d.var->getType();
            if (type.isIntegral()) continue;
            if (!linked.contains(d.slot)) vm.fail(loc, "expected linked random array sizes");
            *d.slot = V::Elements(n, vm.initial(*type.getArrayElementType()));
        }
        for (auto* rule : elements)
            if (!apply(*rule)) return false;
        auto fill = [&](V& value) {
            if (assigned.contains(&value)) return;
            auto width = value.integer().getBitWidth();
            value = SVInt(width, std::uniform_int_distribution<uint32_t>()(rng), false);
        };
        for (auto& d : domains) {
            if (d.slot->isUnpacked()) {
                for (auto& value : d.slot->elements()) fill(value);
            } else fill(*d.slot);
        }
        return true;
    }
};
} // namespace

// Enumerating small integral domains makes failure exact, and samples legal
// assignments in proportion to their weights. Do not treat timeouts or larger
// unsupported domains as proof of unsatisfiability.
V Runtime::randomize(const CallExpression& c, Env caller) {
    auto loc = c.sourceRange.start();
    auto args = c.arguments();
    uint64_t receiver = caller->self;
    if (!args.empty() && args[0]->type->isClass()) {
        receiver = integer(eval(*args[0], caller));
        args = args.subspan(1);
    }
    if (!receiver || !args.empty()) fail(loc, "expected class.randomize() without a variable list");
    auto& obj = heap.at(receiver);
    auto hook = [&](uint64_t id, std::string_view name) {
        auto* cls = heap.at(id).type;
        auto* sym = cls->find(name);
        while (sym && sym->kind == SymbolKind::Subroutine &&
               sym->as<SubroutineSymbol>().flags.has(MethodFlags::BuiltIn)) {
            auto* base = cls->getBaseClass();
            if (!base) return;
            cls = &base->getCanonicalType().as<ClassType>();
            sym = cls->find(name);
        }
        if (sym && sym->kind == SymbolKind::Subroutine) {
            auto& sub = sym->as<SubroutineSymbol>();
            auto env = std::make_shared<Frame>();
            env->self = id;
            env->method = &sub;
            try {
                exec(sub.getBody(), env);
            } catch (const Return&) {
            }
        }
    };
    std::vector<Domain> domains;
    std::vector<std::pair<const Constraint*, Env>> rules;
    std::vector<Env> owners;
    std::unordered_set<uint64_t> visited;
    unsigned bits = 0;
    bool arrays = false;
    V* cyclic = nullptr;
    unsigned cycleShift = 0;
    uint64_t cycleMask = 0;
    // Solve nested rand handles together so cross-object constraints and
    // rollback cover the same set of fields. Shared handles participate once.
    std::function<void(uint64_t)> collect = [&](uint64_t id) {
        if (!id || !visited.insert(id).second) return;
        auto f = std::make_shared<Frame>();
        f->self = id;
        f->outer = caller;
        owners.push_back(f);
        hook(id, "pre_randomize");
        auto& owner = heap.at(id);
        std::unordered_set<std::string_view> names;
        for (auto* cls = owner.type; cls;) {
            for (auto& sym : cls->members()) {
                if (sym.kind == SymbolKind::ClassProperty) {
                    auto& var = sym.as<ClassPropertySymbol>();
                    if (var.randMode == RandMode::None) continue;
                    if (var.lifetime == VariableLifetime::Static)
                        fail(var.location, "unsupported static random variable " + std::string(var.name));
                    auto* field = &owner.fields.at(&var);
                    if (randDisabled.contains(field)) continue;
                    auto& type = var.getType();
                    if (type.isClass() && var.randMode == RandMode::Rand) {
                        collect(integer(*field));
                        continue;
                    }
                    if (type.getCanonicalType().kind == SymbolKind::DynamicArrayType &&
                        var.randMode == RandMode::Rand) {
                        arrays = true;
                        domains.push_back({&var, f, field, 0, 0, {}});
                        continue;
                    }
                    if (!type.isIntegral() || type.getBitWidth() > 64)
                        fail(var.location, "unsupported random variable " + std::string(var.name));
                    if (var.randMode == RandMode::RandC) {
                        if (cyclic || !type.isEnum()) fail(var.location, "expected one randc enum");
                        cyclic = field;
                        cycleShift = bits;
                        cycleMask = UINT64_MAX >> (64 - type.getBitWidth());
                    }
                    bits += type.getBitWidth();
                    if (bits > 64) fail(loc, "random fields exceed 64 packed bits");
                    domains.push_back({&var, f, field, 0, 0, {}});
                } else if (sym.kind == SymbolKind::ConstraintBlock && names.insert(sym.name).second) {
                    if (!owner.disabledConstraints.contains(sym.name))
                        rules.emplace_back(&sym.as<ConstraintBlockSymbol>().getConstraints(), f);
                }
            }
            auto* base = cls->getBaseClass();
            cls = base ? &base->getCanonicalType().as<ClassType>() : nullptr;
        }
    };
    collect(receiver);
    if (c.isSystemCall()) {
        auto& extra = std::get<1>(c.subroutine).extraInfo;
        if (auto* info = std::get_if<CallExpression::RandomizeCallInfo>(&extra))
            if (info->inlineConstraints) rules.emplace_back(info->inlineConstraints, owners.front());
    }
    if (arrays) {
        if (owners.size() != 1 || cyclic) fail(loc, "nested or cyclic random arrays");
        std::vector<V> saved;
        for (auto& d : domains) saved.push_back(*d.slot);
        if (!ArraySolver(*this, owners.front(), loc).solve(domains, rules)) {
            for (size_t i = 0; i < domains.size(); ++i)
                *domains[i].slot = std::move(saved[i]);
            return num(0);
        }
        hook(receiver, "post_randomize");
        return num(1);
    }
    const bool constrained = !rules.empty() || cyclic;
    std::vector<V> original;
    uint64_t combinations = 1;
    constexpr uint64_t limit = 1 << 18;
    for (auto& d : domains) {
        original.push_back(*d.slot);
        auto& type = d.var->getType();
        if (type.isEnum()) {
            auto& enumeration = type.getCanonicalType().as<EnumType>();
            for (auto& item : enumeration.membersOfType<EnumValueSymbol>()) {
                if (!item.getValue().hasUnknown())
                    d.literals.push_back(*item.getValue().integer().getRawPtr());
            }
            if (d.literals.empty()) return num(0);
        } else {
            if (type.getBitWidth() > 32 && constrained)
                fail(loc, "constrained integral field exceeds 32 bits");
            if (!constrained) continue;
            int64_t count = int64_t(1) << type.getBitWidth();
            d.lo = type.isSigned() ? -count / 2 : 0;
            d.hi = d.lo + count - 1;
        }
    }
    bool independent = !cyclic;
    for (auto& [rule, env] : rules)
        independent = narrow(*this, domains, *rule, env) && independent;
    if (constrained) {
        for (auto& d : domains) {
            if (!d.size()) return num(0);
            combinations = d.size() > limit / combinations ? limit + 1 : combinations * d.size();
        }
    }
    if (combinations > limit && !independent) fail(loc, "random domain exceeds 262144 combinations");
    auto assign = [&](uint64_t packed) {
        for (auto& d : domains) {
            auto& type = d.var->getType();
            *d.slot = SVInt(type.getBitWidth(), packed, type.isSigned());
            if (type.getBitWidth() < 64) packed >>= type.getBitWidth();
        }
    };
    auto& rng = generator(receiver);
    uint64_t choice = 0;
    if (!constrained || combinations > limit) {
        unsigned shift = 0;
        for (auto& d : domains) {
            auto width = d.var->getType().getBitWidth();
            auto max = UINT64_MAX >> (64 - width);
            auto raw = !constrained && d.literals.empty()
                           ? std::uniform_int_distribution<uint64_t>(0, max)(rng)
                           : d.value(std::uniform_int_distribution<uint64_t>(0, d.size() - 1)(rng));
            choice |= (raw & max) << shift;
            shift += width;
        }
    } else {
        std::vector<uint64_t> legal;
        std::vector<double> weights;
        for (uint64_t n = 0; n < combinations; ++n) {
            auto index = n;
            uint64_t packed = 0;
            unsigned shift = 0;
            for (auto& d : domains) {
                auto width = d.var->getType().getBitWidth();
                auto raw = d.value(index % d.size());
                index /= d.size();
                packed |= (raw & (UINT64_MAX >> (64 - width))) << shift;
                shift += width;
            }
            assign(packed);
            double score = 1;
            for (auto& [rule, env] : rules) {
                score *= weight(*rule, env, loc);
                if (score == 0) break;
            }
            if (score > 0) {
                legal.push_back(packed);
                weights.push_back(score);
            }
        }
        if (legal.empty()) {
            for (size_t i = 0; i < domains.size(); ++i)
                *domains[i].slot = original[i];
            return num(0);
        }
        if (cyclic) {
            auto& seen = randCycles[cyclic];
            auto used = [&](uint64_t v) { return seen.contains((v >> cycleShift) & cycleMask); };
            if (std::ranges::all_of(legal, used)) seen.clear();
            size_t out = 0;
            for (size_t i = 0; i < legal.size(); ++i) {
                if (used(legal[i])) continue;
                legal[out] = legal[i];
                weights[out++] = weights[i];
            }
            legal.resize(out);
            weights.resize(out);
        }
        choice = legal.at(std::discrete_distribution<size_t>(weights.begin(), weights.end())(rng));
        if (verbose) std::cerr << "legal=" << legal.size() << " ";
        if (replay && !solutions.empty() && std::ranges::find(legal, solutions.front()) == legal.end())
            fail(loc, "illegal replay value");
    }
    if (replay && bits) {
        if (solutions.empty()) fail(loc, "missing replay value");
        choice = solutions.front();
        solutions.pop_front();
        if (bits < 64 && (choice >> bits)) fail(loc, "illegal replay value");
    }
    assign(choice);
    if (combinations > limit) {
        // Independent ranges can be sampled directly. Reject any residual
        // constraint that the sampled tuple does not satisfy.
        for (auto& [rule, env] : rules) {
            if (weight(*rule, env, loc) != 1)
                fail(loc, replay ? "illegal replay value" : "random domain exceeds 262144 combinations");
        }
    }
    if (cyclic) randCycles[cyclic].insert((choice >> cycleShift) & cycleMask);
    if (replay && (!constrained || combinations > limit)) {
        for (auto& d : domains) {
            auto raw = *d.slot->integer().getRawPtr();
            if (!d.literals.empty() && std::ranges::find(d.literals, raw) == d.literals.end())
                fail(loc, "illegal replay value");
        }
    }
    if (verbose) std::cerr << "randomize " << obj.type->name << " " << choice << "\n";
    for (auto it = owners.rbegin(); it != owners.rend(); ++it)
        hook((*it)->self, "post_randomize");
    return num(1);
}
} // namespace wolvrix::svvm::runtime
