#include "runtime.hpp"
#include "slang/ast/types/NetType.h"
#include "slang/syntax/AllSyntax.h"
#include <cmath>
#include <limits>
#include <sys/mman.h>
#include <system_error>
#include <ucontext.h>
#include <unistd.h>

namespace wolvrix::svvm::runtime {
struct ProcessContext {
    static constexpr size_t stackSize = 8 << 20;
    static inline thread_local Process* active = nullptr;
    ucontext_t caller{}, frame{};
    void* mapping;
    size_t mappingSize;

    static void enter() {
        auto& process = *active;
        try {
            auto work = std::move(process.body);
            work();
        } catch (const Stop&) {
        } catch (...) {
            process.failure = std::current_exception();
        }
        process.done = true;
    }

    ProcessContext() {
        if (getcontext(&frame) != 0)
            throw std::system_error(errno, std::generic_category(), "getcontext");
        const long guard = sysconf(_SC_PAGESIZE);
        if (guard <= 0) throw std::runtime_error("invalid system page size");
        mappingSize = stackSize + guard;
        mapping = mmap(nullptr, mappingSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapping == MAP_FAILED)
            throw std::system_error(errno, std::generic_category(), "mmap process stack");
        frame.uc_stack.ss_sp = static_cast<char*>(mapping) + guard;
        frame.uc_stack.ss_size = stackSize;
        frame.uc_stack.ss_flags = 0;
        if (mprotect(frame.uc_stack.ss_sp, stackSize, PROT_READ | PROT_WRITE) != 0) {
            const int error = errno;
            munmap(mapping, mappingSize);
            throw std::system_error(error, std::generic_category(), "mprotect process stack");
        }
        frame.uc_link = &caller;
        makecontext(&frame, enter, 0);
    }

    ~ProcessContext() { munmap(mapping, mappingSize); }
};

Process::Process(size_t id, size_t owner, std::function<void()> work)
    : pid(id), parent(owner), body(std::move(work)) {}

Process::~Process() = default;

void Process::resume() {
    if (!context) {
        if (killed) {
            body = {};
            done = true;
            return;
        }
        context = std::make_unique<ProcessContext>();
    }
    auto* previous = std::exchange(ProcessContext::active, this);
    const int status = swapcontext(&context->caller, &context->frame);
    ProcessContext::active = previous;
    if (status != 0) throw std::system_error(errno, std::generic_category(), "resume process");
    if (done) context.reset();
}

Runtime::~Runtime() {
    for (auto& process : processes) {
        if (!process.context) continue;
        current = &process;
        process.killed = true;
        process.resume();
    }
}

std::string Runtime::site(SourceLocation loc) const {
    if (!loc) return "<startup>";
    loc = sources.getFullyExpandedLoc(loc);
    return std::string(sources.getFileName(loc)) + ":" + std::to_string(sources.getLineNumber(loc)) + ":" +
           std::to_string(sources.getColumnNumber(loc));
}

void Runtime::fail(SourceLocation loc, const std::string& what) const {
    throw std::runtime_error(site(loc) + ": " + what);
}

void Runtime::tick(SourceLocation loc) {
    current->location = loc;
    if (++steps > maxSteps) fail(loc, "instruction budget exceeded");
}

void Runtime::enqueue(size_t pid) {
    auto& p = processes.at(pid - 1);
    if (!p.done && !p.queued) {
        p.queued = true;
        ready.push_back(pid);
    }
}

size_t Runtime::spawn(std::function<void()> body) {
    auto& process = processes.emplace_back(processes.size() + 1, current ? current->pid : 0, std::move(body));
    enqueue(process.pid);
    return process.pid;
}

void Runtime::suspend() {
    auto& p = *current;
    if (ProcessContext::active != &p) fail(p.location, "cannot suspend outside a process");
    if (verbose)
        std::cerr << "suspend " << p.pid << " @" << now << " " << site(p.location) << " event=" << p.event
                  << "\n";
    if (swapcontext(&p.context->frame, &p.context->caller) != 0)
        throw std::system_error(errno, std::generic_category(), "suspend process");
    if (p.killed) throw Stop{};
}

void Runtime::wait(std::function<bool()> condition) {
    if (condition()) return;
    current->condition = std::move(condition);
    suspend();
}

void Runtime::kill(size_t pid) {
    auto& p = processes.at(pid - 1);
    if (p.killed) return;
    // A completed fork branch can still own live join_none descendants.
    if (!p.done) p.killed = true;
    for (auto& child : processes)
        if (child.parent == pid) kill(child.pid);
    if (!p.done && &p != current) enqueue(pid);
}

static uint64_t femtoseconds(TimeScaleValue scale) {
    uint64_t result = uint64_t(scale.magnitude);
    for (auto unit = int(scale.unit); unit < int(TimeUnit::Femtoseconds); ++unit)
        result *= 1000;
    return result;
}

TimeScale Runtime::timeScale(Env f) const {
    for (; f; f = f->outer) {
        auto* scope = f->method ? f->method->getParentScope() : f->scope;
        if (scope) {
            if (auto scale = scope->getTimeScale()) return *scale;
            break;
        }
    }
    return compilation.getDefaultTimeScale().value_or(TimeScale());
}

uint64_t Runtime::ticks(const V& value, TimeScale scale, SourceLocation loc) const {
    auto unit = femtoseconds(scale.base), precision = femtoseconds(scale.precision);
    long double amount = value.isReal() ? static_cast<long double>(value.real().v) : integer(value);
    auto result = std::round(amount * (unit / precision)) * (precision / precisionFs);
    if (!std::isfinite(result) || result < 0 || result > std::numeric_limits<uint64_t>::max() - now)
        fail(loc, "invalid or overflowing delay");
    return uint64_t(result);
}

double Runtime::localTime(Env f) const {
    return double(now) / (femtoseconds(timeScale(f).base) / precisionFs);
}

void Runtime::delay(uint64_t dt) {
    if (dt)
        timers[now + dt].push_back(current->pid);
    else
        inactive.push_back(current->pid);
    suspend();
}

void Runtime::trigger(uint64_t event) {
    for (auto& p : processes) {
        if (event && p.event == event) {
            p.event = 0;
            p.condition = {};
            enqueue(p.pid);
        }
    }
}

void Runtime::startup() {
    std::vector<const VariableSymbol*> variables;
    std::vector<const ProceduralBlockSymbol*> blocks;
    precisionFs = femtoseconds(timeScale(root).precision);
    std::vector<const ClockingBlockSymbol*> clockBlocks;
    std::unordered_set<const Scope*> visited;
    std::function<void(const Scope&)> collect = [&](const Scope& scope) {
        if (!visited.insert(&scope).second) return;
        if (auto scale = scope.getTimeScale())
            precisionFs = std::min(precisionFs, femtoseconds(scale->precision));
        for (auto& member : scope.members()) {
            switch (member.kind) {
                case SymbolKind::Instance: {
                    auto& instance = member.as<InstanceSymbol>();
                    if (instance.isInterface() || instance.body.flags.has(InstanceFlags::FromBind)) {
                        bindInterface(instance);
                        collect(instance.body);
                    } else if (dutInstances.empty() || dutInstances.contains(&instance)) {
                        bindModel(instance);
                    } else {
                        bindTestbench(instance);
                        collect(instance.body);
                    }
                    break;
                }
                case SymbolKind::GenerateBlock:
                    if (!member.as<GenerateBlockSymbol>().isUninstantiated)
                        collect(member.as<GenerateBlockSymbol>());
                    break;
                case SymbolKind::GenerateBlockArray:
                    collect(member.as<GenerateBlockArraySymbol>());
                    break;
                case SymbolKind::InstanceArray:
                    collect(member.as<InstanceArraySymbol>());
                    break;
                case SymbolKind::ClockingBlock:
                    clockBlocks.push_back(&member.as<ClockingBlockSymbol>());
                    break;
                case SymbolKind::Net: {
                    auto& net = member.as<NetSymbol>();
                    auto value = initial(net.getType());
                    const auto kind = net.netType.netKind;
                    if (value.isInteger() && net.getType().isFourState() &&
                        (kind == NetType::Wire || kind == NetType::Tri || kind == NetType::UWire))
                        value.integer().setAllZ();
                    globals.emplace(&net, std::move(value));
                    break;
                }
                case SymbolKind::Variable:
                case SymbolKind::ClassProperty: {
                    auto& var = member.as<VariableSymbol>();
                    if (var.lifetime == VariableLifetime::Static) {
                        globals.emplace(&var, initial(var.getType()));
                        variables.push_back(&var);
                    }
                    break;
                }
                case SymbolKind::ClassType:
                    collect(member.as<ClassType>());
                    break;
                case SymbolKind::GenericClassDef:
                    for (auto& spec : member.as<GenericClassDefSymbol>().specializations())
                        if (spec.isClass() && !spec.as<ClassType>().isUninstantiated)
                            collect(spec.as<ClassType>());
                    break;
                case SymbolKind::ProceduralBlock: {
                    auto& proc = member.as<ProceduralBlockSymbol>();
                    if (proc.procedureKind == ProceduralBlockKind::Initial ||
                        proc.procedureKind == ProceduralBlockKind::Always)
                        blocks.push_back(&proc);
                    else if (proc.procedureKind == ProceduralBlockKind::Final)
                        finals.push_back(&proc.getBody());
                    else
                        fail(member.location, "unsupported top process");
                    break;
                }
                case SymbolKind::ContinuousAssign: {
                    auto& driver = member.as<ContinuousAssignSymbol>();
                    auto [weak, strong] = driver.getDriveStrength();
                    auto& assign = driver.getAssignment().as<AssignmentExpression>();
                    if (driver.getDelay() || weak || strong || !assign.left().type->isIntegral() ||
                        (assign.left().kind != K::NamedValue && assign.left().kind != K::HierarchicalValue))
                        fail(member.location, "expected a simple, zero-delay continuous assignment");
                    // Re-evaluation during settling must never execute user code.
                    auto pure = [](auto& self, const E& expr) -> bool {
                        auto& node = expr.unwrapImplicitConversions();
                        if (node.kind == K::UnaryOp) {
                            auto& unary = node.as<UnaryExpression>();
                            return (unary.op == UnaryOperator::BitwiseNot ||
                                    unary.op == UnaryOperator::LogicalNot) && self(self, unary.operand());
                        }
                        if (node.kind == K::BinaryOp) {
                            auto& bin = node.as<BinaryExpression>();
                            return self(self, bin.left()) && self(self, bin.right());
                        }
                        return node.kind == K::NamedValue || node.kind == K::HierarchicalValue ||
                               node.kind == K::IntegerLiteral || node.kind == K::UnbasedUnsizedIntegerLiteral;
                    };
                    if (!pure(pure, assign.right()))
                        fail(member.location, "expected a pure continuous expression");
                    continuous.push_back(&assign);
                    break;
                }
                default:
                    break;
            }
        }
    };
    for (auto* pkg : compilation.getPackages())
        if (pkg->name != "std") collect(*pkg);
    for (auto* top : compilation.getRoot().topInstances)
        collect(top->body);
    // Declaration initializers can read other variables' power-up values.
    if (initSeed && !randomizeInitialX) {
        for (auto* var : variables)
            randomizeInitial(*var);
    }
    for (auto* var : variables)
        initStatic(*var);
    std::unordered_set<V*> driven;
    for (auto* assign : continuous) {
        if (!driven.insert(ref(assign->left(), root)).second)
            fail(assign->sourceRange.start(), "multiple continuous drivers");
    }
    for (auto* block : clockBlocks)
        bindClock(*block);
    if (std::ranges::any_of(blocks, [](auto* p) { return p->isFromAssertion; })) {
        sampled = std::make_shared<Frame>();
        snapshot();
    }
    for (auto* block : blocks)
        spawn([this, block] {
            auto frame = std::make_shared<Frame>();
            frame->scope = block->getParentScope();
            do {
                exec(block->getBody(), frame);
            } while (block->procedureKind == ProceduralBlockKind::Always);
        });
}

void Runtime::snapshot() {
    if (!sampled) return;
    if (!sampled.unique()) sampled = std::make_shared<Frame>();
    for (auto& [symbol, value] : globals) {
        if (symbol->getParentScope()->asSymbol().kind == SymbolKind::InstanceBody && value.isInteger())
            sampled->slots[symbol] = value;
    }
}

void Runtime::run() {
    spawn([this] { startup(); });
    bool pendingInit = randomizeInitialX;
    auto wake = [&] {
        settle();
        sampleClocks();
        for (auto& p : processes) {
            if (!p.done && !p.killed && p.condition) {
                current = &p;
                if (p.condition()) {
                    p.condition = {};
                    p.event = 0;
                    enqueue(p.pid);
                }
            }
        }
    };
    try {
        for (;;) {
            if (!ready.empty()) {
                auto pid = ready.front();
                ready.pop_front();
                current = &processes[pid - 1];
                current->queued = false;
                if (verbose)
                    std::cerr << "resume " << pid << " @" << now << " " << site(current->location) << "\n";
                if (current->done) continue;
                if (current->killed) current->condition = {};
                current->resume();
                if (current->failure) std::rethrow_exception(current->failure);
                wake();
            } else if (!inactive.empty()) {
                for (auto pid : inactive)
                    enqueue(pid);
                inactive.clear();
            } else if (!nba.empty()) {
                auto work = std::move(nba);
                nba.clear();
                for (auto& update : work) {
                    update();
                    wake();
                }
            } else if (!observed.empty()) {
                auto work = std::exchange(observed, {});
                for (auto& update : work)
                    update();
                wake();
            } else if (pendingInit) {
                // One pass after all time-zero assignments, including #0 and NBA.
                // Processes woken by the changes may write X again at time zero.
                pendingInit = false;
                randomizeResidualX();
                randomizeInitialModels();
                wake();
            } else if (!drives.empty() &&
                       (timers.empty() || drives.begin()->first <= timers.begin()->first)) {
                auto batch = drives.extract(drives.begin());
                snapshot();
                now = batch.key();
                if (!timers.empty() && timers.begin()->first == now) {
                    auto first = timers.extract(timers.begin());
                    for (auto pid : first.mapped())
                        enqueue(pid);
                }
                nba = std::move(batch.mapped());
            } else if (!timers.empty()) {
                if (verbose) {
                    for (auto& p : processes)
                        if (!p.done) std::cerr << "pending " << p.pid << " " << site(p.location) << "\n";
                }
                auto first = timers.extract(timers.begin());
                for (auto pid : first.mapped())
                    enqueue(pid);
                if (!ready.empty()) {
                    snapshot();
                    now = first.key();
                }
            } else {
                for (auto& p : processes)
                    if (!p.done) fail(p.location, "deadlock in process " + std::to_string(p.pid));
                break;
            }
        }
    } catch (const Finish&) {
    } catch (const std::exception&) {
        if (current) {
            std::cerr << "process " << current->pid << " at " << site(current->location) << '\n';
            for (auto& line : current->trace)
                std::cerr << line << '\n';
        }
        throw;
    }
    for (auto* stmt : finals)
        exec(*stmt, std::make_shared<Frame>());
    for (auto& group : groups) {
        for (auto& member : group.type->getBody().members()) {
            auto it = group.hits.find(&member);
            if (it == group.hits.end()) continue;
            auto label = group.type->name;
            if (label.empty() && group.type->getSyntax())
                label = group.type->getSyntax()->as<syntax::CovergroupDeclarationSyntax>().name.valueText();
            std::cout << "[svvm] coverage " << label << ".";
            if (!member.name.empty())
                std::cout << member.name;
            else if (member.kind == SymbolKind::CoverCross) {
                std::cout << "cross";
                for (auto* point : member.as<CoverCrossSymbol>().targets)
                    std::cout << "_" << point->name;
            } else
                std::cout << site(member.location);
            std::cout << " samples=" << group.samples << " hits=";
            bool first = true;
            for (auto count : it->second) {
                if (!first) std::cout << ",";
                first = false;
                std::cout << count;
            }
            std::cout << '\n';
        }
    }
    for (auto& dut : bound)
        std::cout << "[svvm] model=" << dut.api->module << " evaluations=" << dut.evaluations << '\n';
    std::cout << "[svvm] finish time=" << localTime(root) << " steps=" << steps
              << " processes=" << processes.size() << '\n';
}
} // namespace wolvrix::svvm::runtime

namespace wolvrix::svvm::runtime {
bool Runtime::edge(EdgeKind kind, const V& oldValue, const V& value) {
    if (kind == EdgeKind::None) return oldValue != value;
    V a = oldValue.integer().slice(0, 0), b = value.integer().slice(0, 0);
    bool rising = (a.isFalse() && !b.isFalse()) || (a.hasUnknown() && b.isTrue());
    bool falling = (a.isTrue() && !b.isTrue()) || (a.hasUnknown() && b.isFalse());
    if (kind == EdgeKind::PosEdge) return rising;
    if (kind == EdgeKind::NegEdge) return falling;
    return rising || falling;
}

void Runtime::bindClock(const ClockingBlockSymbol& block) {
    clockEvents[&block] = nextEvent++;
    auto& event = block.getEvent();
    if (event.kind != TimingControlKind::SignalEvent) fail(block.location, "unsupported clock event");
    auto& trigger = event.as<SignalEventControl>();
    auto skew = [&](ClockingSkew spec, ClockingSkew fallback, bool input) -> uint64_t {
        if (!spec.hasValue()) spec = fallback;
        if (spec.edge != EdgeKind::None) fail(block.location, "edge-based clock skew");
        if (!spec.delay) return input ? 1 : 0;
        if (spec.delay->kind == TimingControlKind::OneStepDelay) return 1;
        if (spec.delay->kind != TimingControlKind::Delay) fail(block.location, "invalid clock skew");
        return ticks(eval(spec.delay->as<DelayControl>().expr, root),
                     block.getTimeScale().value_or(timeScale(root)), block.location);
    };
    for (auto& var : block.membersOfType<ClockVarSymbol>()) {
        auto& slot = globals[&var];
        slot = initial(var.getType());
        auto& signal = clocks[&slot];
        signal.symbol = &var;
        signal.trigger = &trigger;
        signal.previous = eval(trigger.expr, root);
        signal.inputDelay = skew(var.inputSkew, block.getDefaultInputSkew(), true);
        signal.outputDelay = skew(var.outputSkew, block.getDefaultOutputSkew(), false);
    }
}

void Runtime::driveClock(ClockSignal& signal, V value) {
    if (signal.lastEdge != now) {
        signal.pending = std::move(value);
        return;
    }
    auto* target = signal.symbol->getInitializer();
    if (signal.outputDelay > std::numeric_limits<uint64_t>::max() - now)
        fail(signal.symbol->location, "clock drive overflow");
    auto& queue = signal.outputDelay ? drives[now + signal.outputDelay] : nba;
    queue.push_back([this, target, value] { store(*target, root, value); });
}

void Runtime::sampleClocks() {
    std::unordered_set<uint64_t> fired;
    for (auto& [slot, signal] : clocks) {
        auto& t = *signal.trigger;
        auto value = eval(t.expr, root);
        bool hit = edge(t.edge, signal.previous, value) &&
                   (!t.iffCondition || eval(*t.iffCondition, root).isTrue());
        signal.previous = std::move(value);
        if (hit) {
            auto& block = signal.symbol->getParentScope()->asSymbol().as<ClockingBlockSymbol>();
            fired.insert(clockEvents.at(&block));
            signal.lastEdge = now;
            if (signal.pending) {
                driveClock(signal, std::move(*signal.pending));
                signal.pending.reset();
            }
        }
        if (signal.symbol->direction == ArgumentDirection::Out) continue;
        auto* expr = signal.symbol->getInitializer();
        auto& history = signal.history;
        auto input = eval(*expr, root);
        if (history.empty() || history.back().second != input) history.emplace_back(now, std::move(input));
        if (now < signal.inputDelay) continue;
        auto cutoff = now - signal.inputDelay;
        while (history.size() > 1 && history[1].first <= cutoff)
            history.pop_front();
        if (!hit || history.front().first > cutoff) continue;
        // Active-region readers see the prior snapshot. Publish after NBA.
        if (!signal.inputDelay)
            observed.push_back([this, slot, expr] { *slot = eval(*expr, root); });
        else
            observed.push_back([slot, sample = history.front().second] { *slot = sample; });
    }
    for (auto event : fired)
        observed.push_back([this, event] { trigger(event); });
}
} // namespace wolvrix::svvm::runtime
