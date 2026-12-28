#include "core/generation_options.hpp"
#include "structure.hpp"
#include "structure-phases.hpp"

#include "core/detail/firrtl_provenance.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "core/op_definition.hpp"
#include "dialect/grhsim/ops.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <map>
#include <numeric>
#include <ranges>
#include <stdexcept>
#include <unordered_map>

namespace wolvrix::lib::transform::partition {
namespace {
using namespace core;

constexpr std::string_view unattributed = "(unattributed)";
constexpr std::string_view topInstance = "(top)";

std::string normalizePath(std::string_view path)
{
    std::string result;
    result.reserve(path.size());
    for (std::size_t i = 0; i < path.size(); ++i) {
        if (path.substr(i).starts_with("__DOT__")) {
            result += '.';
            i += 6;
        } else {
            result += path[i] == '$' ? '.' : path[i];
        }
    }
    return result;
}

std::string relativeInstance(std::string_view path, std::string_view top)
{
    auto result = normalizePath(path);
    if (result == top)
        result.clear();
    else if (result.starts_with(top) && result.size() > top.size() && result[top.size()] == '.')
        result.erase(0, top.size() + 1);
    return result.empty() ? std::string(topInstance) : result;
}

std::string symbolInstance(std::string_view name, std::string_view top)
{
    // Flatten uses '$' between instances, whereas __DOT__ denotes aggregate
    // fields. A generated symbol supplies no source instance by itself.
    const auto separator = name.rfind('$');
    return separator == std::string_view::npos ? std::string{} : relativeInstance(name.substr(0, separator), top);
}

std::string operationInstance(const Graph& graph, OperationId operation)
{
    const auto attrs = graph.opAttrRange(operation);
    // The pooled provenance gives actual module instances even when a value
    // is an aggregate leaf or a synthesized operation has no symbol.
    if (const auto provenance = attrs.find(detail::firrtlProvenanceKey)) {
        const auto sources = provenance->value().asStringList();
        if (sources.size() >= 5 && !sources[2].empty())
            return relativeInstance(sources[2], graph.symbol());
    }
    if (const auto instance = attrs.find(detail::firrtlInstanceKey)) {
        const auto path = instance->value().asString();
        const auto separator = path.find('\n');
        if (separator != std::string_view::npos)
            return relativeInstance(path.substr(separator + 1), graph.symbol());
    }
    if (const auto modules = attrs.find(detail::kOriginModulesKey)) {
        const auto paths = modules->value().asStringList();
        if (!paths.empty() && !paths[0].empty())
            return relativeInstance(paths[0], graph.symbol());
    }
    if (auto instance = symbolInstance(graph.symbolText(graph.operationSymbol(operation)), graph.symbol());
        !instance.empty())
        return instance;
    for (const auto value : graph.opResults(operation))
        if (auto instance = symbolInstance(graph.symbolText(graph.valueSymbol(value)), graph.symbol());
            !instance.empty())
            return instance;
    return std::string(unattributed);
}

std::string operationName(const Graph& graph, OperationId operation)
{
    std::string name;
    if (const auto* tree = graph.semanticTree()) {
        for (const auto id : graph.opSemanticIds(operation)) {
            if (tree->contains(id)) {
                name = tree->qualifiedName(id);
                break;
            }
        }
        if (name.empty()) {
            for (const auto value : graph.opResults(operation)) {
                for (const auto id : graph.valueSemanticIds(value)) {
                    if (tree->contains(id)) {
                        name = tree->qualifiedName(id);
                        break;
                    }
                }
                if (!name.empty()) break;
            }
        }
        if (!name.empty()) return name;
    }
    const auto attrs = graph.opAttrRange(operation);
    if (const auto sources = attrs.find(simplify::sourceAttr)) {
        const auto paths = sources->value().asStringList();
        if (!paths.empty() && !paths[0].empty())
            return std::string(paths[0]);
    }
    for (const auto value : graph.opResults(operation))
        if (const auto symbol = graph.symbolText(graph.valueSymbol(value)); !symbol.empty())
            return normalizePath(symbol);
    name = normalizePath(graph.symbolText(graph.operationSymbol(operation)));
    return name.empty() ? graph.operationDisplayName(operation) : name;
}

std::string_view kindName(NodeKind kind)
{
    switch (kind) {
        case NodeKind::Combinational: return "combinational";
        case NodeKind::Write: return "write";
        case NodeKind::Call: return "call";
    }
    throw std::logic_error("Unknown Compute node kind");
}

int64_t operationWidth(const Graph& graph, OperationId operation)
{
    int64_t width = 0;
    for (const auto value : graph.opResults(operation))
        width += graph.valueWidth(value);
    const auto operands = graph.opOperands(operation);
    if (const auto data = dialect::grhsim::writerDataOperandIndex(graph.opKind(operation), operands.size()))
        width = graph.valueWidth(operands[*data]);
    return width;
}

void writeTsvField(std::ostream& output, std::string_view text)
{
    if (text.find_first_of("\t\r\n\"") == std::string_view::npos) {
        output << text;
        return;
    }
    output << '"';
    for (char ch : text) {
        if (ch == '"') output << '"';
        output << ch;
    }
    output << '"';
}

struct Counts {
    std::size_t state = 0;
    std::size_t data = 0;
    std::size_t total() const { return state + data; }
};

void writeCounts(std::ostream& output, const Counts& counts)
{
    output << "{\"state_read\": " << counts.state
           << ", \"excluding_state_read\": " << counts.data
           << ", \"including_state_read\": " << counts.total() << '}';
}

struct ModuleCounts {
    std::size_t members = 0;
    std::size_t nodes = 0;
    std::size_t crossInstance = 0;
    Counts values;
};

std::string prefix(std::string_view instance, std::size_t depth, std::string_view retained)
{
    if (!retained.empty() && (instance == retained ||
        (instance.starts_with(retained) && instance[retained.size()] == '.')))
        return std::string(retained);
    std::size_t end = 0;
    for (std::size_t i = 0; i < depth; ++i) {
        end = instance.find('.', end);
        if (end == std::string_view::npos) return std::string(instance);
        if (i + 1 < depth) ++end;
    }
    return std::string(instance.substr(0, end));
}

void requireOutput(const std::ofstream& stream, const std::filesystem::path& path)
{
    if (!stream) throw std::runtime_error("Cannot write partition structure statistics to " + path.string());
}

constexpr std::array<std::string_view, 21> histogramLabels = {
    "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12", "13", "14", "15",
    "16-20", "21-35", "36-64", "65-128", "129+"
};

std::size_t histogramIndex(std::size_t size)
{
    if (size <= 15) return size;
    if (size <= 20) return 16;
    if (size <= 35) return 17;
    if (size <= 64) return 18;
    if (size <= 128) return 19;
    return 20;
}

class PackingBlockers {
public:
    PackingBlockers(const StructureCrossValuePacking* packing, std::size_t capacity)
        : packing_(packing), capacity_(capacity), visited_(packing ? packing->nodes.size() : 0) {}

    std::string_view classify(OperationId producer, OperationId reader)
    {
        constexpr auto missing = StructureCrossValuePacking::missing;
        const auto left = ownerOf(producer);
        const auto right = ownerOf(reader);
        if (left == missing || right == missing || left > right)
            return "unmapped";
        const auto& nodes = packing_->nodes;
        const auto& first = nodes[left];
        const auto& last = nodes[right];
        if (first.box == last.box)
            return "post_pack_split";
        if (first.interval == missing || first.interval != last.interval)
            return "effect_interval";
        using Protection = StructureCrossValuePacking::Protection;
        if (first.protection != Protection::None || last.protection != Protection::None)
            return "protected";
        const auto weight = [&](uint32_t node) {
            return nodes[node].capacityThrough - (node ? nodes[node - 1].capacityThrough : 0);
        };
        const auto& readers = packing_->inlineReaders;
        const auto discount = readers.empty() ? 0 : std::ranges::equal_range(readers[left], right).size();
        if (weight(left) + weight(right) - discount > capacity_)
            return "capacity";
        if (first.run == last.run) {
            std::size_t spanWeight = last.capacityThrough - (left ? nodes[left - 1].capacityThrough : 0);
            if (!readers.empty()) {
                spanWeight = 0;
                for (auto node = right + 1; node-- > left && spanWeight <= capacity_;) {
                    spanWeight += weight(node);
                    spanWeight -= std::ranges::upper_bound(readers[node], right) - readers[node].begin();
                }
            }
            if (spanWeight <= capacity_)
                return "pack_cut";
        }
        const auto pair = (static_cast<uint64_t>(left) << 32) | right;
        auto [entry, inserted] = searched_.try_emplace(pair);
        if (inserted)
            entry->second = nonconsecutiveBlocker(left, right);
        return entry->second;
    }

    std::string_view privateProducerDecision(OperationId producer) const
    {
        if (ownerOf(producer) == StructureCrossValuePacking::missing)
            return "unknown";
        using Decision = StructureCrossValuePacking::PrivateProducerDecision;
        switch (packing_->operations[producer.index].privateDecision) {
            case Decision::Unknown: return "unknown";
            case Decision::SourceProtected: return "source_protected";
            case Decision::OtherUse: return "other_use";
            case Decision::SameOwner: return "same_owner";
            case Decision::DestinationProtected: return "destination_protected";
            case Decision::EffectInterval: return "effect_interval";
            case Decision::Capacity: return "capacity";
            case Decision::Moved: return "moved";
        }
        throw std::logic_error("Unknown private producer decision");
    }

    std::string_view protection(OperationId operation) const
    {
        const auto owner = ownerOf(operation);
        if (owner == StructureCrossValuePacking::missing)
            return "unmapped";
        using Protection = StructureCrossValuePacking::Protection;
        switch (packing_->nodes[owner].protection) {
            case Protection::None: return "none";
            case Protection::Decoder: return "decoder";
            case Protection::External: return "external";
            case Protection::Weight: return "weight";
            case Protection::Other: return "other";
        }
        throw std::logic_error("Unknown packing protection");
    }

private:
    uint32_t ownerOf(OperationId operation) const
    {
        if (packing_ && operation.index < packing_->operations.size()) {
            const auto& row = packing_->operations[operation.index];
            if (row.generation == operation.generation)
                return row.owner;
        }
        return StructureCrossValuePacking::missing;
    }

    std::string_view nonconsecutiveBlocker(uint32_t left, uint32_t right)
    {
        // A direct contraction creates a cycle only if there is also a
        // path through another owner. The compact order bounds the search.
        constexpr std::size_t edgeBudget = 1024;
        auto remaining = edgeBudget;
        ++query_;
        pending_.clear();
        pending_.push_back(left);
        while (!pending_.empty()) {
            const auto from = pending_.back();
            pending_.pop_back();
            for (const auto next : packing_->nodes[from].successors) {
                if (next > right)
                    break;
                if (!remaining--)
                    return "cycle_search_limit";
                if (next == right) {
                    if (from != left)
                        return "cycle";
                } else if (visited_[next] != query_) {
                    visited_[next] = query_;
                    pending_.push_back(next);
                }
            }
        }
        return packing_->nodes[left].run == packing_->nodes[right].run
            ? "pack_span_capacity" : "pack_disjoint_run";
    }

    const StructureCrossValuePacking* packing_;
    std::size_t capacity_;
    uint64_t query_ = 0;
    std::vector<uint64_t> visited_;
    std::vector<uint32_t> pending_;
    std::unordered_map<uint64_t, std::string_view> searched_;
};

void writeCrossValueStructure(const std::filesystem::path& directory, const Graph& graph,
                              const Schedule& schedule, uint32_t maxOperation)
{
    std::vector<NodeId> owners(static_cast<std::size_t>(maxOperation) + 1, noNode);
    for (NodeId node = 0; node < schedule.nodes.size(); ++node)
        for (const auto operation : schedule.nodes[node].members)
            owners[operation.index] = node;

    const auto values = graph.values();
    const auto maxValue = values.empty() ? 0 : std::ranges::max(values, {}, &ValueId::index).index;
    constexpr uint8_t phaseOrPort = 1, outputPort = 2, outputPhase = 4;
    std::vector<uint8_t> uses(static_cast<std::size_t>(maxValue) + 1);
    for (const auto& boundary : schedule.boundaries)
        if (boundary.event || boundary.output || boundary.nba)
            uses[boundary.value.index] |= phaseOrPort;
    for (const auto& port : graph.outputPorts())
        uses[port.value.index] |= outputPort;
    for (const auto& port : graph.inoutPorts()) {
        uses[port.out.index] |= outputPort;
        uses[port.oe.index] |= outputPort;
    }
    for (const auto operation : schedule.cones.output)
        for (const auto value : graph.opOperands(operation))
            uses[value.index] |= outputPhase;
    for (const auto operation : graph.operations())
        if (isDelayedDisplay(graph, operation))
            for (const auto value : graph.opOperands(operation).subspan(2))
                uses[value.index] |= outputPhase;

    // Inspect all results together and deduplicate by reader operation, so
    // reading one result twice or two results of one producer is still one use.
    const auto soleConsumer = [&](OperationId producer) -> OperationId {
        OperationId consumer;
        for (const auto result : graph.opResults(producer)) {
            if (uses[result.index] & phaseOrPort)
                return {};
            for (const auto& use : graph.valueUsers(result)) {
                if (owners[use.operation.index] == noNode || (consumer && consumer != use.operation))
                    return {};
                consumer = use.operation;
            }
        }
        return consumer;
    };
    constexpr uint8_t eligible = 1, pure = 2;
    std::vector<uint8_t> eligibility(owners.size());
    std::size_t producerOps = 0, crossProducerOps = 0, crossValues = 0;
    std::size_t pureProducerOps = 0, pureCrossProducerOps = 0, pureCrossValues = 0;
    for (NodeId node = 0; node < schedule.nodes.size(); ++node) {
        for (const auto operation : schedule.nodes[node].members) {
            const auto reader = soleConsumer(operation);
            if (!reader)
                continue;
            const bool crossing = owners[reader.index] != node;
            const bool pureProducer = operationEffect(graph, operation) == OpEffect::Pure;
            eligibility[operation.index] = eligible | (pureProducer ? pure : 0);
            ++producerOps;
            crossProducerOps += crossing;
            pureProducerOps += pureProducer;
            pureCrossProducerOps += pureProducer && crossing;
        }
    }

    const auto valuesPath = directory / "cross-values.tsv";
    std::ofstream output(valuesPath);
    requireOutput(output, valuesPath);
    output << "value_id\tproducer_op\tproducer_node\tcross_compute_nodes\tlocal_compute_reader"
              "\tcompute_reader_ops\tcross_write\tcross_call\tevent\toutput\tnba\tother_producer_use"
              "\tsole_compute_reader_op\tblocker\tcross_reader_nodes\tcompute_reader_op_ids"
              "\tsingle_reader_candidate\tproducer_node_members\tsole_reader_node_members"
              "\tpure_compute_endpoints\tprivate_producer_decision\toutput_port\toutput_phase"
              "\tsource_packing_protection\treader_packing_protection\n";
    PackingBlockers blockers(schedule.structureCrossValuePacking.get(), schedule.capacityLimit());
    std::vector<OperationId> readers;
    for (const auto& boundary : schedule.boundaries) {
        if (boundary.producer == noNode || boundary.consumers.empty())
            continue;
        const auto producer = graph.valueDef(boundary.value);
        const auto producerEligibility = eligibility[producer.index];
        const bool candidate = producerEligibility & eligible;
        crossValues += candidate;
        pureCrossValues += (producerEligibility & pure) != 0;
        readers.clear();
        bool localReader = false, crossWrite = false, crossCall = false;
        for (const auto& use : graph.valueUsers(boundary.value)) {
            const auto node = owners[use.operation.index];
            if (node == noNode || (use.operandIndex >= 2 && isDelayedDisplay(graph, use.operation)))
                continue;
            readers.push_back(use.operation);
            if (node == boundary.producer) {
                localReader = true;
            } else {
                const auto kind = graph.opKind(use.operation);
                crossWrite |= isWrite(kind);
                crossCall |= isCall(kind);
            }
        }
        std::ranges::sort(readers, {}, &OperationId::index);
        readers.erase(std::unique(readers.begin(), readers.end()), readers.end());
        const bool single = readers.size() == 1;
        const auto reader = single ? readers.front() : OperationId{};
        const auto& producerNode = schedule.nodes[boundary.producer];
        const auto* readerNode = single ? &schedule.nodes[owners[reader.index]] : nullptr;
        const bool pureEndpoints = single && producerNode.kind == NodeKind::Combinational &&
            readerNode->kind == NodeKind::Combinational && operationEffect(graph, producer) == OpEffect::Pure &&
            operationEffect(graph, reader) == OpEffect::Pure;
        const bool otherProducerUse = single && !candidate;
        std::string_view blocker = "-";
        if (single && !crossWrite && !crossCall && !boundary.event && !boundary.output && !boundary.nba)
            blocker = otherProducerUse ? "other_producer_use" : blockers.classify(producer, reader);
        output << boundary.value.index << '\t' << producer.index << '\t' << boundary.producer << '\t'
               << boundary.consumers.size() << '\t' << localReader << '\t' << readers.size() << '\t'
               << crossWrite << '\t' << crossCall << '\t' << boundary.event << '\t' << boundary.output << '\t'
               << boundary.nba << '\t' << otherProducerUse << '\t' << reader.index << '\t' << blocker << '\t';
        for (std::size_t i = 0; i < boundary.consumers.size(); ++i)
            output << (i ? "," : "") << boundary.consumers[i];
        output << '\t';
        for (std::size_t i = 0; i < readers.size(); ++i)
            output << (i ? "," : "") << readers[i].index;
        output << '\t' << candidate << '\t' << producerNode.members.size() << '\t'
               << (readerNode ? readerNode->members.size() : 0) << '\t' << pureEndpoints << '\t'
               << blockers.privateProducerDecision(producer) << '\t'
               << ((uses[boundary.value.index] & outputPort) != 0) << '\t'
               << ((uses[boundary.value.index] & outputPhase) != 0) << '\t'
               << blockers.protection(producer) << '\t' << (single ? blockers.protection(reader) : "-") << '\n';
    }
    output.close();
    requireOutput(output, valuesPath);

    const auto candidatesPath = directory / "single-reader-operations.tsv";
    std::ofstream candidates(candidatesPath);
    requireOutput(candidates, candidatesPath);
    candidates << "metric\tcount\n"
               << "eligible_producer_ops\t" << producerOps << '\n'
               << "eligible_cross_producer_ops\t" << crossProducerOps << '\n'
               << "eligible_cross_values\t" << crossValues << '\n'
               << "pure_eligible_producer_ops\t" << pureProducerOps << '\n'
               << "pure_eligible_cross_producer_ops\t" << pureCrossProducerOps << '\n'
               << "pure_eligible_cross_values\t" << pureCrossValues << '\n';
    candidates.close();
    requireOutput(candidates, candidatesPath);
}

} // namespace

std::string statePath(const core::Graph& graph, core::OperationId declaration)
{
    // Import records qualified semantic names in sourceAttr before dropping the tree.
    auto name = operationName(graph, declaration);
    const auto root = core::SemanticTree::escapeName(graph.symbol()) + ".";
    // scalarStateNames() appends $<flat leaf> when splitting a static array,
    // while sourceAttr still names the whole array. Require a matching stem
    // so an unrelated generated symbol cannot override a semantic path.
    const auto symbol = graph.symbolText(graph.operationSymbol(declaration));
    if (const auto split = symbol.rfind('$'); split != std::string_view::npos) {
        const auto index = symbol.substr(split + 1);
        if (!index.empty() && index.find_first_not_of("0123456789") == std::string_view::npos) {
            const auto stem = normalizePath(symbol.substr(0, split));
            if (name == stem || name == root + stem || name == normalizePath(symbol))
                return root + stem + "[" + std::string(index) + "]";
        }
    }
    if (name.starts_with(root)) return name;
    if (name.find('.') == std::string::npos) {
        const auto instance = operationInstance(graph, declaration);
        if (instance != topInstance && instance != unattributed)
            name = instance + "." + name;
    }
    return root + name;
}

bool crossValueStructureEnabled()
{
    const char* enabled = core::generationOption("structure-cross-values");
    return enabled && std::string_view(enabled) == "1";
}

struct StructurePhases::Instances {
    struct Scope {
        std::string_view name;
        std::vector<std::size_t> containedBy;
        std::size_t votes = 0;
    };

    struct PhaseCounts {
        std::size_t members = 0;
        std::size_t majority = 0;
        std::size_t pure = 0;
        std::size_t cross = 0;
        std::size_t nodeMembers = 0;
    };

    static constexpr uint32_t unknownScope = UINT32_MAX;
    const Graph& graph;
    std::vector<std::string> paths;
    std::ofstream counts;
    std::ofstream examples;
    std::map<std::string, uint32_t, std::less<>> scopeIds;
    std::vector<Scope> scopes;
    std::vector<uint32_t> operationScopes;

    Instances(const Graph& graph, const char* countsPath, const char* examplesPath) : graph(graph)
    {
        const char* configuredPaths = core::generationOption("structure-instances");
        std::string_view rest = configuredPaths ? configuredPaths : "";
        for (;;) {
            const auto comma = rest.find(',');
            const auto path = rest.substr(0, comma);
            if (path.empty() || std::ranges::find(paths, path) != paths.end())
                throw std::invalid_argument("Expected distinct instance paths in WOLVRIX_GRHSIM_STRUCTURE_INSTANCES");
            paths.emplace_back(path);
            if (comma == std::string_view::npos) break;
            rest.remove_prefix(comma + 1);
        }
        if (countsPath) {
            counts.open(countsPath, std::ios::app);
            requireOutput(counts, countsPath);
            if (counts.tellp() == 0)
                counts << "phase\tinstance_path\tnodes_majority\tnodes_pure\tnodes_cross\tnodes_touched\tmembers\n";
        }
        if (examplesPath) {
            examples.open(examplesPath, std::ios::app);
            requireOutput(examples, examplesPath);
            if (examples.tellp() == 0)
                examples << "phase\toperation_id\tsupernode_id\tnode_members\ttype\twidth\tname\tinstance_path"
                            "\teffect_interval\twake_source_0\twake_source_1\twake_source_2\twake_source_3"
                            "\tdecode_family\tnode_kind\n";
        }
        const auto operations = graph.operations();
        const auto maxIndex = operations.empty() ? 0 : std::ranges::max(operations, {}, &OperationId::index).index;
        operationScopes.resize(static_cast<std::size_t>(maxIndex) + 1, unknownScope);
    }

    uint32_t scopeFor(OperationId operation)
    {
        // Writer legalization can create additional operations between snapshots.
        if (operation.index >= operationScopes.size())
            operationScopes.resize(static_cast<std::size_t>(operation.index) + 1, unknownScope);
        auto& cached = operationScopes[operation.index];
        if (cached != unknownScope)
            return cached;
        const auto [entry, inserted] = scopeIds.try_emplace(operationInstance(graph, operation), scopes.size());
        if (inserted) {
            auto& scope = scopes.emplace_back(Scope{entry->first, {}});
            for (std::size_t i = 0; i < paths.size(); ++i) {
                const std::string_view path = paths[i];
                if (path == "*" || scope.name == path ||
                    (scope.name.starts_with(path) && scope.name[path.size()] == '.'))
                    scope.containedBy.push_back(i);
            }
        }
        return cached = entry->second;
    }

    void writeCounts(std::string_view phase, const std::vector<PhaseCounts>& totals)
    {
        for (std::size_t i = 0; i < paths.size(); ++i) {
            counts << phase << '\t';
            writeTsvField(counts, paths[i]);
            const auto& row = totals[i];
            counts << '\t' << row.majority << '\t' << row.pure << '\t' << row.cross
                   << '\t' << row.pure + row.cross << '\t' << row.members << '\n';
        }
        counts.flush();
        if (!counts)
            throw std::runtime_error("Cannot write partition instance phase counts");
    }

    template <class Operations>
    void recordOperations(std::string_view phase, Operations operations)
    {
        if (!counts.is_open()) return;
        std::vector<PhaseCounts> totals(paths.size());
        for (const auto operation : operations)
            for (const auto instance : scopes[scopeFor(operation)].containedBy) {
                ++totals[instance].members;
                ++totals[instance].majority;
                ++totals[instance].pure;
            }
        writeCounts(phase, totals);
    }

    template <class Members>
    void recordNodes(std::string_view phase, std::size_t nodeCount, const Members& members)
    {
        if (!counts.is_open()) return;
        std::vector<PhaseCounts> totals(paths.size());
        std::vector<uint32_t> voted;
        std::vector<std::size_t> touched;
        for (NodeId node = 0; node < nodeCount; ++node) {
            const auto operations = members(node);
            if (operations.empty()) continue;
            voted.clear();
            touched.clear();
            for (const auto operation : operations) {
                const auto scope = scopeFor(operation);
                if (!scopes[scope].votes++)
                    voted.push_back(scope);
            }
            auto majority = voted.front();
            for (const auto scopeId : voted) {
                const auto& scope = scopes[scopeId];
                const auto& previous = scopes[majority];
                if (scope.votes > previous.votes || (scope.votes == previous.votes && scope.name < previous.name))
                    majority = scopeId;
                for (const auto instance : scope.containedBy) {
                    auto& total = totals[instance];
                    if (!total.nodeMembers) touched.push_back(instance);
                    total.nodeMembers += scope.votes;
                }
            }
            for (const auto instance : scopes[majority].containedBy)
                ++totals[instance].majority;
            for (const auto instance : touched) {
                auto& total = totals[instance];
                total.members += total.nodeMembers;
                if (total.nodeMembers == operations.size())
                    ++total.pure;
                else
                    ++total.cross;
                total.nodeMembers = 0;
            }
            for (const auto scope : voted)
                scopes[scope].votes = 0;
        }
        writeCounts(phase, totals);
    }

    template <class Members>
    void recordExamples(std::string_view phase, std::span<const Node> nodes, const Members& members,
                        bool detailed = false, const std::function<InitialSource(OperationId)>& source = {})
    {
        if (!examples.is_open()) return;
        for (NodeId nodeId = 0; nodeId < nodes.size(); ++nodeId) {
            const auto& node = nodes[nodeId];
            const auto operations = members(nodeId);
            for (const auto operation : operations) {
                const auto& scope = scopes[scopeFor(operation)];
                if (scope.containedBy.empty()) continue;
                examples << phase << '\t' << operation.index << '\t' << nodeId << '\t' << operations.size();
                if (detailed) {
                    examples << '\t' << toString(graph.opKind(operation)) << '\t'
                             << operationWidth(graph, operation) << '\t';
                    writeTsvField(examples, operationName(graph, operation));
                    examples << '\t';
                    writeTsvField(examples, scope.name);
                    if (source) {
                        const auto initial = source(operation);
                        examples << '\t' << initial.interval;
                        for (const auto lane : initial.fingerprint)
                            examples << '\t' << lane;
                    } else {
                        examples << "\t\t\t\t\t";
                    }
                    examples << '\t';
                    if (node.decodeFamily) examples << *node.decodeFamily;
                } else {
                    examples << "\t\t\t\t\t\t\t\t\t\t";
                }
                examples << '\t' << kindName(node.kind) << '\n';
            }
        }
        examples.flush();
        if (!examples)
            throw std::runtime_error("Cannot write partition phase examples");
    }
};

StructurePhases::StructurePhases(const Graph& graph)
{
    if (const char* path = core::generationOption("structure-phases"); path && *path) {
        output_.open(path, std::ios::app);
        if (!output_)
            throw std::runtime_error("Cannot open partition structure phase output");
    }
    const auto* counts = core::generationOption("structure-instance-phases");
    const auto* examples = core::generationOption("structure-examples");
    if (counts && !*counts) counts = nullptr;
    if (examples && !*examples) examples = nullptr;
    if (counts || examples)
        instances_ = std::make_unique<Instances>(graph, counts, examples);
}

StructurePhases::~StructurePhases() = default;

void StructurePhases::record(std::string_view phase, std::size_t count)
{
    if (output_.is_open()) {
        output_ << phase << '\t' << count << '\n';
        output_.flush();
        if (!output_)
            throw std::runtime_error("Cannot write partition structure phase output");
    }
}

void StructurePhases::record(std::string_view phase, const Schedule& schedule)
{
    record(phase, schedule.nodes);
}

void StructurePhases::record(std::string_view phase, std::span<const Node> nodes)
{
    if (output_.is_open())
        record(phase, std::ranges::count_if(nodes, [](const Node& node) { return !node.members.empty(); }));
    if (instances_)
        instances_->recordNodes(phase, nodes.size(), [&](NodeId node) {
            return std::span<const OperationId>(nodes[node].members);
        });
}

void StructurePhases::record(std::string_view phase, std::span<const OperationId> operations)
{
    record(phase, operations.size());
    if (instances_) instances_->recordOperations(phase, operations);
}

void StructurePhases::recordCones(const Cones& cones)
{
    const auto compute = [](const auto& entry) { return entry.second == Cone::Compute; };
    if (output_.is_open())
        record("classifyCones", std::ranges::count_if(cones.operations, compute));
    if (instances_) {
        instances_->recordOperations("partitionInput", instances_->graph.operations());
        instances_->recordOperations("classifyCones",
            cones.operations | std::views::filter(compute) | std::views::keys);
    }
}

void StructurePhases::recordOwned(std::string_view phase, const Schedule& schedule, std::span<const uint32_t> owners)
{
    if (output_.is_open()) {
        std::vector<bool> live(schedule.nodes.size());
        for (const auto owner : owners)
            live[owner] = true;
        record(phase, std::ranges::count(live, true));
    }
    if (!instances_) return;
    // PrivateProducers updates owners before the next step rebuilds member lists.
    std::vector<std::size_t> offsets(schedule.nodes.size() + 1);
    for (const auto owner : owners)
        ++offsets[owner];
    std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
    std::vector<OperationId> operations(owners.size());
    for (std::size_t i = owners.size(); i > 0; --i)
        operations[--offsets[owners[i - 1]]] = schedule.units[i - 1];
    const auto members = [&](NodeId node) {
        return std::span<const OperationId>(operations).subspan(offsets[node], offsets[node + 1] - offsets[node]);
    };
    instances_->recordNodes(phase, schedule.nodes.size(), members);
    instances_->recordExamples(phase, schedule.nodes, members);
}

bool StructurePhases::hasExamples() const
{
    return instances_ && instances_->examples.is_open();
}

void StructurePhases::recordInitialExamples(const Schedule& schedule,
                                           const std::function<InitialSource(OperationId)>& source)
{
    if (hasExamples())
        instances_->recordExamples("InitialCombinational", schedule.nodes, [&](NodeId node) {
            return std::span<const OperationId>(schedule.nodes[node].members);
        }, true, source);
}

bool StructurePhases::hasInitialSingletonCensus() const
{
    return output_.is_open();
}

void StructurePhases::recordInitialSingletons(const Schedule& schedule, std::span<const uint32_t> ordered,
                                              std::span<const std::size_t> weights, std::size_t sourceCount,
                                              const std::function<InitialUnit(uint32_t)>& describe,
                                              const std::function<uint32_t(OperationId)>& position)
{
    enum class Reason { DifferentSources, EffectInterval, Capacity, External, Decoder, ProtectedNeighbor, Count };
    constexpr std::array labels{
        "different_sources", "effect_interval", "capacity", "external", "decoder", "protected_neighbor"
    };
    constexpr auto reasonCount = static_cast<std::size_t>(Reason::Count);
    static_assert(labels.size() == reasonCount);
    std::array<std::size_t, reasonCount> counts{};

    const auto sameKey = [](const auto& left, const auto& right) {
        return left.interval == right.interval && left.source == right.source;
    };
    std::vector<uint8_t> occurrences(sourceCount);
    std::vector<bool> sameIntervalPeer(schedule.units.size());
    for (std::size_t first = 0; first < ordered.size();) {
        const auto unit = describe(ordered[first]);
        auto end = first + 1;
        while (end < ordered.size() && sameKey(unit, describe(ordered[end])))
            ++end;
        // Only distinguish unique sources from sets shared by multiple operations.
        auto& count = occurrences[unit.source];
        count = std::min<std::size_t>(2, count + end - first);
        if (end - first > 1)
            for (const auto index : ordered.subspan(first, end - first))
                sameIntervalPeer[index] = true;
        first = end;
    }

    const auto& nodes = schedule.nodes;
    const auto capacity = schedule.capacityLimit();
    const auto blockedByCapacity = [&](NodeId left, NodeId right) {
        if (nodes[left].decodeFamily || nodes[right].decodeFamily)
            return false;
        const auto previous = describe(position(nodes[left].members.front()));
        const auto next = describe(position(nodes[right].members.front()));
        if (previous.external || next.external || !sameKey(previous, next))
            return false;
        return previous.weight > capacity || (!schedule.unboundedSameSource &&
               (weights[left] > capacity || next.weight > capacity - weights[left]));
    };

    const auto classify = [&](NodeId node) {
        const auto index = position(nodes[node].members.front());
        const auto unit = describe(index);
        if (unit.external)
            return Reason::External;
        if (nodes[node].decodeFamily)
            return Reason::Decoder;
        if (occurrences[unit.source] == 1)
            return Reason::DifferentSources;
        if (!sameIntervalPeer[index])
            return Reason::EffectInterval;
        if ((node > 0 && blockedByCapacity(node - 1, node)) ||
            (node + 1 < nodes.size() && blockedByCapacity(node, node + 1)))
            return Reason::Capacity;
        // A same-key peer exists, yet no neighboring ordinary node was stopped by capacity.
        return Reason::ProtectedNeighbor;
    };
    for (NodeId node = 0; node < nodes.size(); ++node)
        if (nodes[node].members.size() == 1)
            ++counts[static_cast<std::size_t>(classify(node))];

    const auto path = std::filesystem::path(core::generationOption("structure-phases")).parent_path() /
                      "initial-singletons.tsv";
    std::ofstream output(path);
    requireOutput(output, path);
    output << "reason\tsupernodes\n";
    for (std::size_t i = 0; i < labels.size(); ++i)
        output << labels[i] << '\t' << counts[i] << '\n';
    output << "total\t" << std::accumulate(counts.begin(), counts.end(), std::size_t{0}) << '\n';
    output.flush();
    requireOutput(output, path);
}

void StructurePhases::recordFinal(const Schedule& schedule)
{
    if (!instances_) return;
    const auto members = [&](NodeId node) { return std::span<const OperationId>(schedule.nodes[node].members); };
    instances_->recordNodes("collectStats", schedule.nodes.size(), members);
    instances_->recordExamples("collectStats", schedule.nodes, members);
}

void writeStructureStats(const std::filesystem::path& directory, const Graph& graph,
                         const Schedule& schedule, const Stats& stats,
                         std::size_t prefixDepth, std::string_view retainedInstance)
{
    std::filesystem::create_directories(directory);
    const auto membersPath = directory / "members.tsv";
    std::ofstream members(membersPath);
    requireOutput(members, membersPath);
    const bool semantic = schedule.partitionMode == PartitionMode::Semantic;
    members << "operation_id\tsupernode_id\ttype\twidth\tname\tinstance_path\tnode_kind";
    if (semantic) members << "\tsemantic_node_id";
    members << '\n';

    // Cache compact instance IDs for member producers and aggregate at full
    // instance granularity before collapsing to the shared prefix depth.
    const auto operations = graph.operations();
    const auto maxOperation = operations.empty() ? 0 :
        std::ranges::max(operations, {}, &OperationId::index).index;
    std::vector<OperationId> semanticRoots;
    if (semantic) {
        semanticRoots.resize(static_cast<std::size_t>(maxOperation) + 1);
        for (std::size_t i = 0; i < schedule.units.size(); ++i)
            semanticRoots[schedule.units[i].index] = schedule.units.at(schedule.semanticOwners.at(i));
    }
    std::vector<uint32_t> operationScopes(static_cast<std::size_t>(maxOperation) + 1);
    std::map<std::string, uint32_t, std::less<>> scopeIds;
    std::vector<std::string_view> scopeNames;
    std::vector<ModuleCounts> scopes;
    const auto scopeId = [&](std::string_view instance) {
        const auto [it, inserted] = scopeIds.try_emplace(std::string(instance), scopes.size());
        if (inserted) {
            scopeNames.push_back(it->first);
            scopes.emplace_back();
        }
        return it->second;
    };
    const auto missingScope = scopeId(unattributed);
    std::ranges::fill(operationScopes, missingScope);
    std::size_t membersTotal = 0, maxMembers = 0, writeNodes = 0, callNodes = 0;
    std::array<std::size_t, histogramLabels.size()> histogram{};
    std::map<std::string_view, std::size_t> types;
    std::unordered_map<uint32_t, std::size_t> votes;
    for (NodeId nodeId = 0; nodeId < schedule.nodes.size(); ++nodeId) {
        const auto& node = schedule.nodes[nodeId];
        const auto size = node.members.size();
        membersTotal += size;
        maxMembers = std::max(maxMembers, size);
        ++histogram[histogramIndex(size)];
        votes.clear();
        bool hasWrite = false, hasCall = false;
        for (const auto operation : node.members) {
            const auto instance = operationInstance(graph, operation);
            const auto scope = scopeId(instance);
            operationScopes[operation.index] = scope;
            ++scopes[scope].members;
            ++votes[scope];
            const auto kind = graph.opKind(operation);
            hasWrite |= isWrite(kind);
            hasCall |= isCall(kind);
            const auto type = toString(kind);
            ++types[type];
            members << operation.index << '\t' << nodeId << '\t' << type << '\t'
                    << operationWidth(graph, operation) << '\t';
            writeTsvField(members, operationName(graph, operation));
            members << '\t';
            writeTsvField(members, instance);
            members << '\t' << kindName(node.kind);
            if (semantic) members << '\t' << semanticRoots[operation.index].index;
            members << '\n';
        }
        writeNodes += hasWrite;
        callNodes += hasCall;
        const auto majority = std::ranges::min_element(votes, [&](const auto& left, const auto& right) {
            return left.second != right.second ? left.second > right.second :
                scopeNames[left.first] < scopeNames[right.first];
        });
        auto& owner = scopes[majority == votes.end() ? missingScope : majority->first];
        ++owner.nodes;
        owner.crossInstance += votes.size() > 1;
    }
    members.close();
    requireOutput(members, membersPath);

    Counts values, valueReaders, directed;
    // Boundary rows already have distinct Compute reader IDs, so ordinary
    // value and value-reader counts need no extra per-value set. Only the
    // directed node pairs need deduplication across boundary rows.
    std::vector<uint64_t> dataPairs;
    dataPairs.reserve(stats.edges);
    for (const auto& boundary : schedule.boundaries) {
        if (boundary.producer == noNode || boundary.consumers.empty()) continue;
        ++values.data;
        valueReaders.data += boundary.consumers.size();
        const auto producer = graph.valueDef(boundary.value);
        ++scopes[operationScopes[producer.index]].values.data;
        for (const auto reader : boundary.consumers) {
            dataPairs.push_back((static_cast<uint64_t>(boundary.producer) << 32) |
                                static_cast<uint64_t>(reader));
        }
    }
    std::ranges::sort(dataPairs);
    directed.data = std::ranges::unique(dataPairs).begin() - dataPairs.begin();
    // State declarations live outside Compute. Treat each declaration as a
    // separate source for its readers. A memory/array with multiple read
    // ports contributes one value, and one pair per reader Compute node.
    for (const auto& state : schedule.states) {
        if (state.readers.empty()) continue;
        ++values.state;
        valueReaders.state += state.readers.size();
        directed.state += state.readers.size();
        ++scopes[scopeId(operationInstance(graph, state.declaration))].values.state;
    }

    std::map<std::string, ModuleCounts> buckets;
    std::size_t crossInstanceNodes = 0;
    for (std::size_t i = 0; i < scopes.size(); ++i) {
        const auto& from = scopes[i];
        if (!from.members && !from.nodes && !from.values.total()) continue;
        auto& to = buckets[prefix(scopeNames[i], prefixDepth, retainedInstance)];
        to.members += from.members;
        to.nodes += from.nodes;
        to.crossInstance += from.crossInstance;
        to.values.state += from.values.state;
        to.values.data += from.values.data;
        crossInstanceNodes += from.crossInstance;
    }
    const auto modulesPath = directory / "modules.tsv";
    std::ofstream modules(modulesPath);
    requireOutput(modules, modulesPath);
    modules << "instance_path\tmember_nodes\tsupernodes\tcross_instance_supernodes\txv\txv_including_state_read"
            << "\txv_excluding_state_read\txv_state_read\tfinal_graph_member_nodes\tfinal_graph_supernodes"
            << "\tfinal_graph_cross_instance_supernodes\n";
    std::vector<std::pair<std::string_view, const ModuleCounts*>> rows;
    for (const auto& [instance, counts] : buckets)
        rows.emplace_back(instance, &counts);
    std::ranges::sort(rows, [](const auto& left, const auto& right) {
        return left.second->nodes != right.second->nodes ? left.second->nodes > right.second->nodes :
            left.first < right.first;
    });
    for (const auto& [instance, counts] : rows) {
        writeTsvField(modules, instance);
        modules << '\t' << counts->members << '\t' << counts->nodes << '\t' << counts->crossInstance
                << '\t' << counts->values.total() << '\t' << counts->values.total() << '\t'
                << counts->values.data << '\t' << counts->values.state << '\t' << counts->members
                << '\t' << counts->nodes << '\t' << counts->crossInstance << '\n';
    }
    modules.close();
    requireOutput(modules, modulesPath);

    const auto structurePath = directory / "structure.json";
    std::ofstream output(structurePath);
    requireOutput(output, structurePath);
    output << "{\n  \"schema_version\": 1,\n  \"capacity\": " << schedule.capacity
           << ",\n  \"sn\": {\"main_stage\": \"collectStats\", \"main\": " << schedule.nodes.size()
           << ", \"final_graph\": " << schedule.nodes.size() << ", \"combinational\": " << stats.combinational
           << ", \"writes\": " << stats.writes << ", \"calls\": " << stats.calls << "},\n"
           << "  \"members\": {\"supernodes\": " << schedule.nodes.size() << ", \"total_nodes\": " << membersTotal
           << ", \"singleton_supernodes\": " << histogram[1] << ", \"supernodes_with_write\": " << writeNodes
           << ", \"supernodes_with_special\": " << callNodes << ", \"supernodes_with_call\": " << callNodes
           << ", \"max_members\": " << maxMembers << ", \"member_histogram\": {";
    for (std::size_t i = 0; i < histogram.size(); ++i)
        output << (i ? ", " : "") << '"' << histogramLabels[i] << "\": " << histogram[i];
    output << "}, \"nodes_by_type\": {";
    bool first = true;
    for (const auto& [name, count] : types) {
        output << (first ? "" : ", ") << '"' << name << "\": " << count;
        first = false;
    }
    output << "}},\n  \"xv\": {\"unique_values\": ";
    writeCounts(output, values);
    output << ", \"value_reader_supernode_pairs\": ";
    writeCounts(output, valueReaders);
    output << ", \"directed_supernode_pairs\": ";
    writeCounts(output, directed);
    output << "},\n  \"xv_main\": \"xv.unique_values.including_state_read\",\n"
           << "  \"modules\": {\"prefix_depth\": " << prefixDepth << ", \"retained_instance\": ";
    if (retainedInstance.empty()) output << "null";
    else output << '"' << retainedInstance << '"';
    output << ", \"instance_rows\": " << buckets.size() << ", \"cross_instance_supernodes\": " << crossInstanceNodes
           << ", \"unattributed_members\": " << scopes[missingScope].members << "}\n}\n";
    output.close();
    requireOutput(output, structurePath);
    if (crossValueStructureEnabled())
        writeCrossValueStructure(directory, graph, schedule, maxOperation);
}

} // namespace wolvrix::lib::transform::partition
