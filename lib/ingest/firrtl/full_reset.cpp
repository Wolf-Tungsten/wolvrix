#include "annotations.hpp"
#include "core/generation_options.hpp"
#include "semantic.hpp"

#include <algorithm>
#include <atomic>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::ingest::firrtl::detail {
namespace {

struct RootSpec {
    FullResetKind kind = FullResetKind::None;
    std::string signal;
    Range range;
    const Annotation* record = nullptr;
};

struct ExcludePath {
    std::string rootModule;
    std::vector<std::pair<std::string, std::string>> hops; // (instanceName, moduleName)
    const Annotation* record = nullptr;
};

const Type& resolveBodyAlias(const Source& source, const Arena& arena, TypeId id, Range range) {
    std::set<std::string_view> seen;
    const Arena* current = &arena;
    while (current->types.at(id).kind == TypeKind::Alias) {
        const auto name = current->types.at(id).name;
        if (!seen.insert(name).second) throw Error(range, "cyclic FIRRTL type alias in FullResetAnnotation target");
        const auto alias = std::find_if(source.aliases().begin(), source.aliases().end(),
                                        [&](const auto& item) { return item.name == name; });
        if (alias == source.aliases().end()) throw Error(range, "unknown FIRRTL type alias in FullResetAnnotation target");
        current = &source.arena();
        id = alias->type;
    }
    return current->types.at(id);
}

void reportFailure(const Source& source, const Annotation* record, const std::string& module,
                   const std::string& message, std::vector<IngestDiagnostic>& diagnostics) {
    std::optional<SourcePosition> position;
    if (record) position = record->sidecarPosition ? record->sidecarPosition : source.position(record->range);
    diagnostics.push_back({IngestSeverity::Error, message, module, "ingest-firrtl", module, std::move(position)});
    throw std::invalid_argument(message);
}

// Validates that the target signal is a module-level port, wire, or node of a
// compatible type. Returns true if InterfaceSummary needs recomputation (e.g.,
// abstract Reset, inferred-width UInt, or Node target).
bool validateRootSignal(const Source& source, const ModuleBody& body, const RootSpec& root,
                        const std::string& module, std::vector<IngestDiagnostic>& diagnostics) {
    const auto checkGround = [&](const Type& type) -> bool {
        if (root.kind == FullResetKind::Async) {
            if (type.kind != TypeKind::Reset && type.kind != TypeKind::AsyncReset)
                reportFailure(source, root.record, module,
                              "FullResetAnnotation with resetType 'async' requires Reset or AsyncReset", diagnostics);
            return type.kind == TypeKind::Reset;
        }
        if (type.kind != TypeKind::Reset && (type.kind != TypeKind::UInt || type.width == 0 || type.width > 1))
            reportFailure(source, root.record, module,
                          "FullResetAnnotation with resetType 'sync' requires Reset or one-bit UInt", diagnostics);
        return type.kind != TypeKind::UInt || type.width != 1;
    };
    const auto port = std::find_if(body.interface.ports.begin(), body.interface.ports.end(),
                                   [&](const Port& candidate) { return candidate.name == root.signal; });
    if (port != body.interface.ports.end()) {
        return checkGround(resolveBodyAlias(source, body.arena, port->type, root.range));
    }
    for (const auto id : body.statements) {
        const auto& stmt = body.arena.statements[id];
        if (stmt.name != root.signal) continue;
        if (stmt.kind == StmtKind::Wire) {
            return checkGround(resolveBodyAlias(source, body.arena, stmt.type, root.range));
        }
        if (stmt.kind == StmtKind::Node) return true; // Node type is checked during semantic analysis.
        reportFailure(source, root.record, module,
                      "FullResetAnnotation target '" + root.signal + "' must be a module-level port, wire or node",
                      diagnostics);
    }
    reportFailure(source, root.record, module,
                  "FullResetAnnotation target '" + root.signal + "' is not a module-level port, wire or node",
                  diagnostics);
    return false;
}

ExcludePath parseExcludePath(const Annotation& record) {
    ExcludePath result;
    result.record = &record;
    const auto sep = record.target.find('|');
    const auto slash = record.target.find('/', sep + 1);
    result.rootModule = record.target.substr(sep + 1, slash - sep - 1);
    std::size_t pos = slash;
    while (pos != std::string::npos) {
        const auto next = record.target.find('/', pos + 1);
        const auto hop = record.target.substr(pos + 1, next == std::string::npos ? std::string::npos : next - pos - 1);
        const auto colon = hop.find(':');
        result.hops.emplace_back(hop.substr(0, colon), hop.substr(colon + 1));
        pos = next;
    }
    return result;
}

} // namespace

const ModuleFullReset* findFullReset(const Source& source, std::size_t module) {
    const auto& map = Access::get(source).fullResets;
    const auto found = map.find(module);
    return found == map.end() ? nullptr : &found->second;
}

void planFullReset(const std::map<std::string, FullResetModuleEntry>& modules,
                   const std::map<const Source*, AnnotationIndex>& annotations,
                   const std::vector<std::string>& tops,
                   const FirrtlOptions& options,
                   const std::function<void(const std::string&)>& onPortAdded,
                   std::vector<IngestDiagnostic>& diagnostics) {
    bool any = false;
    for (const auto& [source, index] : annotations) {
        for (const auto& [kind, count] : index.counts) {
            if (count && (isFullResetAnnotation(kind) || isExcludeFullResetAnnotation(kind))) {
                any = true;
                break;
            }
        }
        if (any) break;
    }
    if (!any) return;

    std::map<std::string, RootSpec> roots;
    std::map<std::string, const Annotation*> excludedModules;
    std::vector<ExcludePath> instanceExcludes;
    std::unordered_set<std::string> excludeRootModules;

    for (const auto& [name, entry] : modules) {
        const auto& modDecl = entry.source->modules()[entry.index];
        const auto& annIndex = annotations.at(entry.source.get());
        for (const auto recIndex : moduleAnnotations(*entry.source, name, annIndex)) {
            const auto& record = annIndex.records[recIndex];
            if (isFullResetAnnotation(record.kind)) {
                const auto kind = (record.kind == "sifive.enterprise.firrtl.FullAsyncResetAnnotation" ||
                                   record.fields.at("resetType") == "async")
                                      ? FullResetKind::Async
                                      : FullResetKind::Sync;
                const auto signal = record.target.substr(record.target.find('>') + 1);
                if (const auto existing = roots.find(name); existing != roots.end()) {
                    if (existing->second.signal != signal || existing->second.kind != kind)
                        reportFailure(*entry.source, &record, name, "conflicting FullResetAnnotation targets", diagnostics);
                } else {
                    roots.emplace(name, RootSpec{kind, signal, record.range, &record});
                }
            } else if (isExcludeFullResetAnnotation(record.kind)) {
                if (record.target.find('/') == std::string::npos) {
                    excludedModules.try_emplace(name, &record);
                } else if (modDecl.kind == ModuleKind::Module) {
                    auto parsed = parseExcludePath(record);
                    excludeRootModules.insert(parsed.rootModule);
                    instanceExcludes.push_back(std::move(parsed));
                }
            }
        }
    }

    std::unordered_map<std::string, bool> rootNeedsResummary;
    for (const auto& [name, root] : roots) {
        const auto& entry = modules.at(name);
        if (const auto excluded = excludedModules.find(name); excluded != excludedModules.end())
            reportFailure(*entry.source, excluded->second, name,
                          "conflicting FullResetAnnotation and ExcludeFromFullResetAnnotation on module '" + name + "'",
                          diagnostics);
        std::shared_ptr<const ModuleBody> body;
        {
            auto cached = moduleCache(*entry.source, entry.index);
            std::lock_guard lock(cached->mutex);
            if (cached->parsed && cached->body) body = cached->body;
        }
        if (!body) {
            auto parsed = parseUncachedModule(entry.source, entry.index);
            if (!parsed.success()) continue;
            body = std::move(parsed.sharedBody);
        }
        rootNeedsResummary.emplace(name, validateRootSignal(*entry.source, *body, root, name, diagnostics));
    }
    if (roots.empty()) return;

    // Borrow cached InterfaceSummary metadata instead of reparsing or pinning
    // large ModuleBody ASTs during hierarchy traversal.
    std::unordered_map<std::string_view, std::shared_ptr<const InterfaceSummary>> summaryCache;
    summaryCache.reserve(modules.size());
    const auto getSummary = [&](const std::string& name) -> const InterfaceSummary* {
        if (const auto it = summaryCache.find(name); it != summaryCache.end()) return it->second.get();
        const auto entry = modules.find(name);
        if (entry == modules.end() || entry->second.source->modules()[entry->second.index].kind != ModuleKind::Module)
            return nullptr;
        auto summary = sharedInterfaceSummary(entry->second.source, entry->second.index, options);
        const auto* ptr = summary.get();
        summaryCache.emplace(entry->first, std::move(summary));
        return ptr;
    };

    // Pass 1: Top-down propagation from tops.
    // An active exclusion tracker maps (excludeIndex, nextHopIndex) for matching instance-path exclusions.
    using Tracker = std::vector<std::pair<std::size_t, std::size_t>>;
    struct VisitKey {
        std::string module;
        FullResetKind incoming;
        Tracker tracker;
        bool operator<(const VisitKey& other) const {
            return std::tie(module, incoming, tracker) < std::tie(other.module, other.incoming, other.tracker);
        }
    };
    std::set<VisitKey> visited;
    std::map<std::string, unsigned> seenIncomingMask; // bit 0 = None, bit 1 = Sync, bit 2 = Async
    std::map<std::string, std::pair<const Source*, const Annotation*>> domainOrigin;
    // Track per (parentMod, instName) whether it was excluded or active under an in-domain parent.
    std::map<std::pair<std::string, std::string>, unsigned> instanceExcludeMask; // bit 0 = active, bit 1 = excluded
    std::set<std::string> reachable;

    const auto kindBit = [](FullResetKind k) -> unsigned {
        return k == FullResetKind::Sync ? 2u : k == FullResetKind::Async ? 4u : 1u;
    };

    const auto dfs = [&](auto&& self, const std::string& name, FullResetKind incoming,
                         const std::pair<const Source*, const Annotation*>& origin,
                         const Tracker& incomingTracker) -> void {
        const auto entryIt = modules.find(name);
        if (entryIt == modules.end()) return;
        const auto& modDecl = entryIt->second.source->modules()[entryIt->second.index];
        if (modDecl.kind != ModuleKind::Module) return;
        reachable.insert(name);

        Tracker tracker = incomingTracker;
        if (excludeRootModules.contains(name)) {
            for (std::size_t i = 0; i < instanceExcludes.size(); ++i)
                if (instanceExcludes[i].rootModule == name) tracker.emplace_back(i, 0);
            std::sort(tracker.begin(), tracker.end());
            tracker.erase(std::unique(tracker.begin(), tracker.end()), tracker.end());
        }

        const VisitKey key{name, incoming, tracker};
        if (!visited.insert(key).second) return;

        FullResetKind effective = FullResetKind::None;
        std::pair<const Source*, const Annotation*> nextOrigin = origin;
        if (const auto rootIt = roots.find(name); rootIt != roots.end()) {
            effective = rootIt->second.kind;
            nextOrigin = {entryIt->second.source.get(), rootIt->second.record};
        } else if (excludedModules.contains(name)) {
            effective = FullResetKind::None;
            nextOrigin = {nullptr, nullptr};
        } else {
            effective = incoming;
            seenIncomingMask[name] |= kindBit(incoming);
            if (incoming != FullResetKind::None && !domainOrigin.contains(name))
                domainOrigin.emplace(name, origin);
        }

        const auto* summary = getSummary(name);
        if (!summary) return;

        if (effective == FullResetKind::None && tracker.empty()) {
            for (const auto& dep : summary->dependencies)
                self(self, dep, FullResetKind::None, {nullptr, nullptr}, {});
            return;
        }

        for (const auto& inst : summary->instances) {
            bool excludedHere = false;
            Tracker childTracker;
            for (const auto& [idx, hop] : tracker) {
                const auto& ex = instanceExcludes[idx];
                if (hop < ex.hops.size() && ex.hops[hop].first == inst.name && ex.hops[hop].second == inst.target) {
                    if (hop + 1 == ex.hops.size()) excludedHere = true;
                    else childTracker.emplace_back(idx, hop + 1);
                }
            }
            if (effective != FullResetKind::None) {
                auto& mask = instanceExcludeMask[{name, inst.name}];
                mask |= excludedHere ? 2u : 1u;
                if (mask == 3u)
                    reportFailure(*entryIt->second.source, nextOrigin.second, name,
                                  "instance-specific ExcludeFromFullResetAnnotation conflicts on shared module '" + name + "'",
                                  diagnostics);
            }
            const auto childIncoming = excludedHere ? FullResetKind::None : effective;
            self(self, inst.target, childIncoming,
                 excludedHere ? std::pair<const Source*, const Annotation*>{nullptr, nullptr} : nextOrigin,
                 childTracker);
        }
    };

    for (const auto& top : tops) dfs(dfs, top, FullResetKind::None, {nullptr, nullptr}, {});

    std::map<std::string, FullResetKind> inheritedKind;
    for (const auto& [name, mask] : seenIncomingMask) {
        if ((mask & 2u) && (mask & 4u)) {
            const auto& entry = modules.at(name);
            const auto orig = domainOrigin.find(name);
            const auto* src = orig != domainOrigin.end() && orig->second.first ? orig->second.first : entry.source.get();
            const auto* rec = orig != domainOrigin.end() ? orig->second.second : nullptr;
            reportFailure(*src, rec, name,
                          "module '" + name + "' is instantiated in both synchronous and asynchronous full-reset domains",
                          diagnostics);
        }
        if (mask & 2u) inheritedKind.emplace(name, FullResetKind::Sync);
        else if (mask & 4u) inheritedKind.emplace(name, FullResetKind::Async);
    }

    // Pass 2: Bottom-up check of which inherited modules actually need an added reset port.
    std::map<std::string, bool> needsPort;
    std::set<std::string> computing;
    const auto computeNeeds = [&](auto&& self, const std::string& name) -> bool {
        if (const auto it = needsPort.find(name); it != needsPort.end()) return it->second;
        const auto kindIt = inheritedKind.find(name);
        if (kindIt == inheritedKind.end()) return false;
        if (!computing.insert(name).second) return false;
        bool needed = false;
        if (const auto* summary = getSummary(name)) {
            needed = summary->hasReg || (kindIt->second == FullResetKind::Async && summary->hasNonAsyncRegReset);
            if (!needed) {
                for (const auto& inst : summary->instances) {
                    const auto exIt = instanceExcludeMask.find({name, inst.name});
                    if (exIt != instanceExcludeMask.end() && (exIt->second & 2u)) continue;
                    if (self(self, inst.target)) { needed = true; break; }
                }
            }
        }
        computing.erase(name);
        needsPort.emplace(name, needed);
        return needed;
    };
    for (const auto& [name, kind] : inheritedKind) computeNeeds(computeNeeds, name);

    // Build ModuleFullReset plans.
    std::map<std::string, ModuleFullReset> plans;
    for (const auto& [name, root] : roots) {
        const auto& entry = modules.at(name);
        auto& plan = plans[name];
        plan.kind = root.kind;
        plan.signal = root.signal;
        plan.range = (root.record && root.record->sidecarPosition)
                         ? entry.source->modules()[entry.index].range
                         : root.range;
        plan.addedPort = false;
        plan.root = true;
    }
    std::set<std::string> modulesWithAddedPort;
    for (const auto& [name, needed] : needsPort) {
        if (!needed) continue;
        const auto* summary = getSummary(name);
        if (!summary) continue;
        const auto& entry = modules.at(name);
        const auto kind = inheritedKind.at(name);
        const auto orig = domainOrigin.find(name);
        Range range = entry.source->modules()[entry.index].range;
        if (orig != domainOrigin.end() && orig->second.first == entry.source.get() &&
            orig->second.second && !orig->second.second->sidecarPosition)
            range = orig->second.second->range;
        auto& plan = plans[name];
        plan.kind = kind;
        plan.signal = "_full_reset_" + std::to_string(summary->nextFullResetSuffix);
        plan.range = range;
        plan.addedPort = true;
        plan.root = false;
        modulesWithAddedPort.insert(name);
    }

    // Wire every reachable parent that instantiates any module with an added port.
    if (!modulesWithAddedPort.empty()) {
        for (const auto& parentName : reachable) {
            const auto* summary = getSummary(parentName);
            if (!summary) continue;
            bool hasTargetChild = false;
            for (const auto& dep : summary->dependencies) {
                if (modulesWithAddedPort.contains(dep)) { hasTargetChild = true; break; }
            }
            if (!hasTargetChild) continue;
            const auto parentPlanIt = plans.find(parentName);
            const FullResetKind parentKind = parentPlanIt != plans.end() ? parentPlanIt->second.kind : FullResetKind::None;
            const std::string parentSignal = parentPlanIt != plans.end() ? parentPlanIt->second.signal : std::string{};
            for (const auto& inst : summary->instances) {
                if (!modulesWithAddedPort.contains(inst.target)) continue;
                const auto& childPlan = plans.at(inst.target);
                const auto exIt = instanceExcludeMask.find({parentName, inst.name});
                const bool excludedHere = exIt != instanceExcludeMask.end() && (exIt->second & 2u);
                const bool passParentSignal = !excludedHere && parentKind == childPlan.kind && !parentSignal.empty();
                auto& parentPlan = plans[parentName];
                parentPlan.childConnects.push_back({
                    inst.name,
                    childPlan.signal,
                    passParentSignal ? parentSignal : std::string{},
                    childPlan.kind,
                    inst.range
                });
            }
        }
    }

    // Drop borrowed summary handles before updating ParsedModuleCache entries.
    summaryCache.clear();

    // Commit plans to Source::Impl first so any lazy or transient parse sees
    // the finalized full-reset metadata.
    std::vector<std::string> affected;
    std::vector<std::string> addedPortNames;
    affected.reserve(plans.size());
    for (auto& [name, plan] : plans) {
        const auto& entry = modules.at(name);
        if (plan.addedPort) addedPortNames.push_back(name);
        Access::get(*entry.source).fullResets.insert_or_assign(entry.index, std::move(plan));
        affected.push_back(name);
    }

    // Patch already-cached ASTs in place and incrementally update summaries
    // without re-parsing the whole circuit or pinning discarded large bodies.
    std::atomic<std::size_t> next{0};
    std::vector<std::exception_ptr> failures(affected.size());
    const auto updateWorker = [&, genOptions = core::GenerationScope::current()] {
        const core::GenerationScope scope(genOptions);
        for (;;) {
            const auto job = next.fetch_add(1, std::memory_order_relaxed);
            if (job >= affected.size()) return;
            const auto& name = affected[job];
            const auto& entry = modules.at(name);
            const auto* plan = findFullReset(*entry.source, entry.index);
            if (!plan) continue;
            try {
                auto cached = moduleCache(*entry.source, entry.index);
                std::lock_guard lock(cached->mutex);
                if (cached->parsed && cached->body && !cached->fullResetApplied) {
                    if (cached->body.use_count() == 1) {
                        applyFullReset(*entry.source, entry.index, *cached->body);
                        cached->fullResetApplied = true;
                    } else {
                        cached->body.reset();
                        cached->parsed = false;
                        cached->fullResetApplied = false;
                    }
                }
                const auto resummaryIt = rootNeedsResummary.find(name);
                if (plan->root && resummaryIt != rootNeedsResummary.end() && resummaryIt->second) {
                    std::shared_ptr<const ModuleBody> body = cached->parsed ? cached->body : nullptr;
                    if (!body) {
                        auto parsed = parseUncachedModule(entry.source, entry.index);
                        if (parsed.success()) body = std::move(parsed.sharedBody);
                    }
                    if (body) {
                        cached->summary.reset();
                        cached->summaryFailure = {};
                        cached->summaryLayers = options.enabledLayers;
                        try {
                            cached->summary = std::make_shared<const InterfaceSummary>(
                                summarizeInterface(*entry.source, *body, options));
                        } catch (...) {
                            cached->summaryFailure = std::current_exception();
                        }
                        cached->summarized = true;
                    } else {
                        cached->summary.reset();
                        cached->summaryFailure = {};
                        cached->summarized = false;
                    }
                } else if (plan->addedPort && cached->summarized && cached->summary) {
                    cached->summary = std::make_shared<const InterfaceSummary>(
                        cached->summary->withAddedFullResetPort(plan->signal, plan->kind, plan->range));
                }
            } catch (...) {
                failures[job] = std::current_exception();
            }
        }
    };

    const std::size_t threads = affected.size() >= 64
        ? std::min<std::size_t>(std::max<std::size_t>(1, options.lowerThreads), affected.size())
        : 1;
    if (threads <= 1) {
        updateWorker();
    } else {
        std::vector<std::jthread> workers;
        workers.reserve(threads);
        for (std::size_t i = 0; i < threads; ++i) workers.emplace_back(updateWorker);
    }
    for (const auto& failure : failures)
        if (failure) std::rethrow_exception(failure);

    if (onPortAdded) {
        for (const auto& name : addedPortNames) onPortAdded(name);
    }
}

void applyFullReset(const Source& source, std::size_t module, ModuleBody& body) {
    const auto* plan = findFullReset(source, module);
    if (!plan) return;
    if (plan->addedPort) {
        Type type;
        type.kind = plan->kind == FullResetKind::Async ? TypeKind::AsyncReset : TypeKind::UInt;
        type.width = plan->kind == FullResetKind::Async ? -1 : 1;
        const auto typeId = body.arena.intern(std::move(type));
        body.interface.ports.push_back({plan->signal, LeafDirection::Input, typeId, body.interface.range});
    }
    if (!plan->childConnects.empty()) {
        const auto makeConnect = [&](const FullResetConnect& link) -> StmtId {
            Expression instRef;
            instRef.kind = ExprKind::Reference;
            instRef.name = link.instance;
            instRef.range = link.range;
            const auto instId = static_cast<ExprId>(body.arena.expressions.size());
            body.arena.expressions.push_back(std::move(instRef));

            Expression fieldRef;
            fieldRef.kind = ExprKind::Field;
            fieldRef.name = link.port;
            fieldRef.operands = {instId};
            fieldRef.range = link.range;
            const auto lhsId = static_cast<ExprId>(body.arena.expressions.size());
            body.arena.expressions.push_back(std::move(fieldRef));

            ExprId rhsId = 0;
            if (!link.driver.empty()) {
                Expression drvRef;
                drvRef.kind = ExprKind::Reference;
                drvRef.name = link.driver;
                drvRef.range = link.range;
                rhsId = static_cast<ExprId>(body.arena.expressions.size());
                body.arena.expressions.push_back(std::move(drvRef));
            } else {
                Type u1;
                u1.kind = TypeKind::UInt;
                u1.width = 1;
                const auto u1Id = body.arena.intern(std::move(u1));
                Expression zero;
                zero.kind = ExprKind::UInt;
                zero.type = u1Id;
                zero.literal = "0";
                zero.range = link.range;
                rhsId = static_cast<ExprId>(body.arena.expressions.size());
                body.arena.expressions.push_back(std::move(zero));
                if (link.driverKind == FullResetKind::Async) {
                    Expression cast;
                    cast.kind = ExprKind::Primitive;
                    cast.name = "asAsyncReset";
                    cast.operands = {rhsId};
                    cast.range = link.range;
                    rhsId = static_cast<ExprId>(body.arena.expressions.size());
                    body.arena.expressions.push_back(std::move(cast));
                }
            }

            Statement stmt;
            stmt.kind = StmtKind::Connect;
            stmt.range = link.range;
            stmt.target = "full-reset";
            stmt.operands = {lhsId, rhsId};
            const auto stmtId = static_cast<StmtId>(body.arena.statements.size());
            body.arena.statements.push_back(std::move(stmt));
            return stmtId;
        };

        const auto insertAfterInstances = [&](auto&& self, std::vector<StmtId>& list) -> void {
            std::vector<StmtId> updated;
            updated.reserve(list.size());
            for (const auto id : list) {
                updated.push_back(id);
                const auto kind = body.arena.statements[id].kind;
                if (kind == StmtKind::When) {
                    auto branch = body.arena.statements[id].body;
                    auto otherwise = body.arena.statements[id].otherwise;
                    self(self, branch);
                    self(self, otherwise);
                    body.arena.statements[id].body = std::move(branch);
                    body.arena.statements[id].otherwise = std::move(otherwise);
                    continue;
                }
                if (kind == StmtKind::LayerBlock) {
                    auto inner = body.arena.statements[id].body;
                    self(self, inner);
                    body.arena.statements[id].body = std::move(inner);
                    continue;
                }
                if (kind != StmtKind::Instance) continue;
                const auto instName = body.arena.statements[id].name;
                for (const auto& link : plan->childConnects) {
                    if (link.instance == instName) updated.push_back(makeConnect(link));
                }
            }
            list = std::move(updated);
        };
        insertAfterInstances(insertAfterInstances, body.statements);
    }
    if (plan->kind != FullResetKind::None) {
        Expression resetRef;
        resetRef.kind = ExprKind::Reference;
        resetRef.name = plan->signal;
        resetRef.range = plan->range;
        const auto resetExprId = static_cast<ExprId>(body.arena.expressions.size());
        body.arena.expressions.push_back(std::move(resetRef));
        for (auto& stmt : body.arena.statements) {
            if (stmt.kind == StmtKind::Reg && stmt.operands.size() == 1) {
                stmt.operands.push_back(resetExprId);
            } else if (plan->kind == FullResetKind::Async && stmt.kind == StmtKind::RegReset && stmt.operands.size() == 3) {
                stmt.operands.push_back(resetExprId);
            }
        }
    }
}

} // namespace wolvrix::lib::ingest::firrtl::detail
