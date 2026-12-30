#include "runtime.hpp"
#include "slang/ast/symbols/CompilationUnitSymbols.h"

namespace wolvrix::svvm::runtime {
void Runtime::bindInterface(const InstanceSymbol& instance) {
    interfaceIds[&instance] = interfaces.size();
    interfaces.push_back(&instance);
    for (auto* conn : instance.getPortConnections()) {
        auto& port = conn->port.as<PortSymbol>();
        auto* expr = conn->getExpression();
        if (!expr || !port.internalSymbol || port.direction != ArgumentDirection::In)
            fail(port.location, "unsupported interface connection " + std::string(port.name));
        aliases[port.internalSymbol] = expr;
    }
}

V* Runtime::interfaceMember(const E& receiver, const Symbol& member, Env f) {
    auto index = integer(eval(receiver, f));
    if (!index) fail(receiver.sourceRange.start(), "null virtual interface");
    auto& body = interfaces.at(index)->body;
    auto* real = body.find(member.name);
    if (member.kind == SymbolKind::ClockVar) {
        auto* block = body.find(member.getParentScope()->asSymbol().name);
        if (block && block->kind == SymbolKind::ClockingBlock)
            real = block->as<ClockingBlockSymbol>().find(member.name);
    }
    if (!real || !real->isValue())
        fail(receiver.sourceRange.start(), "unknown interface field " + std::string(member.name));
    return &slot(real->as<ValueSymbol>(), root);
}

std::vector<Runtime::Connection> Runtime::connections(const InstanceSymbol& instance) {
    std::vector<Connection> result;
    auto ports = instance.getPortConnections();
    auto connect = [&](std::string_view portName, const Type& type, ArgumentDirection direction,
                       const E* expr) {
        if (!expr || !type.isIntegral() || !type.getBitWidth() ||
            (direction != ArgumentDirection::In && direction != ArgumentDirection::Out))
            fail(instance.location, "expected a connected integral input or output " + std::string(portName));
        if (expr->kind == K::Assignment) expr = &expr->as<AssignmentExpression>().left();
        if (expr->kind == K::Conversion) expr = &expr->as<ConversionExpression>().operand();
        if (expr->type->getBitWidth() != type.getBitWidth() || !expr->type->isIntegral())
            fail(expr->sourceRange.start(), "connection width mismatch " + std::string(portName));
        result.push_back({std::string(portName), &type, direction == ArgumentDirection::Out, expr});
    };
    // Flatten in formal declaration order. Array assignments pair elements
    // positionally, even when the actual uses different bounds or direction.
    auto flatten = [&](auto& self, std::string name, const Type& formal,
                       ArgumentDirection direction, const E* expr) -> void {
        const auto* array = formal.getCanonicalType().as_if<FixedSizeUnpackedArrayType>();
        if (!array || !expr) {
            connect(name, formal, direction, expr);
            return;
        }
        if (expr->kind == K::Assignment) expr = &expr->as<AssignmentExpression>().left();
        expr = &expr->unwrapImplicitConversions();
        const auto* actual = expr->type->getCanonicalType().as_if<FixedSizeUnpackedArrayType>();
        const auto width = array->range.width();
        if (!actual || actual->range.width() != width)
            fail(expr->sourceRange.start(), "array shape mismatch " + name);
        const bool pattern = expr->kind == K::SimpleAssignmentPattern ||
                             expr->kind == K::StructuredAssignmentPattern ||
                             expr->kind == K::ReplicatedAssignmentPattern;
        if (pattern) {
            if (static_cast<const AssignmentPatternExpressionBase&>(*expr).elements().size() != width)
                fail(expr->sourceRange.start(), "incomplete array connection " + name);
        } else if (expr->kind != K::NamedValue && expr->kind != K::HierarchicalValue &&
                   expr->kind != K::MemberAccess && expr->kind != K::ElementSelect) {
            fail(expr->sourceRange.start(), "expected array variable or assignment pattern " + name);
        }
        int64_t index = array->range.left;
        int64_t source = actual->range.left;
        for (uint32_t i = 0; i < width; ++i) {
            const E* element;
            if (pattern) {
                element = static_cast<const AssignmentPatternExpressionBase&>(*expr).elements()[i];
            } else {
                auto* selector = compilation.emplace<IntegerLiteral>(
                    compilation, compilation.getIntType(), SVInt(32, uint64_t(source), true),
                    false, expr->sourceRange);
                // Slang's select constructor takes a mutable base. The VM
                // only reads the AST and stores into the resolved value slot.
                element = compilation.emplace<ElementSelectExpression>(
                    actual->elementType, const_cast<E&>(*expr), *selector, expr->sourceRange);
            }
            self(self, name + "[" + std::to_string(index) + "]", array->elementType, direction, element);
            index += array->range.isLittleEndian() ? -1 : 1;
            source += actual->range.isLittleEndian() ? -1 : 1;
        }
    };
    for (auto* conn : ports) {
        if (conn->port.kind == SymbolKind::InterfacePort) {
            auto [iface, modport] = conn->getIfaceConn();
            if (!iface || !modport || iface->kind != SymbolKind::Instance)
                fail(instance.location, "expected a single interface with a modport");
            for (auto& member : modport->membersOfType<ModportPortSymbol>()) {
                auto* target = member.internalSymbol;
                if (!target || !target->isValue() || member.explicitConnection)
                    fail(member.location, "expected simple modport signals");
                auto* expr = compilation.emplace<NamedValueExpression>(
                    target->as<ValueSymbol>(), SourceRange(member.location, member.location));
                connect(std::string(conn->port.name) + "." + std::string(member.name), member.getType(),
                        member.direction, expr);
            }
        } else {
            auto& port = conn->port.as<PortSymbol>();
            flatten(flatten, std::string(port.name), port.getType(), port.direction, conn->getExpression());
        }
    }
    return result;
}

// GRHSIM uses its first evaluation to establish edge history. A clock driven
// by a testbench initial block can already change in the first active region.
static void identifyInitialEdges(const InstanceSymbol& instance, BoundModel& dut) {
    const auto record = [&](const TimingControl& control) {
        if (control.kind != TimingControlKind::SignalEvent) return;
        const auto& event = control.as<SignalEventControl>();
        const auto& source = event.expr.unwrapImplicitConversions();
        if (event.edge == EdgeKind::None || source.kind != K::NamedValue) return;
        for (auto* conn : instance.getPortConnections()) {
            if (conn->port.kind != SymbolKind::Port) continue;
            const auto& port = conn->port.as<PortSymbol>();
            if (port.direction != ArgumentDirection::In || port.internalSymbol != source.getSymbolReference())
                continue;
            for (size_t i = 0; i < dut.ports.size(); ++i) {
                if (port.name != dut.api->ports[i].name || dut.api->ports[i].width != 1) continue;
                for (const auto& old : dut.initialEdges)
                    if (old.port == i && old.edge == event.edge) return;
                dut.initialEdges.push_back({i, event.edge, {}});
                return;
            }
        }
    };
    for (const auto& member : instance.body.members()) {
        if (member.kind != SymbolKind::ProceduralBlock) continue;
        const auto& block = member.as<ProceduralBlockSymbol>();
        if (block.procedureKind != ProceduralBlockKind::Always &&
            block.procedureKind != ProceduralBlockKind::AlwaysFF) continue;
        const auto& body = block.getBody();
        if (body.kind != StatementKind::Timed) continue;
        const auto& control = body.as<TimedStatement>().timing;
        if (control.kind == TimingControlKind::EventList)
            for (const auto* event : control.as<EventListControl>().events) record(*event);
        else record(control);
    }
}

// Only publish in the active region when the elaborated connection proves
// independence from state. A stub with no RTL body gives no such proof.
static void identifyContinuousOutputs(const InstanceSymbol& instance, BoundModel& dut) {
    std::unordered_set<const Symbol*> inputs;
    std::unordered_map<const Symbol*, size_t> outputs;
    for (auto* conn : instance.getPortConnections()) {
        if (conn->port.kind != SymbolKind::Port) continue;
        const auto& port = conn->port.as<PortSymbol>();
        if (!port.internalSymbol) continue;
        if (port.direction == ArgumentDirection::In) inputs.insert(port.internalSymbol);
        if (port.direction != ArgumentDirection::Out) continue;
        for (size_t i = 0; i < dut.ports.size(); ++i)
            if (port.name == dut.api->ports[i].name) outputs.emplace(port.internalSymbol, i);
    }
    // Require complete, disjoint, zero-delay drivers. A child port is an
    // alias edge in this proof, never an instruction to execute the child.
    struct Part {
        uint32_t low, width;
        const E* expr;
        const Symbol* port;
    };
    struct Drive {
        std::vector<Part> parts;
        bool blocked = false;
    };
    std::unordered_map<const Symbol*, Drive> drivers;
    const auto collect = [&](auto& visit, const InstanceSymbol& owner) -> bool {
        EvalContext context(owner.body);
        const auto add = [&](auto& self, const E& target, const E* expr, const Symbol* port) -> void {
            const auto& node = target.unwrapImplicitConversions();
            if (node.kind == K::Concatenation) {
                for (auto* part : node.as<ConcatenationExpression>().operands())
                    self(self, *part, expr, port);
                return;
            }
            const E* base = &node;
            std::optional<ConstantRange> range;
            if (node.kind == K::ElementSelect) {
                const auto& select = node.as<ElementSelectExpression>();
                base = &select.value();
                ConstantValue unused;
                bool softFail = false;
                if (base->type->isIntegral()) range = select.evalIndex(context, {}, unused, softFail);
            } else if (node.kind == K::RangeSelect) {
                const auto& select = node.as<RangeSelectExpression>();
                base = &select.value();
                if (base->type->isIntegral()) range = select.evalRange(context, {}, false);
            }
            if (base->kind != K::NamedValue || !base->type->isIntegral() ||
                (base != &node && (!range || range->lower() < 0 ||
                                  uint32_t(range->upper()) >= base->type->getBitWidth()))) {
                target.visitSymbolReferences([&](const E&, const Symbol& sym) { drivers[&sym].blocked = true; });
                return;
            }
            const auto* symbol = base->getSymbolReference();
            drivers[symbol].parts.push_back({range ? uint32_t(range->lower()) : 0,
                                              node.type->getBitWidth(), expr, port});
        };
        for (const auto& member : owner.body.members()) {
            if (member.kind == SymbolKind::InstanceArray || member.kind == SymbolKind::GenerateBlock ||
                member.kind == SymbolKind::GenerateBlockArray || member.kind == SymbolKind::PrimitiveInstance)
                return false;
            if (member.kind == SymbolKind::Instance) {
                const auto& child = member.as<InstanceSymbol>();
                if (!visit(visit, child)) return false;
                for (auto* conn : child.getPortConnections()) {
                    if (conn->port.kind != SymbolKind::Port) return false;
                    const auto& port = conn->port.as<PortSymbol>();
                    const auto* expr = conn->getExpression();
                    if (!expr) continue;
                    if (!port.internalSymbol || !port.getType().isIntegral()) return false;
                    if (port.direction == ArgumentDirection::In) {
                        drivers[port.internalSymbol].parts.push_back({0, port.getType().getBitWidth(), expr, nullptr});
                    } else if (port.direction == ArgumentDirection::Out) {
                        if (expr->kind == K::Assignment) expr = &expr->as<AssignmentExpression>().left();
                        add(add, *expr, nullptr, port.internalSymbol);
                    } else return false;
                }
            } else if (member.kind == SymbolKind::Net) {
                const auto& net = member.as<NetSymbol>();
                if (const auto* init = net.getInitializer(); init && net.getType().isIntegral())
                    drivers[&net].parts.push_back({0, net.getType().getBitWidth(), init, nullptr});
            } else if (member.kind == SymbolKind::ContinuousAssign) {
                const auto& driver = member.as<ContinuousAssignSymbol>();
                const auto& assignment = driver.getAssignment().as<AssignmentExpression>();
                const auto [weak, strong] = driver.getDriveStrength();
                const auto* source = driver.getDelay() || weak || strong ? nullptr : &assignment.right();
                add(add, assignment.left(), source, nullptr);
            }
        }
        return true;
    };
    if (!collect(collect, instance)) return;
    std::function<bool(const Symbol*)> prove;
    const auto inputOnly = [&](auto& self, const E& expr) -> bool {
        const auto& node = expr.unwrapImplicitConversions();
        switch (node.kind) {
        case K::NamedValue: return prove(node.getSymbolReference());
        case K::IntegerLiteral: case K::UnbasedUnsizedIntegerLiteral: return true;
        case K::ElementSelect: {
            const auto& select = node.as<ElementSelectExpression>();
            return self(self, select.value()) && self(self, select.selector());
        }
        case K::RangeSelect: {
            const auto& select = node.as<RangeSelectExpression>();
            return self(self, select.value()) && self(self, select.left()) && self(self, select.right());
        }
        case K::Concatenation:
            return std::ranges::all_of(node.as<ConcatenationExpression>().operands(),
                                       [&](const E* part) { return self(self, *part); });
        case K::Replication: {
            const auto& rep = node.as<ReplicationExpression>();
            return self(self, rep.count()) && self(self, rep.concat());
        }
        case K::ConditionalOp: {
            const auto& cond = node.as<ConditionalExpression>();
            for (const auto& c : cond.conditions)
                if (c.pattern || !self(self, *c.expr)) return false;
            return self(self, cond.left()) && self(self, cond.right());
        }
        case K::UnaryOp: {
            const auto& unary = node.as<UnaryExpression>();
            return !OpInfo::isLValue(unary.op) && self(self, unary.operand());
        }
        case K::BinaryOp: {
            const auto& binary = node.as<BinaryExpression>();
            return self(self, binary.left()) && self(self, binary.right());
        }
        default: return false;
        }
    };
    prove = [&](const Symbol* symbol) {
        if (!symbol) return false;
        if (inputs.contains(symbol) || symbol->kind == SymbolKind::Parameter) return true;
        const auto it = drivers.find(symbol);
        if (it == drivers.end() || !symbol->isValue()) return false;
        auto& drive = it->second;
        if (drive.blocked) return false;
        drive.blocked = true; // Fail closed on cycles and failed proofs.
        if (symbol->kind == SymbolKind::Net) {
            const auto& net = symbol->as<NetSymbol>();
            const auto [low, high] = net.getDriveStrength();
            if (low || high || net.getDelay()) return false;
        } else if (symbol->as<ValueSymbol>().getInitializer()) return false;
        std::ranges::sort(drive.parts, {}, &Part::low);
        uint64_t end = 0;
        for (const auto& part : drive.parts) {
            if (part.low != end) return false; // Gap or duplicate driver.
            if (part.expr ? !inputOnly(inputOnly, *part.expr) : !prove(part.port)) return false;
            end += part.width;
        }
        if (!end || end != symbol->as<ValueSymbol>().getType().getBitWidth()) return false;
        inputs.insert(symbol);
        return true;
    };
    for (const auto& [symbol, i] : outputs) dut.pendingOutputs[i].continuous = prove(symbol);
}

void Runtime::bindModel(const InstanceSymbol& instance) {
    auto name =
        dutInstances.empty() ? std::string(instance.getDefinition().name) : instance.getHierarchicalPath();
    auto it = models.find(name);
    if (it == models.end())
        fail(instance.location, "unbound DUT " + name + " (supply model with --sv-lib)");
    auto& api = it->second.base;
    auto& dut = bound.emplace_back();
    dut.api = &api;
    dut.path = instance.getHierarchicalPath();
    for (auto& [symbol, probe] : xmrs) {
        if (probe.module != name) continue;
        if (!modelXmr.contains(name)) fail(symbol->location, "missing XMR adapter for " + name);
        probe.model = &dut;
    }
    if (auto debug = modelDebug.find(name); debug != modelDebug.end())
        dut.debug = debug->second;
    dut.eval4 = it->second.eval4;
    if (dut.eval4) dut.fourState.resize(api.size);
    dut.ports.resize(api.size);
    dut.pendingOutputs.resize(api.size);
    for (auto& conn : connections(instance)) {
        size_t i = 0;
        while (i < api.size && api.ports[i].name != conn.name)
            ++i;
        if (i == api.size || dut.ports[i] || api.ports[i].output != conn.output ||
            api.ports[i].width != conn.type->getBitWidth())
            fail(instance.location, "model port mismatch " + conn.name);
        dut.ports[i] = conn.expr;
        if (dut.eval4) dut.fourState[i] = conn.type->isFourState();
    }
    if (std::ranges::find(dut.ports, nullptr) != dut.ports.end())
        fail(instance.location, "port count mismatch for " + name);
    size_t words = api.size;
    if (std::ranges::any_of(std::span(api.ports, api.size),
                            [](const ModelPort& p) { return p.width > 64; })) {
        words = 0;
        dut.wordOffsets.reserve(api.size);
        for (const auto& port : std::span(api.ports, api.size)) {
            dut.wordOffsets.push_back(words);
            words += (port.width + 63) / 64;
        }
    }
    dut.values.resize(words);
    if (dut.eval4) {
        dut.masks.resize(words);
        identifyInitialEdges(instance, dut);
        identifyContinuousOutputs(instance, dut);
    }
    for (size_t i = 0; i < api.size; ++i)
        if (dut.pendingOutputs[i].continuous) continuousOutputBits += api.ports[i].width;
    dut.instance = std::shared_ptr<void>(api.create(), api.destroy);
    if (!dut.instance) fail(instance.location, "cannot construct " + name);
}

static SVInt unpackPort(unsigned width, uint64_t aval, uint64_t bval, bool isSigned) {
    if (!bval) return SVInt(width, aval, isSigned);
    logic_t digits[64];
    for (unsigned i = 0; i < width; ++i) {
        bool a = (aval >> i) & 1;
        bool b = (bval >> i) & 1;
        digits[width - i - 1] = b ? (a ? logic_t::x : logic_t::z) : logic_t(a);
    }
    return SVInt::fromDigits(width, LiteralBase::Binary, isSigned, true, {digits, width});
}

static SVInt unpackWidePort(unsigned width, const uint64_t* aval, const uint64_t* bval, bool isSigned) {
    SVInt bits(width, std::as_bytes(std::span(aval, (width + 63) / 64)), isSigned);
    if (!bval) return bits;
    for (unsigned lo = 0; lo < width; lo += 64) {
        const auto n = std::min(64u, width - lo);
        const auto mask = bval[lo / 64] & (UINT64_MAX >> (64 - n));
        if (mask) bits.set(lo + n - 1, lo, unpackPort(n, aval[lo / 64], mask, false));
    }
    return bits;
}

void Runtime::randomizeInitialModels() {
    for (auto& dut : bound) {
        const auto hook = modelInitializers.find(dut.api->module);
        if (hook == modelInitializers.end()) continue;
        hook->second(dut.instance.get());
        dut.resample = true;
    }
}

void Runtime::settle() {
    // A bit can feed another bit of the same port. Allow one propagation
    // per output bit plus the initial snapshot and reject oscillation.
    for (size_t pass = 0; settleModels(); ++pass) {
        if (pass > continuousOutputBits)
            throw std::runtime_error("DUT continuous outputs did not settle");
    }
}

bool Runtime::settleModels() {
    // Propagate zero-delay testbench wiring before looking for clock edges.
    for (size_t pass = 0; !continuous.empty(); ++pass) {
        bool changed = false;
        for (auto* assign : continuous) {
            auto& value = *ref(assign->left(), root);
            auto next = eval(assign->right(), root);
            if (value != next) {
                value = std::move(next);
                changed = true;
            }
        }
        if (!changed) break;
        if (pass >= continuous.size())
            fail(continuous.front()->sourceRange.start(), "continuous assignments did not settle");
    }
    bool published = false;
    for (auto& dut : bound) {
        // Capture only clock values before active testbench drives. Sampling
        // the full DUT here would read stale addresses before the first #0.
        if (dut.eval4 && !now && !dut.evaluations && !ready.empty()) {
            for (auto& sample : dut.initialEdges) {
                if (sample.before.isInteger()) continue;
                sample.before = eval(*dut.ports[sample.port], root);
                if (!dut.fourState[sample.port]) sample.before.integer().flattenUnknowns();
            }
            continue;
        }
        bool changed = dut.evaluations == 0 || dut.resample;
        bool defer = false;
        for (size_t i = 0; i < dut.ports.size(); ++i) {
            if (dut.api->ports[i].output) continue;
            const auto offset = dut.wordOffsets.empty() ? i : dut.wordOffsets[i];
            auto value = eval(*dut.ports[i], root);
            if (dut.eval4) {
                if (!dut.fourState[i] && value.hasUnknown()) value.integer().flattenUnknowns();
                // Prime a real time-zero transition with its previous level
                // and current data. The next pass presents the actual drive.
                if (!dut.evaluations) {
                    for (const auto& sample : dut.initialEdges) {
                        if (sample.port != i) continue;
                        // Observe the initial port drive even for constant
                        // connections and declaration initializers.
                        V prior = sample.before;
                        if (!prior.isInteger() || prior == value)
                            prior = dut.fourState[i] ? SVInt::createFillX(1, false) : SVInt(1, 0, false);
                        if (!edge(sample.edge, prior, value)) continue;
                        value = std::move(prior);
                        published = true;
                        break;
                    }
                }
                // Slang stores all value words before the optional unknown
                // words and uses the opposite value bit for X and Z.
                if (dut.api->ports[i].width <= 64) {
                    const uint64_t mask = value.hasUnknown() ? value.integer().getRawPtr()[1] : 0;
                    changed |= dut.masks[offset] != mask;
                    dut.masks[offset] = mask;
                }
            } else if (value.hasUnknown()) {
                // At time zero initial blocks may still be initializing inputs.
                if (!now && !dut.evaluations && !ready.empty()) {
                    defer = true;
                    break;
                }
                auto loc = dut.ports[i]->sourceRange.start();
                if (!zeroUnknownInputs) fail(loc, "X/Z on two-state DUT input");
                if (coercedInputs.insert(dut.ports[i]).second)
                    std::cerr << site(loc) << ": warning: mapping X/Z to zero for "
                              << dut.api->ports[i].name << " (--x-input-zero)\n";
                value.integer().flattenUnknowns();
            }
            const auto width = dut.api->ports[i].width;
            if (width > 64) {
                const auto& bits = value.integer();
                if (bits.getBitWidth() != width)
                    fail(dut.ports[i]->sourceRange.start(), "unexpected wide DUT input width");
                const auto* raw = bits.getRawPtr();
                const auto count = (width + 63) / 64;
                for (unsigned w = 0; w < count; ++w) {
                    const auto mask = bits.hasUnknown() ? raw[count + w] : 0;
                    const auto data = raw[w] ^ mask;
                    if (dut.eval4) {
                        changed |= dut.masks[offset + w] != mask;
                        dut.masks[offset + w] = mask;
                    }
                    changed |= dut.values[offset + w] != data;
                    dut.values[offset + w] = data;
                }
                continue;
            }
            auto raw = *value.integer().getRawPtr() ^ (dut.eval4 ? dut.masks[offset] : 0);
            if (verbose && dut.values[offset] != raw)
                std::cerr << "drive " << dut.api->ports[i].name << "=" << raw << " @" << now << "\n";
            changed |= dut.values[offset] != raw;
            dut.values[offset] = raw;
        }
        if (defer || !changed) continue;
        // A TB continuous assignment can depend on a hidden DUT signal
        // even if none of the public outputs changed.
        if (!continuous.empty() && !xmrs.empty()) published = true;
        dut.resample = false;
        if (dut.eval4)
            dut.eval4(dut.instance.get(), dut.values.data(), dut.masks.data());
        else
            dut.api->eval(dut.instance.get(), dut.values.data());
        ++dut.evaluations;
        for (size_t i = 0; i < dut.ports.size(); ++i) {
            auto& port = dut.api->ports[i];
            if (!port.output) continue;
            auto* expr = dut.ports[i];
            const auto offset = dut.wordOffsets.empty() ? i : dut.wordOffsets[i];
            auto bits = port.width > 64 ?
                unpackWidePort(port.width, dut.values.data() + offset, dut.eval4 ? dut.masks.data() + offset : nullptr,
                               expr->type->isSigned()) :
                unpackPort(port.width, dut.values[offset], dut.eval4 ? dut.masks[offset] : 0,
                           expr->type->isSigned());
            if (!expr->type->isFourState() || (dut.eval4 && !dut.fourState[i]))
                bits.flattenUnknowns();
            V value = std::move(bits);
            // Several input updates can settle before an output NBA runs.
            // A return to the committed value must still follow earlier writes.
            auto& pending = dut.pendingOutputs[i];
            // Partial connections can be randomized independently of the
            // driver at time zero. Re-evaluation alone must not re-drive X.
            if (randomizeInitialX) {
                if (dut.evaluations > 1 && pending.latest == value) continue;
                pending.latest = value;
                if (!pending.count && eval(*expr, root) == value) continue;
            } else {
                if (pending.count ? pending.latest == value : eval(*expr, root) == value) continue;
                pending.latest = value;
            }
            // The initial V2 snapshot and input-only continuous drivers
            // settle before #0. State-dependent updates retain NBA order.
            if (pending.continuous || (dut.eval4 && !now && dut.evaluations == 1)) {
                store(*expr, root, std::move(value));
                published = true;
                continue;
            }
            ++pending.count;
            nba.push_back([this, expr, &pending, value = std::move(value)]() mutable {
                store(*expr, root, std::move(value));
                --pending.count;
            });
        }
    }
    return published;
}
} // namespace wolvrix::svvm::runtime
