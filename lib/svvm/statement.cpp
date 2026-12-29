#include "runtime.hpp"
#include "slang/syntax/AllSyntax.h"
#include "slang/ast/expressions/AssertionExpr.h"
namespace wolvrix::svvm::runtime {
void Runtime::timing(const TimingControl& time, Env f) {
    if (time.kind == TimingControlKind::Delay) {
        delay(ticks(eval(time.as<DelayControl>().expr, f), timeScale(f), time.sourceRange.start()));
    } else if (time.kind == TimingControlKind::OneStepDelay) {
        delay(1);
    } else if (time.kind == TimingControlKind::EventList) {
        std::vector<std::pair<const SignalEventControl*, V>> signals;
        for (auto* item : time.as<EventListControl>().events) {
            if (item->kind != TimingControlKind::SignalEvent)
                fail(item->sourceRange.start(), "unsupported event list member");
            auto& t = item->as<SignalEventControl>();
            if (t.expr.type->isEvent()) {
                if (current->event || t.iffCondition)
                    fail(item->sourceRange.start(), "expected one unconditional named event");
                current->event = integer(eval(t.expr, f));
            } else {
                signals.emplace_back(&t, eval(t.expr, f));
            }
        }
        wait([this, f, signals = std::move(signals)]() mutable {
            for (auto& [t, last] : signals) {
                auto value = eval(t->expr, f);
                bool match = edge(t->edge, last, value);
                last = std::move(value);
                if (match && (!t->iffCondition || eval(*t->iffCondition, f).isTrue())) return true;
            }
            return false;
        });
    } else if (time.kind == TimingControlKind::SignalEvent) {
        auto& t = time.as<SignalEventControl>();
        if (auto* sym = t.expr.getSymbolReference(); sym && sym->kind == SymbolKind::ClockingBlock) {
            if (t.expr.kind == K::ArbitrarySymbol) {
                if (auto* receiver = t.expr.as<ArbitrarySymbolExpression>().virtualInterface) {
                    auto index = integer(eval(*receiver, f));
                    if (!index) fail(time.sourceRange.start(), "null virtual interface");
                    sym = interfaces.at(index)->body.find(sym->name);
                    if (!sym || sym->kind != SymbolKind::ClockingBlock)
                        fail(time.sourceRange.start(), "missing clocking block");
                }
            }
            auto it = clockEvents.find(&sym->as<ClockingBlockSymbol>());
            if (it == clockEvents.end()) fail(sym->location, "unbound clocking block");
            current->event = it->second;
            suspend();
            return;
        }
        auto last = eval(t.expr, f);
        if (t.expr.type->isEvent()) {
            current->event = integer(last);
            suspend();
        } else {
            wait([this, &t, f, last]() mutable {
                auto value = eval(t.expr, f);
                bool match = edge(t.edge, last, value);
                last = value;
                return match && (!t.iffCondition || eval(*t.iffCondition, f).isTrue());
            });
        }
    } else
        fail(time.sourceRange.start(), "unsupported timing");
}

void Runtime::exec(const Statement& stmt, Env f) {
    const auto loc = stmt.sourceRange.start();
    tick(loc);
    auto run = [&](const Statement& body) {
        try {
            exec(body, f);
        } catch (const Continue&) {
        } catch (const Break&) {
            return false;
        }
        return true;
    };
    switch (stmt.kind) {
        case S::Empty:
            break;
        case S::List:
            for (auto* s : stmt.as<StatementList>().list)
                exec(*s, f);
            break;
        case S::Block: {
            auto& b = stmt.as<BlockStatement>();
            if (b.blockKind == StatementBlockKind::Sequential) {
                exec(b.body, f);
                break;
            }
            auto scope = std::make_shared<Frame>();
            scope->outer = f;
            scope->self = f->self;
            std::vector<size_t> children;
            auto fork = [&](const Statement* s) {
                if (s->kind == S::VariableDeclaration) {
                    exec(*s, scope);
                    return;
                }
                children.push_back(spawn([this, s, scope] {
                    auto child = std::make_shared<Frame>();
                    child->outer = scope;
                    child->self = scope->self;
                    exec(*s, child);
                }));
            };
            if (b.body.kind == S::List)
                for (auto* s : b.body.as<StatementList>().list)
                    fork(s);
            else
                fork(&b.body);
            if (!children.empty() && b.blockKind != StatementBlockKind::JoinNone) {
                auto count = b.blockKind == StatementBlockKind::JoinAny ? 1 : children.size();
                wait([this, children, count] {
                    size_t n = 0;
                    for (auto pid : children)
                        n += processes[pid - 1].done;
                    return n >= count;
                });
            }
            break;
        }
        case S::VariableDeclaration: {
            auto& var = stmt.as<VariableDeclStatement>().symbol;
            if (var.lifetime == VariableLifetime::Static)
                initStatic(var);
            else
                f->slots[&var] =
                    var.getInitializer() ? eval(*var.getInitializer(), f) : initial(var.getType());
            break;
        }
        case S::ExpressionStatement: {
            auto& expr = stmt.as<ExpressionStatement>().expr;
            auto result = eval(expr, f);
            // The task form of $cast raises a run-time error. An explicit
            // void cast discards the function result, including failure.
            if (auto* call = expr.as_if<CallExpression>(); call && call->isSystemCall() &&
                call->getSubroutineName() == "$cast" && !result.isTrue() &&
                (!stmt.syntax || !stmt.syntax->as_if<syntax::VoidCastedCallStatementSyntax>()))
                fail(loc, "dynamic cast failed");
            break;
        }
        case S::Return:
            if (auto* e = stmt.as<ReturnStatement>().expr) f->result = eval(*e, f);
            throw Return{};
        case S::Break:
            throw Break{};
        case S::Continue:
            throw Continue{};
        case S::ConcurrentAssertion: {
            auto& s = stmt.as<ConcurrentAssertionStatement>();
            using A = AssertionExprKind;
            if (!sampled || s.propertySpec.kind != A::Clocking || s.assertionKind != AssertionKind::Assert)
                fail(loc, "expected a module-level clocked assert property");
            auto& spec = s.propertySpec.as<ClockingAssertionExpr>();
            timing(spec.clocking, f);
            // Evaluate against the preponed snapshot after current-slot NBAs.
            observed.push_back([this, pid = current->pid] { enqueue(pid); });
            suspend();
            current->previousSample = std::exchange(current->assertionSample, sampled);
            auto* prop = &spec.expr;
            if (prop->kind == A::DisableIff) {
                auto& guard = prop->as<DisableIffAssertionExpr>();
                if (eval(guard.condition, f).isTrue()) {
                    current->pendingAssertion = false;
                    break;
                }
                prop = &guard.expr;
            }
            auto check = [&](const AssertionExpr& expr) {
                if (expr.kind != A::Simple || expr.as<SimpleAssertionExpr>().repetition)
                    fail(loc, "unsupported assertion sequence");
                return eval(expr.as<SimpleAssertionExpr>().expr, sampled).isTrue();
            };
            bool passed;
            if (prop->kind == A::Binary) {
                auto& implication = prop->as<BinaryAssertionExpr>();
                bool applies = check(implication.left);
                if (implication.op == BinaryAssertionOperator::NonOverlappedImplication)
                    applies = std::exchange(current->pendingAssertion, applies);
                else if (implication.op != BinaryAssertionOperator::OverlappedImplication)
                    fail(loc, "unsupported assertion operator");
                passed = !applies || check(implication.right);
            } else
                passed = check(*prop);
            if (passed) {
                if (s.ifTrue) exec(*s.ifTrue, f);
            } else if (s.ifFalse)
                exec(*s.ifFalse, f);
            else
                fail(loc, "concurrent assertion failed");
            break;
        }
        case S::ImmediateAssertion: {
            auto& s = stmt.as<ImmediateAssertionStatement>();
            if (s.isDeferred) fail(loc, "deferred immediate assertion");
            if (eval(s.cond, f).isTrue()) {
                if (s.ifTrue) exec(*s.ifTrue, f);
            } else if (s.ifFalse)
                exec(*s.ifFalse, f);
            else if (s.assertionKind != AssertionKind::CoverProperty)
                fail(loc, "immediate assertion failed");
            break;
        }
        case S::Conditional: {
            auto& s = stmt.as<ConditionalStatement>();
            bool yes = true;
            for (auto& cond : s.conditions) {
                if (cond.pattern) fail(loc, "conditional pattern");
                if (!eval(*cond.expr, f).isTrue()) {
                    yes = false;
                    break;
                }
            }
            if (yes)
                exec(s.ifTrue, f);
            else if (s.ifFalse)
                exec(*s.ifFalse, f);
            break;
        }
        case S::Case: {
            auto& s = stmt.as<CaseStatement>();
            auto v = eval(s.expr, f);
            const auto matches = [&](const E& expr) {
                if (s.condition == CaseStatementCondition::Inside) return bool(matchInside(v, expr, f));
                const auto label = eval(expr, f);
                if (v.isInteger() && label.isInteger()) {
                    switch (s.condition) {
                        case CaseStatementCondition::WildcardJustZ:
                            return caseZWildcardEqual(v.integer(), label.integer());
                        case CaseStatementCondition::WildcardXOrZ:
                            return caseXWildcardEqual(v.integer(), label.integer());
                        default: break;
                    }
                }
                return v == label;
            };
            for (auto& item : s.items) {
                for (auto* e : item.expressions) {
                    if (matches(*e)) {
                        exec(*item.stmt, f);
                        return;
                    }
                }
            }
            if (s.defaultCase) exec(*s.defaultCase, f);
            break;
        }
        case S::Timed: {
            auto& s = stmt.as<TimedStatement>();
            if (s.timing.kind == TimingControlKind::ImplicitEvent) {
                // @* on combinational routing blocks. Only read operands
                // contribute to sensitivity, never assignment destinations.
                std::vector<std::pair<const E*, V>> inputs;
                auto read = [&](auto& self, const E& expr) -> void {
                    auto& node = expr.unwrapImplicitConversions();
                    if (node.kind == K::BinaryOp) {
                        auto& b = node.as<BinaryExpression>();
                        self(self, b.left());
                        self(self, b.right());
                    } else if (node.kind == K::NamedValue || node.kind == K::HierarchicalValue) {
                        inputs.emplace_back(&node, eval(node, f));
                    } else if (node.kind != K::IntegerLiteral && node.kind != K::UnbasedUnsizedIntegerLiteral) {
                        fail(node.sourceRange.start(), "unsupported implicit event operand");
                    }
                };
                auto scan = [&](auto& self, const Statement& body) -> void {
                    if (body.kind == S::List) {
                        for (auto* child : body.as<StatementList>().list) self(self, *child);
                    } else if (body.kind == S::Block && body.as<BlockStatement>().blockKind == StatementBlockKind::Sequential) {
                        self(self, body.as<BlockStatement>().body);
                    } else if (body.kind == S::Conditional) {
                        auto& branch = body.as<ConditionalStatement>();
                        for (auto& cond : branch.conditions) read(read, *cond.expr);
                        self(self, branch.ifTrue);
                        if (branch.ifFalse) self(self, *branch.ifFalse);
                    } else if (body.kind == S::ExpressionStatement) {
                        auto* a = body.as<ExpressionStatement>().expr.as_if<AssignmentExpression>();
                        if (!a || a->isCompound() || a->timingControl || a->isNonBlocking() ||
                            (a->left().kind != K::NamedValue && a->left().kind != K::HierarchicalValue))
                            fail(body.sourceRange.start(), "expected simple blocking assignment in @*");
                        read(read, a->right());
                    } else fail(body.sourceRange.start(), "unsupported implicit event body");
                };
                scan(scan, s.stmt);
                wait([this, f, inputs = std::move(inputs)] {
                    for (auto& [expr, last] : inputs)
                        if (eval(*expr, f) != last) return true;
                    return false;
                });
            } else timing(s.timing, f);
            exec(s.stmt, f);
            break;
        }
        case S::WhileLoop: {
            auto& s = stmt.as<WhileLoopStatement>();
            while (eval(s.cond, f).isTrue() && run(s.body)) {
            }
            break;
        }
        case S::DoWhileLoop: {
            auto& s = stmt.as<DoWhileLoopStatement>();
            do {
                if (!run(s.body)) break;
            } while (eval(s.cond, f).isTrue());
            break;
        }
        case S::RepeatLoop: {
            auto& s = stmt.as<RepeatLoopStatement>();
            for (auto n = integer(eval(s.count, f)); n > 0 && run(s.body); --n) {
            }
            break;
        }
        case S::ForeverLoop:
            while (run(stmt.as<ForeverLoopStatement>().body)) {
            }
            break;
        case S::ForLoop: {
            auto& s = stmt.as<ForLoopStatement>();
            for (auto* v : s.loopVars)
                f->slots[v] = v->getInitializer() ? eval(*v->getInitializer(), f) : initial(v->getType());
            for (auto* e : s.initializers)
                eval(*e, f);
            while (!s.stopExpr || eval(*s.stopExpr, f).isTrue()) {
                if (!run(s.body)) break;
                for (auto* e : s.steps)
                    eval(*e, f);
            }
            break;
        }
        case S::ForeachLoop: {
            auto& loop = stmt.as<ForeachLoopStatement>();
            auto walk = [&](auto&& self, size_t depth, const V& values) -> bool {
                if (depth == loop.loopDims.size()) return run(loop.body);
                auto& dim = loop.loopDims[depth];
                auto next = [&](const V& key, const V& value) {
                    if (dim.loopVar) f->slots[dim.loopVar] = key;
                    return self(self, depth + 1, value);
                };
                if (!dim.loopVar) return self(self, depth + 1, V{});
                if (values.isMap()) {
                    for (auto& [key, value] : *values.map())
                        if (!next(key, value)) return false;
                } else if (dim.range) {
                    auto range = *dim.range;
                    for (int i = range.left;; i += range.left > range.right ? -1 : 1) {
                        auto idx = range.reverse().translateIndex(i);
                        if (!next(num(i), values.isUnpacked() ? values.elements()[idx] : V{})) return false;
                        if (i == range.right) break;
                    }
                } else {
                    auto count = values.isString() ? values.str().size() : values.size();
                    for (size_t i = 0; i < count; ++i) {
                        if (!next(num(i), values.isQueue()      ? values.queue()->at(i)
                                          : values.isUnpacked() ? values.elements()[i]
                                                                : V{}))
                            return false;
                    }
                }
                return true;
            };
            walk(walk, 0, eval(loop.arrayRef, f));
            break;
        }
        case S::Wait: {
            auto& s = stmt.as<WaitStatement>();
            wait([this, &s, f] { return eval(s.cond, f).isTrue(); });
            exec(s.stmt, f);
            break;
        }
        case S::EventTrigger: {
            auto& s = stmt.as<EventTriggerStatement>();
            auto key = integer(eval(s.target, f));
            if (s.isNonBlocking)
                nba.push_back([this, key] { trigger(key); });
            else
                trigger(key);
            break;
        }
        case S::DisableFork:
            for (auto& child : processes)
                if (child.parent == current->pid) kill(child.pid);
            break;
        case S::WaitFork:
            wait([this, parent = current->pid] {
                for (auto& p : processes)
                    if (p.parent == parent && !p.done) return false;
                return true;
            });
            break;
        default:
            fail(loc, "unsupported statement " + std::string(toString(stmt.kind)));
    }
}
} // namespace wolvrix::svvm::runtime
