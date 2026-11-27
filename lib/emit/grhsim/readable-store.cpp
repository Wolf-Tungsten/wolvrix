#include "emit/grhsim/readable-store.hpp"
#include "core/detail/rewrite_provenance.hpp"

#include "core/op_definition.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim/sink-schedule.hpp"
#include "transform/grhsim/validation.hpp"

#include <algorithm>
#include <iomanip>
#include <map>
#include <ostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>

namespace wolvrix::lib::emit {
namespace {
namespace sim = transform::grhsim;
using Key = sim::PartitionKey;

Key owner(const core::Graph& graph, core::OperationId op) {
    return ::wolvrix::lib::core::readAttribute<Key>(graph, op, sim::kPartition).value_or(Key{});
}

Key executionOwner(Key path) {
    if (path.size() == 4 && path[0] == "general" && path[1] == "nonsink") path.resize(3);
    return path;
}

void quoted(std::ostream& out, std::string_view value) {
    out << '"';
    for (const unsigned char ch : value) {
        if (ch == '\\' || ch == '"') out << '\\' << static_cast<char>(ch);
        else if (ch == '\n') out << "\\n";
        else if (ch == '\r') out << "\\r";
        else if (ch == '\t') out << "\\t";
        else if (ch < 0x20 || ch == 0x7f) {
            const auto flags = out.flags();
            const auto fill = out.fill();
            out << "\\x" << std::hex << std::setw(2) << std::setfill('0') << unsigned(ch);
            out.flags(flags); out.fill(fill);
        } else out << static_cast<char>(ch);
    }
    out << '"';
}

template <typename T>
void attribute(std::ostream& out, const T& value) {
    if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, std::string_view>) quoted(out, value);
    else if constexpr (std::is_same_v<T, bool>) out << (value ? "true" : "false");
    else if constexpr (std::is_arithmetic_v<T>) out << value;
    else {
        out << '[';
        for (std::size_t i = 0; i < value.size(); ++i) {
            if (i) out << ", ";
            attribute(out, typename T::value_type(value[i]));
        }
        out << ']';
    }
}

void attribute(std::ostream& out, const core::AttributeValue& value) {
    std::visit([&](const auto& item) { attribute(out, item); }, value);
}

void attribute(std::ostream& out, core::AttrValueView value) {
    const auto list = [&](const auto& values) {
        out << '[';
        bool first = true;
        for (const auto item : values) {
            if (!first) out << ", ";
            attribute(out, item);
            first = false;
        }
        out << ']';
    };
    switch (value.kind()) {
    case core::AttrValueKind::Bool: attribute(out, value.asBool()); break;
    case core::AttrValueKind::Int: attribute(out, value.asInt()); break;
    case core::AttrValueKind::Double: attribute(out, value.asDouble()); break;
    case core::AttrValueKind::String: quoted(out, value.asString()); break;
    case core::AttrValueKind::BoolList: list(value.asBoolList()); break;
    case core::AttrValueKind::IntList: list(value.asIntList()); break;
    case core::AttrValueKind::DoubleList: list(value.asDoubleList()); break;
    case core::AttrValueKind::StringList: list(value.asStringList()); break;
    }
}

void type(std::ostream& out, const core::LogicalType& value) {
    out << core::toString(value.kind);
    if (value.kind == core::ValueType::Logic)
        out << '<' << value.width << ", " << (value.isSigned ? "signed" : "unsigned")
            << ", " << core::toString(value.domain) << '>';
    if (!value.shape.empty()) { out << " shape="; attribute(out, value.shape); out << " leaf-width=" << value.leafWidth(); }
}

void source(std::ostream& out, const std::optional<core::SrcLoc>& location, std::string_view indent) {
    out << indent << "source: ";
    if (!location) { out << "unavailable\n"; return; }
    const auto& loc = *location;
    if (!loc.file.empty()) { quoted(out, loc.file); out << ':' << loc.line << ':' << loc.column; }
    else out << "unavailable";
    if (loc.endLine || loc.endColumn) out << " end=" << loc.endLine << ':' << loc.endColumn;
    if (!loc.origin.empty()) { out << " origin="; quoted(out, loc.origin); }
    if (!loc.pass.empty()) { out << " pass="; quoted(out, loc.pass); }
    if (!loc.note.empty()) { out << " note="; quoted(out, loc.note); }
    out << '\n';
}

std::string_view effectName(core::OpEffect effect) {
    switch (effect) {
    case core::OpEffect::Pure: return "pure";
    case core::OpEffect::Declaration: return "declaration";
    case core::OpEffect::ReadState: return "read-state";
    case core::OpEffect::WriteState: return "write-state";
    case core::OpEffect::History: return "history";
    case core::OpEffect::External: return "external";
    }
    return "unknown";
}

} // namespace

void GrhsimReadableStore::writePath(std::ostream& out, std::span<const std::string> path) {
    out << '[';
    for (std::size_t i = 0; i < path.size(); ++i) {
        if (i) out << ", ";
        writeQuoted(out, path[i]);
    }
    out << ']';
}

void GrhsimReadableStore::writePartitions(std::ostream& out, const core::Graph& graph) {
    struct Node { std::size_t direct = 0, total = 0; };
    std::map<Key, Node> tree;
    std::map<Key, std::vector<core::OperationId>> execution;
    std::size_t unowned = 0;
    for (const auto op : graph.operations()) {
        const auto path = owner(graph, op);
        if (path.empty()) { ++unowned; continue; }
        execution[executionOwner(path)].push_back(op);
        ++tree[path].direct;
        for (std::size_t depth = 1; depth <= path.size(); ++depth)
            ++tree[Key(path.begin(), path.begin() + depth)].total;
    }
    out << "  logical-partition-tree:\n";
    out << "    # Full leaf paths constrain rewrites; parent containers do not own executable ops.\n";
    for (const auto& [path, counts] : tree) {
        out << std::string(2 + path.size() * 2, ' '); writePath(out, path);
        out << " direct-ops=" << counts.direct << " subtree-ops=" << counts.total << '\n';
    }
    out << "    unowned-ops=" << unowned << " (declarations or not partitioned yet; inspect effect/stage)\n";
    out << "  execution-owners:\n";
    out << "    # CPU nonsink execution collapses [general,nonsink,supernode,leaf] to the first 3 components.\n";
    out << "    # Owner keys below are identities, not emitted sn_N ordinals or C++ chunk boundaries.\n";
    std::map<Key, std::set<Key>> dependencies;
    for (const auto& [path, operations] : execution) {
        for (const auto op : operations) for (const auto value : graph.opOperands(op)) {
            const auto producer = graph.valueDef(value);
            if (!producer) continue;
            const auto from = executionOwner(owner(graph, producer));
            if (!from.empty() && from != path && from.front() == path.front()) dependencies[path].insert(from);
        }
    }
    std::map<int64_t, Key> effects;
    for (const auto op : graph.operations())
        if (const auto order = ::wolvrix::lib::core::readAttribute<int64_t>(graph, op, "grhsim.effectOrder"))
            effects.emplace(*order, executionOwner(owner(graph, op)));
    Key previous;
    for (const auto& [order, path] : effects) {
        if (!previous.empty() && path != previous && !path.empty() && path.front() == previous.front())
            dependencies[path].insert(previous);
        previous = path;
    }
    for (const auto& [path, operations] : execution) {
        out << "    owner "; writePath(out, path); out << " ops=" << operations.size() << '\n';
        for (const auto& prerequisite : dependencies[path]) {
            out << "      requires-owner "; writePath(out, prerequisite); out << '\n';
        }
        out << "      members:";
        for (const auto op : operations) out << " op" << op.index << '.' << op.generation;
        out << '\n';
    }
    out << "    # Cross-phase pulses and held samples are protocol boundaries, not same-round DAG edges.\n";
}

GrhsimReadableStore::GrhsimReadableStore(core::StoreDiagnostics* diagnostics,
                                        const core::SessionStore* session)
    : Store(diagnostics), session_(session) {}

void GrhsimReadableStore::writePrelude(std::ostream& out) {
    out << "six-phase-model:\n";
    out << "  Input: snapshot public inputs once per eval; activate changed-input consumers.\n";
    out << "  repeat until Publish reports convergence (a round is not a hardware cycle):\n";
    out << "    Event: evaluate event cones; update edge history unconditionally; produce round fire pulses.\n";
    out << "    General: run active nonsink supernodes, then ordered writer runs; update small next and sample large payload.\n";
    out << "    LargeSink: commit the sampled large-state writer runs in their established order.\n";
    out << "    Publish: publish small next/current and large dirty/touched activity; choose the next round.\n";
    out << "  Output: observe converged state once per eval; run timeslot tasks and update history last.\n\n";
}

void GrhsimReadableStore::writeGraphDetails(std::ostream& out, const core::Graph& graph) const {
    try {
        if (const auto stage = sim::simulationStage(graph); !stage.empty()) {
            out << "  workflow-stage: "; writeQuoted(out, stage); out << '\n';
        }
    } catch (const std::invalid_argument& error) {
        out << "  workflow-stage: unavailable ("; writeQuoted(out, error.what()); out << ")\n";
    }
    writePartitions(out, graph);
    writeSchedule(out, graph);
}

void GrhsimReadableStore::writeOperationDetails(std::ostream& out, const core::Graph& graph,
                                                core::OperationId op) {
    const auto path = owner(graph, op);
    out << "      logical-owner="; writePath(out, path);
    out << " execution-owner="; writePath(out, executionOwner(path)); out << '\n';
    if (::wolvrix::lib::dialect::grhsim::isWriter(graph.opKind(op))) {
        out << "      target-state: "; writeOpRef(out, graph, ::wolvrix::lib::dialect::grhsim::writerTarget(graph, op)); out << '\n';
    }
}

std::string GrhsimReadableStore::operandRole(const core::Graph& graph, core::OperationId op,
                                           std::size_t index) {
    const auto kind = graph.opKind(op);
    const auto size = graph.opOperands(op).size();
    if (::wolvrix::lib::dialect::grhsim::isWriter(kind)) {
        const bool latch = kind == ::wolvrix::lib::dialect::grhsim::op::latchWrite;
        const bool masked = latch || kind == ::wolvrix::lib::dialect::grhsim::op::writeMask || kind == ::wolvrix::lib::dialect::grhsim::op::writeArrayMask;
        if (!latch && index == 0) return "fire";
        if (index == (latch ? 0u : 1u)) return "enable";
        if (masked && index + 1 == size) return "mask";
        if (index + (masked ? 2u : 1u) == size) return "data";
        return "index[" + std::to_string(index - 2) + "]";
    }
    if (kind == ::wolvrix::lib::dialect::grhsim::op::edgeDetect) return "event-value";
    if (kind == ::wolvrix::lib::dialect::grhsim::op::historyWrite) return "sampled-value";
    if (kind == ::wolvrix::lib::dialect::grhsim::op::systemTask || kind == ::wolvrix::lib::dialect::grhsim::op::dpiCall)
        return index == 0 ? "fire" : index == 1 ? "call-condition" : "argument[" + std::to_string(index - 2) + "]";
    if (kind == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort) return "index[" + std::to_string(index) + "]";
    if (kind == ::wolvrix::lib::dialect::grh::op::mux) return index == 0 ? "condition" : index == 1 ? "true-value" : "false-value";
    return "arg[" + std::to_string(index) + "]";
}

void GrhsimReadableStore::writeSchedule(std::ostream& out, const core::Graph& graph) const {
    out << "  sink-schedule:\n";
    const sim::SinkSchedule* plan = nullptr;
    try { plan = &sim::requireSinkSchedule(session_, graph); }
    catch (const std::exception& error) {
        out << "    status: unavailable ("; writeQuoted(out, error.what()); out << ")\n";
        out << "    # Rebuild partition-sink in the current session; JSON does not carry resolved schedule IDs.\n";
        return;
    }
    out << "    status: validated complete=" << (plan->complete ? "true" : "false")
        << " config-hash=" << plan->partitionConfigHash << '\n';
    out << "    stamp: instance=" << plan->stamp.instance << " revision=" << plan->stamp.revision
        << " graph=" << plan->stamp.top.index << '.' << plan->stamp.top.generation << '\n';
    out << "    # Run prerequisites are the complete transitive closure of requires-logical-roots in this DAG.\n"
        << "    # Each DAG row lists immediate prerequisites; ordinals increase in topological leaf order.\n"
        << "    logical-nonsink-dag:\n";
    for (std::size_t i = 0; i < plan->nonsinkKeys.size(); ++i) {
        const auto& prerequisite = plan->nonsinkKeys[i];
        out << "      leaf[" << i << "] owner="; writePath(out, prerequisite);
        out << " execution-owner="; writePath(out, executionOwner(prerequisite));
        out << " direct-prerequisites=[";
        const auto begin = plan->nonsinkPrerequisiteOffsets[i];
        for (auto edge = begin; edge < plan->nonsinkPrerequisiteOffsets[i + 1]; ++edge) {
            if (edge != begin) out << ',';
            out << plan->nonsinkPrerequisites[edge];
        }
        out << "]\n";
    }
    std::unordered_map<core::OperationId, std::size_t, core::OperationIdHash> targetRanks, nextRank;
    for (const auto& run : plan->generalRuns) for (const auto writer : run.orderedWriters)
        targetRanks.emplace(writer, nextRank[::wolvrix::lib::dialect::grhsim::writerTarget(graph, writer)]++);
    for (std::size_t i = 0; i < plan->sinkGroups.size(); ++i) {
        const auto& group = plan->sinkGroups[i];
        out << "    group[" << i << "] owner="; writePath(out, group.partitionKey); out << " fire=";
        if (group.fire) writeValueRef(out, graph, group.fire); else out << "level-sensitive";
        out << '\n';
        for (const auto guard : group.guards) { out << "      hoisted-enable "; writeValueRef(out, graph, guard); out << '\n'; }
    }
    const auto runs = [&](std::string_view name, const auto& sequence) {
        out << "    " << name << ":\n";
        for (std::size_t i = 0; i < sequence.size(); ++i) {
            const auto& run = sequence[i];
            out << "      run[" << i << "] owner="; writePath(out, run.partitionKey); out << '\n';
            out << "        requires-logical-roots=[";
            for (std::size_t j = 0; j < run.directNonsinkRoots.size(); ++j) {
                if (j) out << ',';
                out << run.directNonsinkRoots[j];
            }
            out << "]\n";
            for (std::size_t j = 0; j < run.orderedWriters.size(); ++j) {
                const auto writer = run.orderedWriters[j];
                out << "        writer[" << j << "] "; writeOpRef(out, graph, writer);
                out << " writerOrder=";
                if (const auto order = ::wolvrix::lib::core::readAttribute<int64_t>(graph, writer, "writerOrder")) out << *order;
                else out << "unavailable";
                out << " target-write-rank=" << targetRanks.at(writer);
                out << '\n';
                const auto args = graph.opOperands(writer);
                const bool latch = graph.opKind(writer) == ::wolvrix::lib::dialect::grhsim::op::latchWrite;
                out << "          fire=";
                if (latch) out << "level-sensitive";
                else if (!args.empty()) writeValueRef(out, graph, args[0]);
                else out << "unavailable";
                out << " enable=";
                if (args.size() > (latch ? 0u : 1u)) writeValueRef(out, graph, args[latch ? 0 : 1]);
                else out << "unavailable";
                out << " target="; writeOpRef(out, graph, ::wolvrix::lib::dialect::grhsim::writerTarget(graph, writer)); out << '\n';
            }
        }
    };
    runs("general-runs (sample small next / large payload)", plan->generalRuns);
    runs("large-commit-runs (commit previously sampled payload)", plan->largeCommitRuns);
    out << "    # writerOrder is the explicit priority; target-write-rank counts that state's writers in schedule order.\n";
    out << "    # Runs preserve ascending writerOrder; a group may occur in several runs. Per-state writerOrder values are unique.\n";
}

void GrhsimReadableStore::writeQuoted(std::ostream& out, std::string_view value) {
    quoted(out, value);
}

void GrhsimReadableStore::writeOpRef(std::ostream& out, const core::Graph& graph, core::OperationId op) {
    if (!op) { out << "none"; return; }
    out << "op" << op.index << '.' << op.generation << ' ';
    quoted(out, graph.operationDisplayName(op));
}

void GrhsimReadableStore::writeValueRef(std::ostream& out, const core::Graph& graph, core::ValueId value) {
    if (!value) { out << "none"; return; }
    out << 'v' << value.index << '.' << value.generation << ' ';
    quoted(out, graph.valueDisplayName(value));
}

void GrhsimReadableStore::writeGraph(std::ostream& out, const core::Graph& graph) const {
    out << "graph "; quoted(out, graph.symbol()); out << " id=" << graph.id().index << '.' << graph.id().generation << " {\n";
    out << "  metadata:\n";
    for (const auto& item : graph.metadata()) { out << "    " << item.key << " = "; attribute(out, item.value); out << '\n'; }
    out << "  declaration-anchors:\n";
    for (const auto symbol : graph.declaredSymbols()) {
        out << "    "; quoted(out, graph.symbolText(symbol)); out << '\n';
    }
    out << "  generate-groups:\n";
    for (const auto& group : graph.generateGroups()) {
        out << "    scope="; quoted(out, graph.symbolText(group.scope));
        out << " name="; quoted(out, graph.symbolText(group.name)); out << '\n';
        for (std::size_t i = 0; i < group.symbols.size(); ++i) {
            out << "      iteration[" << i << "] "; quoted(out, graph.symbolText(group.symbols[i])); out << '\n';
        }
    }
    out << "  ports:\n";
    const auto ports = [&](std::string_view direction, const auto& ports) {
        for (const auto& port : ports) {
            out << "    " << direction << ' '; quoted(out, port.name);
            out << " -> "; writeValueRef(out, graph, port.value); out << '\n';
        }
    };
    ports("input", graph.inputPorts()); ports("output", graph.outputPorts());
    for (const auto& port : graph.inoutPorts()) {
        out << "    inout "; quoted(out, port.name); out << " in="; writeValueRef(out, graph, port.in);
        out << " out="; writeValueRef(out, graph, port.out); out << " oe="; writeValueRef(out, graph, port.oe); out << '\n';
    }
    std::map<std::vector<std::string>, std::size_t> origins;
    for (const auto op : graph.operations())
        if (const auto paths = core::detail::getOriginModules(graph, op); paths && !paths->empty()) origins.try_emplace(*paths, origins.size());
    out << "  origin-sets:\n";
    out << "    # Defining module instance paths; shared logic can have several origins. Lists are pooled without truncation.\n";
    for (const auto& [paths, id] : origins) { out << "    origin-set[" << id << "] = "; attribute(out, paths); out << '\n'; }
    writeGraphDetails(out, graph);
    out << "  values:\n";
    for (const auto value : graph.values()) {
        out << "    "; writeValueRef(out, graph, value); out << " : "; type(out, graph.valueLogicalType(value));
        out << " def="; writeOpRef(out, graph, graph.valueDef(value)); out << '\n';
        source(out, graph.valueSrcLoc(value), "      ");
    }
    out << "  operations:\n";
    for (const auto op : graph.operations()) {
        out << "    "; writeOpRef(out, graph, op);
        out << " kind=" << core::toString(graph.opKind(op)) << " effect=" << effectName(core::operationEffect(graph, op)) << '\n';
        if (const auto paths = core::detail::getOriginModules(graph, op); paths && !paths->empty()) out << "      origin-set[" << origins.at(*paths) << "]\n";
        else out << "      origin: unavailable\n";
        source(out, graph.opSrcLoc(op), "      ");
        writeOperationDetails(out, graph, op);
        if (graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::registerDecl || graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::latch) {
            out << "      state-type: "; type(out, dialect::grh::stateLogicalType(graph, op)); out << '\n';
        }
        const auto operands = graph.opOperands(op);
        for (std::size_t i = 0; i < operands.size(); ++i) {
            out << "      operand[" << i << "] " << operandRole(graph, op, i) << " = ";
            writeValueRef(out, graph, operands[i]); out << " : "; type(out, graph.valueLogicalType(operands[i])); out << '\n';
        }
        const auto results = graph.opResults(op);
        for (std::size_t i = 0; i < results.size(); ++i) {
            out << "      result[" << i << "] = "; writeValueRef(out, graph, results[i]);
            out << " : "; type(out, graph.valueLogicalType(results[i])); out << '\n';
        }
        for (const auto item : graph.opAttrRange(op)) {
            if (item.key() == core::detail::kOriginModulesKey && item.value().kind() == core::AttrValueKind::StringList) continue;
            out << "      attr " << item.key() << " = "; attribute(out, item.value()); out << '\n';
        }
    }
    out << "}\n\n";
}

void GrhsimReadableStore::writeDesign(std::ostream& out, const core::Design& design,
                            std::span<const core::Graph* const> tops) const {
    out << "# Wolvrix readable GRH inspection v1\n";
    out << "# Entity IDs (op<index>.<generation>, v<index>.<generation>) identify this graph snapshot.\n";
    out << "# This is an inspection view; use GRH JSON for round-trip persistence.\n";
    out << "tops:"; for (const auto* top : tops) { out << ' '; quoted(out, top->symbol()); } out << "\n\n";
    writePrelude(out);
    std::vector<const core::Graph*> graphs;
    for (const auto& [symbol, graph] : design.graphs()) graphs.push_back(graph.get());
    std::sort(graphs.begin(), graphs.end(), [](const auto* left, const auto* right) { return left->symbol() < right->symbol(); });
    for (const auto* graph : graphs) writeGraph(out, *graph);
}

std::optional<std::string> GrhsimReadableStore::storeToString(const core::Design& design, const core::StoreOptions& options) {
    const auto tops = resolveTopGraphs(design, options);
    if (!validateTopGraphs(tops)) return std::nullopt;
    try {
        std::ostringstream out;
        writeDesign(out, design, tops);
        return out.str();
    } catch (const std::exception& error) {
        reportError("Failed to serialize readable design: " + std::string(error.what()));
        return std::nullopt;
    }
}

core::StoreResult GrhsimReadableStore::storeImpl(const core::Design& design, std::span<const core::Graph* const> topGraphs,
                                const core::StoreOptions& options) {
    core::StoreResult result;
    const auto path = resolveOutputDir(options) / options.outputFilename.value_or("design.grh.txt");
    auto out = openOutputFile(path);
    if (!out) { result.success = false; return result; }
    try {
        writeDesign(*out, design, topGraphs);
        out->flush();
        if (!*out) throw std::runtime_error("Failed to write readable design file");
        result.artifacts.push_back(path.string());
    } catch (const std::exception& error) {
        reportError("Failed to serialize readable design: " + std::string(error.what()), path.string());
        result.success = false;
    }
    return result;
}

} // namespace wolvrix::lib::emit
