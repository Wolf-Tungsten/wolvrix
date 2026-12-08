#include "structure.hpp"

#include "core/detail/firrtl_provenance.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "dialect/grhsim/ops.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <map>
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

struct Origin {
    std::string instance;
    std::string name;
};

Origin operationOrigin(const Graph& graph, OperationId operation)
{
    Origin origin;
    const auto attrs = graph.opAttrRange(operation);
    // The pooled provenance gives actual module instances even when a value
    // is an aggregate leaf or a synthesized operation has no symbol.
    if (const auto provenance = attrs.find(detail::firrtlProvenanceKey)) {
        const auto sources = provenance->value().asStringList();
        if (sources.size() >= 5 && !sources[2].empty())
            origin.instance = relativeInstance(sources[2], graph.symbol());
    }
    if (origin.instance.empty()) {
        if (const auto instance = attrs.find(detail::firrtlInstanceKey)) {
            const auto path = instance->value().asString();
            const auto separator = path.find('\n');
            if (separator != std::string_view::npos)
                origin.instance = relativeInstance(path.substr(separator + 1), graph.symbol());
        }
    }
    if (origin.instance.empty()) {
        if (const auto modules = attrs.find(detail::kOriginModulesKey)) {
            const auto paths = modules->value().asStringList();
            if (!paths.empty() && !paths[0].empty())
                origin.instance = relativeInstance(paths[0], graph.symbol());
        }
    }
    if (const auto* tree = graph.semanticTree()) {
        for (const auto id : graph.opSemanticIds(operation)) {
            if (tree->contains(id)) {
                origin.name = tree->qualifiedName(id);
                break;
            }
        }
        if (origin.name.empty()) {
            for (const auto value : graph.opResults(operation)) {
                for (const auto id : graph.valueSemanticIds(value)) {
                    if (tree->contains(id)) {
                        origin.name = tree->qualifiedName(id);
                        break;
                    }
                }
                if (!origin.name.empty()) break;
            }
        }
    }
    if (origin.name.empty()) {
        if (const auto sources = attrs.find(simplify::sourceAttr)) {
            const auto paths = sources->value().asStringList();
            if (!paths.empty()) origin.name = paths[0];
        }
    }
    if (origin.name.empty()) {
        for (const auto value : graph.opResults(operation)) {
            const auto name = graph.symbolText(graph.valueSymbol(value));
            if (!name.empty()) {
                origin.name = normalizePath(name);
                break;
            }
        }
    }
    if (origin.name.empty())
        origin.name = normalizePath(graph.symbolText(graph.operationSymbol(operation)));
    if (origin.instance.empty()) {
        origin.instance = symbolInstance(graph.symbolText(graph.operationSymbol(operation)), graph.symbol());
        for (const auto value : graph.opResults(operation)) {
            if (!origin.instance.empty()) break;
            origin.instance = symbolInstance(graph.symbolText(graph.valueSymbol(value)), graph.symbol());
        }
        if (origin.instance.empty()) origin.instance = unattributed;
    }
    if (origin.name.empty())
        origin.name = graph.operationDisplayName(operation);
    return origin;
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

} // namespace

void writeStructureStats(const std::filesystem::path& directory, const Graph& graph,
                         const Schedule& schedule, const Stats& stats,
                         std::size_t prefixDepth, std::string_view retainedInstance)
{
    std::filesystem::create_directories(directory);
    const auto membersPath = directory / "members.tsv";
    std::ofstream members(membersPath);
    requireOutput(members, membersPath);
    members << "operation_id\tsupernode_id\ttype\twidth\tname\tinstance_path\tnode_kind\n";

    // Cache compact instance IDs for member producers and aggregate at full
    // instance granularity before collapsing to the shared prefix depth.
    const auto operations = graph.operations();
    const auto maxOperation = operations.empty() ? 0 :
        std::ranges::max(operations, {}, &OperationId::index).index;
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
            const auto origin = operationOrigin(graph, operation);
            const auto scope = scopeId(origin.instance);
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
            writeTsvField(members, origin.name);
            members << '\t';
            writeTsvField(members, origin.instance);
            members << '\t' << kindName(node.kind) << '\n';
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
        const auto origin = operationOrigin(graph, state.declaration);
        ++scopes[scopeId(origin.instance)].values.state;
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
}

} // namespace wolvrix::lib::transform::partition
