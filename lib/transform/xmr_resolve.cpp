#include "transform/xmr_resolve.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "input_validation.hpp"
#include "ingest/node_attributes.hpp"
#include "transform/node_evolution.hpp"

#include "core/wolvrix.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wolvrix::lib::transform
{

    namespace
    {
        using PortNameCache = std::unordered_map<std::string, std::unordered_map<std::string, std::string>>;

        std::vector<std::string> splitPath(std::string_view path)
        {
            std::vector<std::string> out;
            std::string current;
            for (char ch : path)
            {
                if (ch == '.')
                {
                    if (!current.empty())
                    {
                        out.push_back(current);
                        current.clear();
                    }
                    continue;
                }
                current.push_back(ch);
            }
            if (!current.empty())
            {
                out.push_back(current);
            }
            return out;
        }

        std::string sanitizePath(std::string_view path)
        {
            std::string out;
            out.reserve(path.size());
            for (char ch : path)
            {
                if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                    (ch >= '0' && ch <= '9') || ch == '_')
                {
                    out.push_back(ch);
                }
                else
                {
                    out.push_back('_');
                }
            }
            if (out.empty())
            {
                out = "xmr";
            }
            return out;
        }

        std::string hashPath(std::string_view path)
        {
            const std::size_t hash = std::hash<std::string_view>{}(path);
            std::ostringstream oss;
            oss << std::hex << hash;
            return oss.str();
        }

        std::string makeUniqueSymbol(wolvrix::lib::core::Graph &graph, std::string base)
        {
            std::string candidate = base;
            int suffix = 0;
            while (graph.symbols().contains(candidate))
            {
                candidate = base + "_" + std::to_string(++suffix);
            }
            return candidate;
        }

        std::string getPortName(wolvrix::lib::core::Graph &graph, PortNameCache &cache,
                                std::string_view path, std::string_view prefix)
        {
            auto &graphMap = cache[graph.symbol()];
            auto it = graphMap.find(std::string(path));
            if (it != graphMap.end())
            {
                return it->second;
            }
            std::string base = "__";
            base.append(prefix);
            base.push_back('_');
            std::string sanitized = sanitizePath(path);
            if (sanitized.size() > 64)
            {
                sanitized = hashPath(path);
            }
            base.append(sanitized);
            std::string unique = makeUniqueSymbol(graph, base);
            graphMap.emplace(std::string(path), unique);
            return unique;
        }

        std::optional<std::string> getAttrString(const wolvrix::lib::core::Operation &op,
                                                 std::string_view key)
        {
            auto attr = op.attr(key);
            if (!attr)
            {
                return std::nullopt;
            }
            if (auto value = std::get_if<std::string>(&*attr))
            {
                return *value;
            }
            return std::nullopt;
        }

        std::optional<int64_t> getAttrInt(const wolvrix::lib::core::Operation &op,
                                          std::string_view key)
        {
            auto attr = op.attr(key);
            if (!attr)
            {
                return std::nullopt;
            }
            if (auto value = std::get_if<int64_t>(&*attr))
            {
                return *value;
            }
            return std::nullopt;
        }

        std::optional<bool> getAttrBool(const wolvrix::lib::core::Operation &op,
                                        std::string_view key)
        {
            auto attr = op.attr(key);
            if (!attr)
            {
                return std::nullopt;
            }
            if (auto value = std::get_if<bool>(&*attr))
            {
                return *value;
            }
            return std::nullopt;
        }

        std::vector<std::string> getAttrStrings(const wolvrix::lib::core::Operation &op,
                                                std::string_view key)
        {
            auto attr = op.attr(key);
            if (!attr)
            {
                return {};
            }
            if (auto values = std::get_if<std::vector<std::string>>(&*attr))
            {
                return *values;
            }
            return {};
        }

        std::optional<std::vector<std::string>> getAttrStringsOptional(const wolvrix::lib::core::Operation &op,
                                                                        std::string_view key)
        {
            auto attr = op.attr(key);
            if (!attr)
            {
                return std::nullopt;
            }
            if (auto values = std::get_if<std::vector<std::string>>(&*attr))
            {
                return *values;
            }
            return std::nullopt;
        }

        template <typename T>
        std::optional<core::AttrValueView::Borrowed<T>> getAttr(core::AttrRange attrs, std::string_view name)
        {
            const auto attr = attrs.find(name);
            return attr ? attr->value().get<T>() : std::nullopt;
        }

        struct InstanceRef
        {
            core::Graph* graph;
            core::OperationId opId;
        };

        struct InstancePorts
        {
            std::vector<std::string> names;
            std::unordered_map<std::string, std::size_t> indices;
            bool dirty = false;

            void append(std::string name)
            {
                indices.try_emplace(name, names.size());
                names.push_back(std::move(name));
                dirty = true;
            }

            void load(core::AttrRange attrs, std::string_view key)
            {
                const auto list = getAttr<std::vector<std::string>>(attrs, key).value_or(core::StringListView{});
                names.reserve(list.size());
                indices.reserve(list.size());
                for (const auto name : list)
                {
                    names.emplace_back(name);
                    indices.try_emplace(names.back(), names.size() - 1);
                }
            }
        };

        struct InstancePortCacheEntry
        {
            InstancePorts inputs;
            InstancePorts outputs;
            std::size_t inoutCount = 0;
        };

        int32_t normalizeWidth(int32_t width)
        {
            return width > 0 ? width : 1;
        }

    } // namespace

    XmrResolvePass::XmrResolvePass()
        : core::Pass("xmr-resolve", "xmr-resolve",
               "Resolve hierarchical references by adding ports and instance connections", detail::validateRtlInput)
    {
    }

    core::PassResult XmrResolvePass::run()
    {
        core::PassResult result;
        const std::size_t graphCount = design().graphs().size();
        std::vector<std::unique_ptr<SemanticNodeEvolution>> traces;
        for (const auto& entry : design().graphs())
        {
            if (!entry.second) continue;
            auto& graph = *entry.second;
            if (!graph.semanticExchangeObserver()) continue;
            auto trace = std::make_unique<SemanticNodeEvolution>(graph, std::string{}, id(), std::string{}, true);
            trace->begin("resolve-hierarchical-references");
            traces.push_back(std::move(trace));
        }
        logDebug("begin graphs=" + std::to_string(graphCount));
        PortNameCache readPortNames;
        PortNameCache writePortNames;
        std::unordered_map<core::Graph*, ::wolvrix::lib::dialect::grh::WriterOrder> writerOrders;
        std::size_t xmrOpCount = 0;
        std::size_t xmrReadCount = 0;
        std::size_t xmrWriteCount = 0;
        struct PendingPort
        {
            std::string moduleName;
            std::string portName;
            int32_t width = 0;
            bool isSigned = false;
            std::vector<int64_t> shape;
        };
        std::vector<PendingPort> pendingOutputPorts;
        std::vector<PendingPort> pendingInputPorts;
        std::unordered_map<const core::Graph*, std::unordered_map<std::string, core::OperationId>> instancesByName;
        std::unordered_map<std::string, std::vector<InstanceRef>> instancesByModule;
        const auto findInstanceOp = [&](const core::Graph& graph, const std::string& name) {
            // Designs without hierarchical instance hops need only the XMR scan.
            if (instancesByName.empty())
            {
                instancesByName.reserve(graphCount);
                for (const auto& graphEntry : design().graphs())
                {
                    auto& parent = *graphEntry.second;
                    auto& byName = instancesByName[&parent];
                    for (const auto opId : parent.operations())
                    {
                        const auto kind = parent.opKind(opId);
                        if (kind != ::wolvrix::lib::dialect::grh::op::instance &&
                            kind != ::wolvrix::lib::dialect::grh::op::blackbox)
                        {
                            continue;
                        }
                        const auto attrs = parent.opAttrs(opId);
                        if (const auto instance = getAttr<std::string>(attrs, "instanceName"))
                        {
                            byName.try_emplace(std::string(*instance), opId);
                        }
                        if (const auto module = getAttr<std::string>(attrs, "moduleName"); module && !module->empty())
                        {
                            instancesByModule[std::string(*module)].push_back({&parent, opId});
                        }
                    }
                }
            }
            const auto& byName = instancesByName.at(&graph);
            const auto found = byName.find(name);
            return found == byName.end() ? core::OperationId::invalid() : found->second;
        };

        std::unordered_map<core::OperationId, InstancePortCacheEntry, core::OperationIdHash> instancePortCache;
        std::vector<InstanceRef> modifiedInstances;
        const auto getInstancePortCache = [&](core::Graph& graph, core::OperationId opId)
            -> InstancePortCacheEntry& {
            auto [entry, inserted] = instancePortCache.try_emplace(opId);
            if (inserted)
            {
                const auto attrs = graph.opAttrs(opId);
                entry->second.inputs.load(attrs, "inputPortName");
                entry->second.outputs.load(attrs, "outputPortName");
                entry->second.inoutCount =
                    getAttr<std::vector<std::string>>(attrs, "inoutPortName").value_or(core::StringListView{}).size();
            }
            return entry->second;
        };
        const auto appendInstancePort = [&](core::Graph& graph, core::OperationId opId, InstancePortCacheEntry& entry,
                                           InstancePorts& ports, std::string_view attr, const std::string& name) {
            // Semantic mutation callbacks can inspect instance bindings during the pass.
            if (graph.semanticTree() || graph.semanticExchangeObserver())
            {
                ports.append(name);
                graph.setAttr(opId, attr, ports.names);
                ports.dirty = false;
                return;
            }
            if (!entry.inputs.dirty && !entry.outputs.dirty)
            {
                modifiedInstances.push_back({&graph, opId});
            }
            ports.append(name);
        };
        std::unordered_map<std::string, std::unordered_map<std::string, wolvrix::lib::core::ValueId>> inputPadCache;
        using SemanticNodes = std::unordered_map<std::string, core::SemanticId>;
        using SemanticPaths = std::unordered_map<std::string, core::SemanticPathId>;
        std::unordered_map<core::Graph*, SemanticNodes> semanticNodes;
        std::unordered_map<core::Graph*, SemanticPaths> semanticPaths;
        std::unordered_set<core::ValueId, core::ValueIdHash> paddingValues;
        const auto appendMembers = [](core::Graph& graph, core::OperationId operation,
                                      std::span<const core::SemanticId> members) {
            const auto old = graph.opSemanticIds(operation);
            std::vector<core::SemanticId> ids(old.begin(), old.end());
            ids.insert(ids.end(), members.begin(), members.end());
            std::sort(ids.begin(), ids.end());
            ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
            graph.setOpSemanticIds(operation, ids);
        };
        const auto appendPortBinding = [](std::vector<std::string>& names, std::vector<int64_t>& nodes,
                                            const std::string& port, core::SemanticId node) {
            const auto found = std::find(names.begin(), names.end(), port);
            if (found == names.end()) {
                names.push_back(port);
                nodes.push_back(node);
            } else if (nodes.at(found - names.begin()) != node) {
                throw std::logic_error("XMR semantic port binding changed Node identity");
            }
        };
        const auto semanticBoundary = [&](core::Graph& graph, const std::vector<std::string>& components,
                                           core::ValueId value) -> core::SemanticId {
            auto* tree = graph.semanticTree();
            if (!tree) return 0;
            auto [nodeMap, inserted] = semanticNodes.try_emplace(&graph);
            auto& paths = semanticPaths[&graph];
            if (inserted) {
                for (const auto id : tree->nodeIds()) nodeMap->second.emplace(tree->qualifiedName(id), id);
                for (const auto id : tree->pathIds()) {
                    auto path = tree->pathComponents(id);
                    path.erase(path.begin());
                    paths.emplace(core::SemanticTree::qualifiedName(path), id);
                }
            }
            const auto key = core::SemanticTree::qualifiedName(components);
            auto [found, newNode] = nodeMap->second.try_emplace(key);
            if (newNode) {
                auto parent = tree->root();
                std::vector<std::string> prefix;
                for (std::size_t i = 0; i + 1 < components.size(); ++i) {
                    prefix.push_back(components[i]);
                    auto [path, newPath] = paths.try_emplace(core::SemanticTree::qualifiedName(prefix));
                    if (newPath) path->second = tree->addPath(parent, components[i]);
                    parent = path->second;
                }
                found->second = graph.semanticExchangeObserver() ?
                    graph.addSemanticNode({0, parent, components.back(), {}, {}}) :
                    tree->addNode(parent, components.back());
            }
            if (value) {
                const auto old = graph.valueSemanticIds(value);
                std::vector<core::SemanticId> ids(old.begin(), old.end());
                ids.push_back(found->second);
                graph.setValueSemanticIds(value, ids);
            }
            if (components.size() == 1 && value &&
                (graph.inputPortValue(components.front()) == value || graph.outputPortValue(components.front()) == value)) {
                std::vector<std::string> names;
                std::vector<int64_t> nodes;
                if (const auto old = graph.metadata("firrtl.semanticPortNames")) names = std::get<std::vector<std::string>>(*old);
                if (const auto old = graph.metadata("firrtl.semanticPortNodes")) nodes = std::get<std::vector<int64_t>>(*old);
                appendPortBinding(names, nodes, components.front(), found->second);
                graph.setMetadata("firrtl.semanticPortNames", std::move(names));
                graph.setMetadata("firrtl.semanticPortNodes", std::move(nodes));
            }
            return found->second;
        };
        const auto instanceBoundary = [&](core::Graph& graph, core::OperationId instance,
                                           const std::string& port, core::ValueId value) {
            if (!graph.semanticTree()) return;
            const auto name = getAttrString(graph.getOperation(instance), "instanceName");
            if (!name) return;
            const auto node = semanticBoundary(graph, {*name, port}, value);
            auto names = getAttrStrings(graph.getOperation(instance), "semanticPortNames");
            std::vector<int64_t> nodes;
            if (const auto old = graph.getOperation(instance).attr("semanticPortNodes"))
                nodes = std::get<std::vector<int64_t>>(*old);
            appendPortBinding(names, nodes, port, node);
            graph.setAttr(instance, "semanticPortNames", std::move(names));
            graph.setAttr(instance, "semanticPortNodes", std::move(nodes));
            appendMembers(graph, instance, std::span<const core::SemanticId>(&node, 1));
            if (paddingValues.contains(value))
                appendMembers(graph, graph.valueDef(value), std::span<const core::SemanticId>(&node, 1));
        };
        auto makeInternalValueSymbol = [&](wolvrix::lib::core::Graph &graph)
        {
            return graph.makeInternalValSym();
        };

        auto makeInternalOpSymbol = [&](wolvrix::lib::core::Graph &graph)
        {
            return graph.makeInternalOpSym();
        };

        auto makeLoc = [&](std::string_view note) {
            return core::detail::makeTransformSrcLoc("xmr-resolve", note);
        };

        auto createValue = [&](wolvrix::lib::core::Graph &graph,
                               wolvrix::lib::core::SymbolId sym,
                               int32_t width,
                               bool isSigned,
                               wolvrix::lib::core::ValueType type,
                               std::string_view note) -> wolvrix::lib::core::ValueId {
            wolvrix::lib::core::ValueId value = graph.createValue(sym, width, isSigned, type);
            graph.setValueSrcLoc(value, makeLoc(note));
            return value;
        };

        auto createOp = [&](wolvrix::lib::core::Graph &graph,
                            wolvrix::lib::core::OperationKind kind,
                            wolvrix::lib::core::SymbolId sym,
                            std::string_view note) -> wolvrix::lib::core::OperationId {
            wolvrix::lib::core::OperationId op = graph.createOperation(kind, sym);
            graph.setOpSrcLoc(op, makeLoc(note));
            core::detail::markFirrtlSynthetic(graph, op, {});
            return op;
        };

        enum class StorageKind
        {
            Register,
            Latch,
            Memory
        };

        struct StorageInfo
        {
            StorageKind kind{};
            wolvrix::lib::core::OperationId opId = wolvrix::lib::core::OperationId::invalid();
            int32_t width = 0;
            bool isSigned = false;
        };
        std::unordered_map<core::OperationId, std::vector<core::SemanticId>, core::OperationIdHash> storageNextNodes;
        const auto storageWriteMembers = [&](core::Graph& graph, const StorageInfo& storage,
                                               const std::string& name) -> std::vector<core::SemanticId> {
            if (!graph.semanticTree()) return {};
            const auto found = storageNextNodes.find(storage.opId);
            if (found != storageNextNodes.end()) return found->second;
            std::vector<core::SemanticId> members;
            for (const auto operation : graph.operations()) {
                const auto kind = graph.opKind(operation);
                if (!::wolvrix::lib::dialect::grh::isRegisterWritePortKind(kind) && kind != ::wolvrix::lib::dialect::grh::op::latchWritePort) continue;
                const auto symbol = getAttrString(graph.getOperation(operation),
                    storage.kind == StorageKind::Latch ? "latchSymbol" : "regSymbol");
                if (!symbol || *symbol != name) continue;
                const auto ids = graph.opSemanticIds(operation);
                members.insert(members.end(), ids.begin(), ids.end());
            }
            if (members.empty()) {
                for (const auto current : graph.opSemanticIds(storage.opId)) {
                    auto components = graph.semanticTree()->path(current);
                    components.erase(components.begin());
                    components.back() += "$NEXT";
                    members.push_back(semanticBoundary(graph, components, {}));
                }
            }
            std::sort(members.begin(), members.end());
            members.erase(std::unique(members.begin(), members.end()), members.end());
            storageNextNodes.emplace(storage.opId, members);
            return members;
        };

        auto getPadInput = [&](wolvrix::lib::core::Graph &graph, int32_t width, bool isSigned) -> wolvrix::lib::core::ValueId {
            const int32_t normalized = normalizeWidth(width);
            const std::string key = std::to_string(normalized) + (isSigned ? "s" : "u");
            auto &graphCache = inputPadCache[graph.symbol()];
            auto it = graphCache.find(key);
            if (it != graphCache.end())
            {
                return it->second;
            }
            wolvrix::lib::core::SymbolId sym = makeInternalValueSymbol(graph);
            wolvrix::lib::core::ValueId value =
                createValue(graph, sym, normalized, isSigned, wolvrix::lib::core::ValueType::Logic,
                            "pad_in");
            wolvrix::lib::core::SymbolId opSym = makeInternalOpSymbol(graph);
            wolvrix::lib::core::OperationId op =
                createOp(graph, ::wolvrix::lib::dialect::grh::op::constant, opSym, "pad_in_const");
            graph.addResult(op, value);
            graph.setAttr(op, "constValue", std::to_string(normalized) + "'b0");
            graphCache.emplace(key, value);
            paddingValues.insert(value);
            result.changed = true;
            return value;
        };

        auto findStorageInfo = [&](const wolvrix::lib::core::Graph &contextGraph,
                                   wolvrix::lib::core::Graph &graph,
                                   std::string_view symbol,
                                   const wolvrix::lib::core::Operation &contextOp) -> std::optional<StorageInfo> {
            const wolvrix::lib::core::OperationId opId = graph.findOperation(symbol);
            if (!opId.valid())
            {
                return std::nullopt;
            }
            const wolvrix::lib::core::Operation op = graph.getOperation(opId);
            StorageInfo info;
            if (op.kind() == ::wolvrix::lib::dialect::grh::op::registerDecl)
            {
                // A register with a non-empty shape attr is an array register
                // and takes the indexed-write XMR path (retired kMemory role).
                info.kind = op.attr("shape").has_value() ? StorageKind::Memory : StorageKind::Register;
            }
            else if (op.kind() == ::wolvrix::lib::dialect::grh::op::latch)
            {
                info.kind = StorageKind::Latch;
            }
            else
            {
                return std::nullopt;
            }
            auto widthAttr = getAttrInt(op, "width");
            auto signedAttr = getAttrBool(op, "isSigned");
            if (!widthAttr || !signedAttr)
            {
                error(contextGraph, contextOp, "XMR target storage missing width/isSigned");
                return std::nullopt;
            }
            info.opId = opId;
            info.width = normalizeWidth(static_cast<int32_t>(*widthAttr));
            info.isSigned = *signedAttr;
            return info;
        };

        // Path segments that match no instance op may name generate scopes.
        // Ingest names generate-scope signals "<block>$<round>$...$<name>"
        // inside the enclosing graph, so the remaining segments compose the
        // leaf symbol text directly ("gen_loop[3]" -> "gen_loop$3").
        auto composeGenerateLeafName = [](const std::vector<std::string> &segments,
                                          std::size_t first) -> std::string
        {
            std::string out;
            for (std::size_t k = first; k < segments.size(); ++k)
            {
                if (!out.empty())
                {
                    out.push_back('$');
                }
                const std::string_view seg = segments[k];
                const std::size_t open = seg.find('[');
                if (open != std::string_view::npos && !seg.empty() && seg.back() == ']')
                {
                    out.append(seg.substr(0, open));
                    out.push_back('$');
                    out.append(seg.substr(open + 1, seg.size() - open - 2));
                    continue;
                }
                out.append(seg);
            }
            return out;
        };

        auto findGenerateLeaf = [&](wolvrix::lib::core::Graph &graph,
                                    const std::vector<std::string> &segments,
                                    std::size_t first) -> std::optional<std::string>
        {
            if (first >= segments.size())
            {
                return std::nullopt;
            }
            std::string candidate = composeGenerateLeafName(segments, first);
            if (candidate.empty())
            {
                return std::nullopt;
            }
            if (graph.findValue(candidate).valid() || graph.findOperation(candidate).valid())
            {
                return candidate;
            }
            return std::nullopt;
        };

        auto ensureOutputPort = [&](wolvrix::lib::core::Graph &graph,
                                    const std::string &portName,
                                    wolvrix::lib::core::ValueId value,
                                    bool *added) -> wolvrix::lib::core::ValueId {
            if (added)
            {
                *added = false;
            }
            wolvrix::lib::core::ValueId existing = graph.outputPortValue(portName);
            if (existing.valid() && existing != value)
            {
                warning(graph, "XMR output port already bound; keeping existing binding");
                semanticBoundary(graph, {portName}, existing);
                return existing;
            }
            if (!existing.valid())
            {
                graph.bindOutputPort(portName, value);
                result.changed = true;
                if (added)
                {
                    *added = true;
                }
            }
            semanticBoundary(graph, {portName}, value);
            return value;
        };

        auto ensureInputPort = [&](wolvrix::lib::core::Graph &graph,
                                   const std::string &portName,
                                   int32_t width,
                                   bool isSigned,
                                   bool *added,
                                   std::span<const int64_t> shape = {}) -> wolvrix::lib::core::ValueId {
            if (added)
            {
                *added = false;
            }
            wolvrix::lib::core::ValueId existing = graph.inputPortValue(portName);
            if (existing.valid())
            {
                semanticBoundary(graph, {portName}, existing);
                return existing;
            }
            wolvrix::lib::core::ValueId value = graph.findValue(portName);
            if (!value.valid())
            {
                wolvrix::lib::core::SymbolId sym = graph.internSymbol(portName);
                if (!sym.valid())
                {
                    warning(graph, "XMR input port name already bound; using internal value symbol");
                    sym = makeInternalValueSymbol(graph);
                }
                value = createValue(graph, sym, normalizeWidth(width), isSigned,
                                    wolvrix::lib::core::ValueType::Logic, "input_port");
                if (!shape.empty() && graph.getValue(value).shape().empty() &&
                    graph.getValue(value).width() == normalizeWidth(width))
                {
                    graph.setValueShape(value, shape);
                }
            }
            graph.bindInputPort(portName, value);
            semanticBoundary(graph, {portName}, value);
            result.changed = true;
            if (added)
            {
                *added = true;
            }
            return value;
        };

        auto createStorageReadPort = [&](wolvrix::lib::core::Graph &graph,
                                         const StorageInfo &storage,
                                         std::string_view storageName) -> wolvrix::lib::core::ValueId {
            const wolvrix::lib::core::OperationKind kind =
                storage.kind == StorageKind::Register
                    ? ::wolvrix::lib::dialect::grh::op::registerReadPort
                    : ::wolvrix::lib::dialect::grh::op::latchReadPort;
            wolvrix::lib::core::SymbolId valueSym = makeInternalValueSymbol(graph);
            wolvrix::lib::core::ValueId value =
                createValue(graph, valueSym, storage.width, storage.isSigned,
                            wolvrix::lib::core::ValueType::Logic, "storage_read");
            wolvrix::lib::core::SymbolId opSym = makeInternalOpSymbol(graph);
            wolvrix::lib::core::OperationId op =
                createOp(graph, kind, opSym, "storage_read");
            graph.addResult(op, value);
            if (storage.kind == StorageKind::Register)
            {
                graph.setAttr(op, "regSymbol", std::string(storageName));
            }
            else
            {
                graph.setAttr(op, "latchSymbol", std::string(storageName));
            }
            const auto storageOwners = graph.opSemanticIds(storage.opId);
            const std::vector<core::SemanticId> members(storageOwners.begin(), storageOwners.end());
            graph.setOpSemanticIds(op, members);
            core::detail::mergeFirrtlProvenance(graph, op, storage.opId, true);
            graph.setValueSemanticIds(value, members);
            result.changed = true;
            return value;
        };

        auto ensureInstanceOutput = [&](wolvrix::lib::core::Graph &graph,
                                        wolvrix::lib::core::OperationId opId,
                                        const std::string &portName,
                                        int32_t width,
                                        bool isSigned,
                                        std::span<const int64_t> shape = {}) -> wolvrix::lib::core::ValueId {
            auto& cache = getInstancePortCache(graph, opId);
            const auto results = graph.opResults(opId);
            const auto found = cache.outputs.indices.find(portName);
            if (found != cache.outputs.indices.end() && found->second < results.size())
            {
                const auto value = results[found->second];
                instanceBoundary(graph, opId, portName, value);
                return value;
            }
            const std::size_t resultCount = results.size();
            wolvrix::lib::core::SymbolId sym = makeInternalValueSymbol(graph);
            wolvrix::lib::core::ValueId value =
                createValue(graph, sym, normalizeWidth(width), isSigned,
                            wolvrix::lib::core::ValueType::Logic, "instance_out");
            if (!shape.empty() && graph.getValue(value).shape().empty() &&
                graph.getValue(value).width() == normalizeWidth(width))
            {
                graph.setValueShape(value, shape);
            }
            const std::size_t outputLimit =
                resultCount > cache.inoutCount * 2 ? resultCount - cache.inoutCount * 2 : 0U;
            const std::size_t insertIndex = std::min(cache.outputs.names.size(), outputLimit);
            graph.insertResult(opId, insertIndex, value);
            appendInstancePort(graph, opId, cache, cache.outputs, "outputPortName", portName);
            instanceBoundary(graph, opId, portName, value);
            result.changed = true;
            return value;
        };

        auto ensureInstanceInput = [&](wolvrix::lib::core::Graph &graph,
                                       wolvrix::lib::core::OperationId opId,
                                       const std::string &portName,
                                       wolvrix::lib::core::ValueId value) -> wolvrix::lib::core::ValueId {
            auto& cache = getInstancePortCache(graph, opId);
            // A resolved XMR can rewrite an existing instance operand.
            const auto operands = graph.opOperands(opId);
            const auto found = cache.inputs.indices.find(portName);
            if (found != cache.inputs.indices.end() && found->second < operands.size())
            {
                const auto existing = operands[found->second];
                if (existing != value)
                {
                    warning(graph, graph.getOperation(opId), "XMR input port already connected; keeping existing operand");
                }
                instanceBoundary(graph, opId, portName, existing);
                return existing;
            }
            const std::size_t operandCount = operands.size();
            const std::size_t inputLimit =
                operandCount > cache.inoutCount ? operandCount - cache.inoutCount : 0U;
            const std::size_t insertIndex = std::min(cache.inputs.names.size(), inputLimit);
            graph.insertOperand(opId, insertIndex, value);
            appendInstancePort(graph, opId, cache, cache.inputs, "inputPortName", portName);
            instanceBoundary(graph, opId, portName, value);
            result.changed = true;
            return value;
        };

        auto forceSingleDriver = [&](wolvrix::lib::core::Graph &graph,
                                     wolvrix::lib::core::ValueId target,
                                     wolvrix::lib::core::OperationId contextOp,
                                     std::string_view path) -> std::optional<wolvrix::lib::core::ValueId> {
            if (!target.valid())
            {
                return std::nullopt;
            }
            const wolvrix::lib::core::Value value = graph.getValue(target);
            if (value.isInout())
            {
                warning(graph, graph.getOperation(contextOp),
                        "XMR write to inout is not supported: " + std::string(path));
                return std::nullopt;
            }
            const std::string symbolText(value.symbolText());
            if (symbolText.empty())
            {
                warning(graph, graph.getOperation(contextOp),
                        "XMR write target missing symbol: " + std::string(path));
                return std::nullopt;
            }
            if (value.definingOp().valid())
            {
                warning(graph, graph.getOperation(contextOp),
                        "XMR write replaces existing driver for " + symbolText);
            }
            if (value.isInput())
            {
                warning(graph, graph.getOperation(contextOp),
                        "XMR write overrides input; leaving input port unconnected for " +
                            symbolText);
                wolvrix::lib::core::SymbolId sym = makeInternalValueSymbol(graph);
                wolvrix::lib::core::ValueId replacement =
                    createValue(graph, sym, normalizeWidth(value.width()), value.isSigned(),
                                value.type(), "override_input");
                if (!value.shape().empty() && graph.getValue(replacement).shape().empty())
                {
                    graph.setValueShape(replacement, value.shape());
                }
                ::wolvrix::lib::dialect::grh::replaceAllUsesWithView(graph, target, replacement);
                graph.setValueSemanticIds(target, {});
                result.changed = true;
                return replacement;
            }
            std::vector<std::string> outputNames;
            if (value.isOutput())
            {
                for (const auto &port : graph.outputPorts())
                {
                    if (port.value == target)
                    {
                        outputNames.push_back(port.name);
                    }
                }
            }
            const wolvrix::lib::core::SymbolId originalSym = value.symbol();
            std::string rebindPurpose = "rebind_";
            rebindPurpose.append(symbolText);
            wolvrix::lib::core::SymbolId tempSym = makeInternalValueSymbol(graph);
            graph.setValueSymbol(target, tempSym);
            wolvrix::lib::core::SymbolId sym = originalSym;
            wolvrix::lib::core::ValueId replacement =
                createValue(graph, sym, normalizeWidth(value.width()), value.isSigned(),
                            value.type(), "rebind_output");
            if (!value.shape().empty() && graph.getValue(replacement).shape().empty())
            {
                graph.setValueShape(replacement, value.shape());
            }
            ::wolvrix::lib::dialect::grh::replaceAllUsesWithView(graph, target, replacement);
            graph.setValueSemanticIds(target, {});
            for (const auto &name : outputNames)
            {
                graph.bindOutputPort(name, replacement);
            }
            result.changed = true;
            return replacement;
        };

        auto resolveRead = [&](wolvrix::lib::core::Graph &root,
                               wolvrix::lib::core::OperationId opId,
                               const std::string &path) -> std::optional<wolvrix::lib::core::ValueId> {
            const wolvrix::lib::core::Operation contextOp = root.getOperation(opId);
            auto segments = splitPath(path);
            if (segments.empty())
            {
                warning(root, root.getOperation(opId), "XMR read has empty path");
                return std::nullopt;
            }
            if (!segments.empty() && segments.front() == root.symbol())
            {
                segments.erase(segments.begin());
                if (segments.empty())
                {
                    warning(root, root.getOperation(opId), "XMR read has empty path after trimming root");
                    return std::nullopt;
                }
            }
            if (segments.size() == 1)
            {
                const std::string &leafName = segments.front();
                if (auto storage = findStorageInfo(root, root, leafName, contextOp))
                {
                    if (storage->kind == StorageKind::Memory)
                    {
                        error(root, contextOp, "XMR read to memory requires explicit address");
                        return std::nullopt;
                    }
                    return createStorageReadPort(root, *storage, leafName);
                }

                wolvrix::lib::core::ValueId local = root.findValue(leafName);
                if (!local.valid())
                {
                    warning(root, root.getOperation(opId), "XMR read target not found in graph");
                    return std::nullopt;
                }
                return local;
            }

            struct Hop
            {
                wolvrix::lib::core::Graph *parent = nullptr;
                wolvrix::lib::core::OperationId instOp = wolvrix::lib::core::OperationId::invalid();
                wolvrix::lib::core::Graph *child = nullptr;
            };
            std::vector<Hop> hops;
            wolvrix::lib::core::Graph *current = &root;
            std::optional<std::string> generateLeafName;
            for (std::size_t i = 0; i + 1 < segments.size(); ++i)
            {
                const std::string &instName = segments[i];
                wolvrix::lib::core::OperationId instOp = findInstanceOp(*current, instName);
                if (!instOp.valid())
                {
                    generateLeafName = findGenerateLeaf(*current, segments, i);
                    if (generateLeafName)
                    {
                        break;
                    }
                    warning(root, root.getOperation(opId),
                            "XMR read instance not found: " + instName);
                    return std::nullopt;
                }
                const auto moduleName = getAttr<std::string>(current->opAttrs(instOp), "moduleName");
                if (!moduleName || moduleName->empty())
                {
                    warning(root, root.getOperation(opId),
                            "XMR read instance missing moduleName");
                    return std::nullopt;
                }
                wolvrix::lib::core::Graph *childGraph = design().findGraph(*moduleName);
                if (!childGraph)
                {
                    warning(root, root.getOperation(opId),
                            "XMR read module not found: " + std::string(*moduleName));
                    return std::nullopt;
                }
                hops.push_back(Hop{current, instOp, childGraph});
                current = childGraph;
            }

            wolvrix::lib::core::Graph *leafGraph = current;
            const std::string leafName =
                generateLeafName ? *generateLeafName : segments.back();
            wolvrix::lib::core::ValueId propagated = wolvrix::lib::core::ValueId::invalid();
            if (auto storage = findStorageInfo(root, *leafGraph, leafName, contextOp))
            {
                if (storage->kind == StorageKind::Memory)
                {
                    error(root, contextOp, "XMR read to memory requires explicit address");
                    return std::nullopt;
                }
                const std::string portName = getPortName(*leafGraph, readPortNames, path, "xmr_r");
                propagated = leafGraph->outputPortValue(portName);
                if (!propagated.valid())
                {
                    propagated = createStorageReadPort(*leafGraph, *storage, leafName);
                }
            }
            else
            {
                wolvrix::lib::core::ValueId leafValue = leafGraph->findValue(leafName);
                if (!leafValue.valid())
                {
                    warning(root, root.getOperation(opId),
                            "XMR read target not found: " + leafName);
                    return std::nullopt;
                }
                propagated = leafValue;
            }
            for (std::size_t i = hops.size(); i-- > 0;)
            {
                wolvrix::lib::core::Graph *childGraph = hops[i].child;
                wolvrix::lib::core::Graph *parentGraph = hops[i].parent;
                const wolvrix::lib::core::OperationId instOp = hops[i].instOp;
                const std::string portName = getPortName(*childGraph, readPortNames, path, "xmr_r");

                bool newPort = false;
                propagated = ensureOutputPort(*childGraph, portName, propagated, &newPort);

                const wolvrix::lib::core::Value childValue = childGraph->getValue(propagated);
                if (newPort)
                {
                    pendingOutputPorts.push_back(
                        PendingPort{childGraph->symbol(), portName,
                                    childValue.width(), childValue.isSigned()});
                }
                wolvrix::lib::core::ValueId parentValue =
                    ensureInstanceOutput(*parentGraph, instOp, portName,
                                         childValue.width(), childValue.isSigned(),
                                         childValue.shape());
                propagated = parentValue;
            }

            return propagated;
        };

        auto resolveWrite = [&](wolvrix::lib::core::Graph &root,
                                wolvrix::lib::core::OperationId opId,
                                const std::string &path,
                                const std::vector<wolvrix::lib::core::ValueId> &operands,
                                const std::optional<std::vector<std::string>> &eventEdgesOpt) -> bool {
            const wolvrix::lib::core::Operation contextOp = root.getOperation(opId);
            if (operands.empty())
            {
                error(root, contextOp, "XMR write missing operands");
                return false;
            }

            auto segments = splitPath(path);
            if (segments.empty())
            {
                warning(root, root.getOperation(opId), "XMR write has empty path");
                return false;
            }
            if (!segments.empty() && segments.front() == root.symbol())
            {
                segments.erase(segments.begin());
                if (segments.empty())
                {
                    warning(root, root.getOperation(opId), "XMR write has empty path after trimming root");
                    return false;
                }
            }

            struct Hop
            {
                wolvrix::lib::core::Graph *parent = nullptr;
                wolvrix::lib::core::OperationId instOp = wolvrix::lib::core::OperationId::invalid();
                wolvrix::lib::core::Graph *child = nullptr;
            };
            std::vector<Hop> hops;
            wolvrix::lib::core::Graph *current = &root;
            std::optional<std::string> generateLeafName;
            for (std::size_t i = 0; i + 1 < segments.size(); ++i)
            {
                const std::string &instName = segments[i];
                wolvrix::lib::core::OperationId instOp = findInstanceOp(*current, instName);
                if (!instOp.valid())
                {
                    generateLeafName = findGenerateLeaf(*current, segments, i);
                    if (generateLeafName)
                    {
                        break;
                    }
                    warning(root, root.getOperation(opId),
                            "XMR write instance not found: " + instName);
                    return false;
                }
                const auto moduleName = getAttr<std::string>(current->opAttrs(instOp), "moduleName");
                if (!moduleName || moduleName->empty())
                {
                    warning(root, root.getOperation(opId),
                            "XMR write instance missing moduleName");
                    return false;
                }
                wolvrix::lib::core::Graph *childGraph = design().findGraph(*moduleName);
                if (!childGraph)
                {
                    warning(root, root.getOperation(opId),
                            "XMR write module not found: " + std::string(*moduleName));
                    return false;
                }
                hops.push_back(Hop{current, instOp, childGraph});
                current = childGraph;
            }

            wolvrix::lib::core::Graph *leafGraph = current;
            const std::string leafName =
                generateLeafName ? *generateLeafName : segments.back();
            const std::optional<StorageInfo> storage =
                findStorageInfo(root, *leafGraph, leafName, contextOp);

            std::vector<std::string> labels;
            std::vector<wolvrix::lib::core::ValueId> drivers;
            if (storage)
            {
                if (storage->kind == StorageKind::Register)
                {
                    if (operands.size() < 3)
                    {
                        error(root, contextOp, "XMR write to register missing operands");
                        return false;
                    }
                    const std::size_t eventCount = operands.size() - 3;
                    if (!eventEdgesOpt || eventEdgesOpt->size() != eventCount || eventCount == 0)
                    {
                        error(root, contextOp, "XMR write to register missing eventEdge operands");
                        return false;
                    }
                    labels = {"cond", "data", "mask"};
                    for (std::size_t i = 0; i < eventCount; ++i)
                    {
                        labels.push_back("evt" + std::to_string(i));
                    }
                }
                else if (storage->kind == StorageKind::Memory)
                {
                    if (operands.size() < 4)
                    {
                        error(root, contextOp, "XMR write to memory missing operands");
                        return false;
                    }
                    const std::size_t eventCount = operands.size() - 4;
                    if (!eventEdgesOpt || eventEdgesOpt->size() != eventCount || eventCount == 0)
                    {
                        error(root, contextOp, "XMR write to memory missing eventEdge operands");
                        return false;
                    }
                    labels = {"cond", "addr", "data", "mask"};
                    for (std::size_t i = 0; i < eventCount; ++i)
                    {
                        labels.push_back("evt" + std::to_string(i));
                    }
                }
                else
                {
                    if (operands.size() != 3)
                    {
                        error(root, contextOp, "XMR write to latch expects 3 operands");
                        return false;
                    }
                    if (eventEdgesOpt && !eventEdgesOpt->empty())
                    {
                        error(root, contextOp, "XMR write to latch must not include eventEdge");
                        return false;
                    }
                    labels = {"cond", "data", "mask"};
                }
                drivers = operands;
            }
            else
            {
                if (operands.size() > 1)
                {
                    warning(root, contextOp, "XMR write has extra operands; using first");
                }
                labels.push_back("");
                drivers.push_back(operands.front());
            }

            if (labels.size() != drivers.size())
            {
                error(root, contextOp, "XMR write operand/label size mismatch");
                return false;
            }

            current = &root;
            for (const auto &hop : hops)
            {
                if (hop.parent == &root) appendMembers(root, hop.instOp, root.opSemanticIds(opId));
                for (std::size_t idx = 0; idx < drivers.size(); ++idx)
                {
                    if (!drivers[idx].valid())
                    {
                        error(root, contextOp, "XMR write operand is invalid");
                        return false;
                    }
                    const wolvrix::lib::core::Value driverValue = current->getValue(drivers[idx]);
                    const std::string &label = labels[idx];
                    const std::string pathKey =
                        label.empty() ? path : (path + ":" + label);
                    const std::string portName =
                        getPortName(*hop.child, writePortNames, pathKey, "xmr_w");

                    bool newPort = false;
                    wolvrix::lib::core::ValueId childPort =
                        ensureInputPort(*hop.child, portName, driverValue.width(),
                                        driverValue.isSigned(), &newPort, driverValue.shape());
                    if (newPort)
                    {
                        pendingInputPorts.push_back(
                            PendingPort{hop.child->symbol(), portName,
                                        driverValue.width(), driverValue.isSigned(),
                                        {driverValue.shape().begin(), driverValue.shape().end()}});
                    }
                    ensureInstanceInput(*hop.parent, hop.instOp, portName, drivers[idx]);
                    drivers[idx] = childPort;
                }
                current = hop.child;
            }

            if (storage)
            {
                if (storage->kind == StorageKind::Register)
                {
                    wolvrix::lib::core::SymbolId opSym = makeInternalOpSymbol(*leafGraph);
                    wolvrix::lib::core::OperationId writeOp =
                        createOp(*leafGraph, ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort,
                                 opSym, "reg_write_port");
                    for (const auto value : drivers)
                    {
                        leafGraph->addOperand(writeOp, value);
                    }
                    leafGraph->setAttr(writeOp, "regSymbol", leafName);
                    writerOrders[leafGraph].assign(*leafGraph, writeOp, leafName);
                    leafGraph->setAttr(writeOp, "eventEdge", *eventEdgesOpt);
                    leafGraph->setOpSemanticIds(writeOp, storageWriteMembers(*leafGraph, *storage, leafName));
                    core::detail::mergeFirrtlProvenance(*leafGraph, writeOp, root, opId);
                    if (leafGraph == &root) appendMembers(root, writeOp, root.opSemanticIds(opId));
                    result.changed = true;
                    return true;
                }
                if (storage->kind == StorageKind::Latch)
                {
                    wolvrix::lib::core::SymbolId opSym = makeInternalOpSymbol(*leafGraph);
                    wolvrix::lib::core::OperationId writeOp =
                        createOp(*leafGraph, ::wolvrix::lib::dialect::grh::op::latchWritePort,
                                 opSym, "latch_write_port");
                    for (const auto value : drivers)
                    {
                        leafGraph->addOperand(writeOp, value);
                    }
                    leafGraph->setAttr(writeOp, "latchSymbol", leafName);
                    writerOrders[leafGraph].assign(*leafGraph, writeOp, leafName);
                    leafGraph->setOpSemanticIds(writeOp, storageWriteMembers(*leafGraph, *storage, leafName));
                    core::detail::mergeFirrtlProvenance(*leafGraph, writeOp, root, opId);
                    if (leafGraph == &root) appendMembers(root, writeOp, root.opSemanticIds(opId));
                    result.changed = true;
                    return true;
                }
                wolvrix::lib::core::SymbolId opSym = makeInternalOpSymbol(*leafGraph);
                wolvrix::lib::core::OperationId writeOp =
                    createOp(*leafGraph, ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort,
                             opSym, "mem_write_port");
                for (const auto value : drivers)
                {
                    leafGraph->addOperand(writeOp, value);
                }
                leafGraph->setAttr(writeOp, "regSymbol", leafName);
                writerOrders[leafGraph].assign(*leafGraph, writeOp, leafName);
                leafGraph->setAttr(writeOp, "eventEdge", *eventEdgesOpt);
                leafGraph->setOpSemanticIds(writeOp, storageWriteMembers(*leafGraph, *storage, leafName));
                core::detail::mergeFirrtlProvenance(*leafGraph, writeOp, root, opId);
                if (leafGraph == &root) appendMembers(root, writeOp, root.opSemanticIds(opId));
                result.changed = true;
                return true;
            }

            wolvrix::lib::core::ValueId target = leafGraph->findValue(leafName);
            if (!target.valid())
            {
                warning(root, root.getOperation(opId),
                        "XMR write target not found: " + leafName);
                return false;
            }
            auto replacement = forceSingleDriver(*leafGraph, target, opId, path);
            if (!replacement || !replacement->valid())
            {
                return false;
            }
            wolvrix::lib::core::SymbolId opSym = makeInternalOpSymbol(*leafGraph);
            wolvrix::lib::core::OperationId assign =
                createOp(*leafGraph, ::wolvrix::lib::dialect::grh::op::assign,
                         opSym, "assign_write");
            leafGraph->addOperand(assign, drivers.front());
            leafGraph->addResult(assign, *replacement);
            leafGraph->setOpSemanticIds(assign, leafGraph->valueSemanticIds(*replacement));
            core::detail::mergeFirrtlProvenance(*leafGraph, assign, root, opId);
            if (leafGraph == &root) appendMembers(root, assign, root.opSemanticIds(opId));
            result.changed = true;
            return true;
        };

        const auto resolveGraph = [&](core::Graph& graph) {
            std::vector<wolvrix::lib::core::OperationId> xmrOps;
            for (const auto opId : graph.operations())
            {
                const auto kind = graph.opKind(opId);
                if (kind == ::wolvrix::lib::dialect::grh::op::xmrRead ||
                    kind == ::wolvrix::lib::dialect::grh::op::xmrWrite)
                {
                    xmrOps.push_back(opId);
                    ++xmrOpCount;
                    if (kind == ::wolvrix::lib::dialect::grh::op::xmrRead)
                    {
                        ++xmrReadCount;
                    }
                    else
                    {
                        ++xmrWriteCount;
                    }
                }
            }

            for (const auto opId : xmrOps)
            {
                const wolvrix::lib::core::Operation op = graph.getOperation(opId);
                auto path = getAttrString(op, "xmrPath");
                {
                    std::string message = "xmr ";
                    message.append(op.kind() == ::wolvrix::lib::dialect::grh::op::xmrRead ? "read" : "write");
                    message.append(" graph=");
                    message.append(graph.symbol());
                    message.append(" path=");
                    if (path)
                    {
                        message.append(*path);
                    }
                    else
                    {
                        message.append("<missing>");
                    }
                    log(core::LogLevel::Trace, std::move(message));
                }
                if (!path)
                {
                    warning(graph, op, "XMR op missing xmrPath attribute");
                    continue;
                }
                if (op.kind() == ::wolvrix::lib::dialect::grh::op::xmrRead)
                {
                    const auto results = op.results();
                    if (results.empty())
                    {
                        warning(graph, op, "XMR read missing result");
                        graph.eraseOp(opId);
                        result.changed = true;
                        continue;
                    }
                    const auto oldResult = results.front();
                    log(core::LogLevel::Trace, "xmr read resolve begin graph=" + graph.symbol());
                    auto replacement = resolveRead(graph, opId, *path);
                    log(core::LogLevel::Trace, "xmr read resolve end graph=" + graph.symbol());
                    if (!replacement || !replacement->valid())
                    {
                        continue;
                    }
                    const auto owners = graph.opSemanticIds(opId);
                    const auto anchors = graph.valueSemanticIds(oldResult);
                    std::vector<core::SemanticId> ids(anchors.begin(), anchors.end());
                    ids.insert(ids.end(), owners.begin(), owners.end());
                    if (auto* observer = graph.semanticExchangeObserver())
                        for (const auto node : owners)
                            observer->decision(node, "replace", "resolve-hierarchical-read", {}, {}, {},
                                               {.anchorValue = oldResult.index, .operation = opId.index});
                    graph.setValueSemanticIds(oldResult, ids);
                    const auto root = ingest::node::redirectRoots(graph, oldResult, *replacement);
                    const auto view = ::wolvrix::lib::dialect::grh::replaceAllUsesWithView(graph, oldResult, root);
                    graph.setValueSemanticIds(oldResult, {});
                    const std::vector<wolvrix::lib::core::Port> ports(graph.outputPorts().begin(), graph.outputPorts().end());
                    for (const auto& port : ports) if (port.value == oldResult) graph.bindOutputPort(port.name, view);
                    graph.eraseOp(opId);
                    result.changed = true;
                    continue;
                }

                if (op.kind() == ::wolvrix::lib::dialect::grh::op::xmrWrite)
                {
                    const auto operandsSpan = op.operands();
                    std::vector<wolvrix::lib::core::ValueId> operands(operandsSpan.begin(), operandsSpan.end());
                    const auto eventEdgesOpt = getAttrStringsOptional(op, "eventEdge");
                    logDebug("xmr write resolve begin graph=" + graph.symbol());
                    const bool resolved = resolveWrite(graph, opId, *path, operands, eventEdgesOpt);
                    logDebug("xmr write resolve end graph=" + graph.symbol());
                    if (resolved)
                    {
                        if (auto* observer = graph.semanticExchangeObserver())
                            for (const auto node : graph.opSemanticIds(opId))
                                observer->decision(node, "replace", "resolve-hierarchical-write", {}, {}, {},
                                                   {.operation = opId.index});
                        graph.eraseOp(opId);
                        result.changed = true;
                    }
                }
            }
        };

        const auto connectPendingPorts = [&] {
            std::unordered_map<std::string, std::vector<const PendingPort *>> pendingOutputsByModule;
            pendingOutputsByModule.reserve(pendingOutputPorts.size());
            for (const auto &pending : pendingOutputPorts)
            {
                pendingOutputsByModule[pending.moduleName].push_back(&pending);
            }

            std::unordered_map<std::string, std::vector<const PendingPort *>> pendingInputsByModule;
            pendingInputsByModule.reserve(pendingInputPorts.size());
            for (const auto &pending : pendingInputPorts)
            {
                pendingInputsByModule[pending.moduleName].push_back(&pending);
            }

            logDebug("xmr pending ports begin outputs=" + std::to_string(pendingOutputPorts.size()) +
                    " inputs=" + std::to_string(pendingInputPorts.size()) +
                    " outputModules=" + std::to_string(pendingOutputsByModule.size()) +
                    " inputModules=" + std::to_string(pendingInputsByModule.size()) +
                    " instanceModules=" + std::to_string(instancesByModule.size()));

            std::size_t moduleIndex = 0;
            for (const auto &entry : pendingOutputsByModule)
            {
                if (moduleIndex % 10 == 0)
                {
                    logDebug("xmr pending output module progress " + std::to_string(moduleIndex) +
                            "/" + std::to_string(pendingOutputsByModule.size()));
                }
                auto instIt = instancesByModule.find(entry.first);
                if (instIt == instancesByModule.end())
                {
                    ++moduleIndex;
                    continue;
                }
                const auto &instances = instIt->second;
                const auto &pendingPorts = entry.second;
                for (const auto &inst : instances)
                {
                    for (const PendingPort *pending : pendingPorts)
                    {
                        ensureInstanceOutput(*inst.graph, inst.opId, pending->portName,
                                             pending->width, pending->isSigned, pending->shape);
                    }
                }
                ++moduleIndex;
            }

            moduleIndex = 0;
            for (const auto &entry : pendingInputsByModule)
            {
                if (moduleIndex % 10 == 0)
                {
                    logDebug("xmr pending input module progress " + std::to_string(moduleIndex) +
                            "/" + std::to_string(pendingInputsByModule.size()));
                }
                auto instIt = instancesByModule.find(entry.first);
                if (instIt == instancesByModule.end())
                {
                    ++moduleIndex;
                    continue;
                }
                const auto &instances = instIt->second;
                const auto &pendingPorts = entry.second;
                for (const auto &inst : instances)
                {
                    const auto& cache = getInstancePortCache(*inst.graph, inst.opId);
                    for (const PendingPort *pending : pendingPorts)
                    {
                        if (cache.inputs.indices.contains(pending->portName))
                        {
                            continue;
                        }
                        wolvrix::lib::core::ValueId padValue =
                            getPadInput(*inst.graph, pending->width, pending->isSigned);
                        ensureInstanceInput(*inst.graph, inst.opId, pending->portName, padValue);
                    }
                }
                ++moduleIndex;
            }
            logDebug("xmr pending ports end");
        };

        const auto publishInstancePorts = [&] {
            for (const auto& instance : modifiedInstances)
            {
                auto& ports = instancePortCache.at(instance.opId);
                if (ports.outputs.dirty)
                {
                    instance.graph->setAttr(instance.opId, "outputPortName", std::move(ports.outputs.names));
                }
                if (ports.inputs.dirty)
                {
                    instance.graph->setAttr(instance.opId, "inputPortName", std::move(ports.inputs.names));
                }
            }
        };
        try
        {
            for (const auto& graphEntry : design().graphs())
            {
                resolveGraph(*graphEntry.second);
            }
            if (!pendingOutputPorts.empty() || !pendingInputPorts.empty())
            {
                connectPendingPorts();
            }
        }
        catch (...)
        {
            // Keep the names in sync with any connections made before the failure.
            publishInstancePorts();
            throw;
        }
        publishInstancePorts();

        std::string message = "xmr ops=" + std::to_string(xmrOpCount);
        message.append(", reads=");
        message.append(std::to_string(xmrReadCount));
        message.append(", writes=");
        message.append(std::to_string(xmrWriteCount));
        message.append(", newInputPorts=");
        message.append(std::to_string(pendingInputPorts.size()));
        message.append(", newOutputPorts=");
        message.append(std::to_string(pendingOutputPorts.size()));
        message.append(result.changed ? ", changed=true" : ", changed=false");
        logDebug(std::move(message));
        for (const auto& trace : traces) trace->finish();
        return result;
    }

} // namespace wolvrix::lib::transform
