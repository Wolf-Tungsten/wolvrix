#include "native/module/methods.hpp"

#include "transform/semantic_exchange.hpp"
#include "native/session/storage.hpp"

#include <exception>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace wolvrix::app::pybind {
namespace {
wolvrix::lib::core::Graph* exchangeGraph(SessionHandle& session, const char* designKey, const char* top) {
    auto* design = sessionDesign(session, designKey);
    if (!design) { PyErr_Format(PyExc_KeyError, "design key not found: %s", designKey); return nullptr; }
    if (!top && design->topGraphs().size() != 1) {
        PyErr_SetString(PyExc_ValueError, "SemanticNode exchange requires exactly one top or an explicit top"); return nullptr;
    }
    auto* graph = design->findGraph(top ? std::string(top) : design->topGraphs()[0]);
    if (!graph) PyErr_SetString(PyExc_KeyError, "SemanticNode exchange graph not found");
    return graph;
}
PyObject* exchangeError(const std::exception& error) {
    PyErr_SetString(PyExc_RuntimeError, error.what()); return nullptr;
}
}
PyObject* py_session_semantic_snapshot(PyObject*, PyObject* args, PyObject* kwargs) {
    PyObject* capsule = nullptr;
    PyObject* detailIds = Py_None;
    const char *designKey = nullptr, *output = nullptr, *top = nullptr, *stage = "snapshot";
    int emitSerializationIdMap = 0, exportStateActions = 0;
    int rhsOnly = 0;
    int originsOnly = 0;
    const char* rhsNames = nullptr;
    static const char* names[] = {"session", "design", "output", "top", "stage", "detail_node_ids", "emit_serialization_id_map",
                                  "export_state_actions",
                                  "rhs_only", "rhs_names", "origins_only", nullptr};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "Oss|zsOpppzp", const_cast<char**>(names), &capsule, &designKey, &output, &top,
                                     &stage, &detailIds, &emitSerializationIdMap, &exportStateActions,
                                     &rhsOnly, &rhsNames, &originsOnly)) return nullptr;
    auto* session = getSessionHandle(capsule);
    if (!session) return nullptr;
    auto* graph = exchangeGraph(*session, designKey, top);
    if (!graph) return nullptr;
    try {
        if (originsOnly) {
            if (rhsOnly || rhsNames || detailIds != Py_None || emitSerializationIdMap || exportStateActions)
                throw std::invalid_argument("Node origin export cannot include a snapshot or RHS signatures");
            wolvrix::lib::transform::writeSemanticNodeOrigins(*graph, output);
            return Py_BuildValue("{s:O,s:s,s:s}", "success", Py_True, "output", output, "graph", graph->symbol().c_str());
        }
        if (rhsOnly) {
            if (detailIds != Py_None || emitSerializationIdMap || exportStateActions)
                throw std::invalid_argument("RHS-only export cannot include details or a serialization map");
            wolvrix::lib::transform::writeSemanticRhsSignatures(*graph, output, stage, rhsNames ? rhsNames : "");
            return Py_BuildValue("{s:O,s:s,s:s}", "success", Py_True, "output", output, "graph", graph->symbol().c_str());
        }
        if (rhsNames) throw std::invalid_argument("rhs_names requires rhs_only");
        std::vector<wolvrix::lib::core::SemanticId> selected;
        if (detailIds != Py_None) {
            const std::unique_ptr<PyObject, decltype(&Py_DecRef)> sequence(
                PySequence_Fast(detailIds, "detail_node_ids must be a sequence of positive Node IDs"), Py_DecRef);
            if (!sequence) return nullptr;
            const auto count = PySequence_Fast_GET_SIZE(sequence.get());
            selected.reserve(static_cast<std::size_t>(count));
            for (Py_ssize_t index = 0; index < count; ++index) {
                auto* item = PySequence_Fast_GET_ITEM(sequence.get(), index);
                if (!PyLong_Check(item) || PyBool_Check(item)) {
                    PyErr_SetString(PyExc_TypeError, "detail_node_ids entries must be integers");
                    return nullptr;
                }
                const auto id = PyLong_AsUnsignedLongLong(item);
                if (PyErr_Occurred()) return nullptr;
                if (!id || id > std::numeric_limits<wolvrix::lib::core::SemanticId>::max()) {
                    PyErr_SetString(PyExc_ValueError, "detail_node_ids entry is outside the Node ID range");
                    return nullptr;
                }
                selected.push_back(static_cast<wolvrix::lib::core::SemanticId>(id));
            }
        }
        wolvrix::lib::transform::writeSemanticSnapshot(*graph, output, {}, stage, selected,
                                                  emitSerializationIdMap != 0, exportStateActions != 0);
        return Py_BuildValue("{s:O,s:s,s:s}", "success", Py_True, "output", output, "graph", graph->symbol().c_str());
    } catch (const std::exception& error) { return exchangeError(error); }
}
PyObject* py_session_semantic_state_actions(PyObject*, PyObject* args, PyObject* kwargs) {
    PyObject* capsule = nullptr;
    const char *designKey = nullptr, *path = nullptr, *top = nullptr, *stage = "snapshot";
    static const char* names[] = {"session", "design", "path", "top", "stage", nullptr};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "Oss|zs", const_cast<char**>(names), &capsule, &designKey,
                                     &path, &top, &stage)) return nullptr;
    auto* session = getSessionHandle(capsule);
    if (!session) return nullptr;
    auto* graph = exchangeGraph(*session, designKey, top);
    if (!graph) return nullptr;
    try {
        wolvrix::lib::transform::writeSemanticStateActions(*graph, path, stage);
        return Py_BuildValue("{s:O,s:s,s:s}", "success", Py_True, "output", path,
                             "graph", graph->symbol().c_str());
    } catch (const std::exception& error) { return exchangeError(error); }
}
PyObject* py_session_semantic_exchange_start(PyObject*, PyObject* args, PyObject* kwargs) {
    PyObject* capsule = nullptr;
    const char *designKey = nullptr, *output = nullptr, *top = nullptr, *stage = "flatten";
    const char *pass = "comb-loop-elim,split-static-array", *sha = "";
    int validateAtFinish = 1, connectionEvidenceAtFinish = 0, diagnosticOperationRemovalOnly = 0;
    const char *passInstance = "";
    static const char* names[] = {"session", "design", "output", "top", "stage", "pass_name", "input_sha256", "validate_at_finish", "pass_instance", "connection_evidence_at_finish", "diagnostic_operation_removal_only", nullptr};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "Oss|zssspspp", const_cast<char**>(names), &capsule, &designKey, &output, &top, &stage, &pass, &sha, &validateAtFinish, &passInstance, &connectionEvidenceAtFinish, &diagnosticOperationRemovalOnly)) return nullptr;
    auto* session = getSessionHandle(capsule);
    if (!session) return nullptr;
    auto* graph = exchangeGraph(*session, designKey, top);
    if (!graph) return nullptr;
    try {
        auto& exchanges = session->semanticExchanges[designKey];
        if (exchanges.contains(graph->symbol())) throw std::logic_error("graph already has an exchange recorder");
        wolvrix::lib::transform::SemanticExchangeOptions options;
        options.directory = output; options.initialStage = stage; options.pass = pass; options.inputSha256 = sha;
        options.validateAtFinish = validateAtFinish != 0;
        options.connectionEvidenceAtFinish = connectionEvidenceAtFinish != 0;
        options.diagnosticOperationRemovalOnly = diagnosticOperationRemovalOnly != 0;
        options.passInstance = passInstance;
        exchanges.emplace(graph->symbol(), std::make_unique<wolvrix::lib::transform::SemanticNodeExchange>(*graph, std::move(options)));
        return Py_BuildValue("{s:O,s:s,s:s}", "success", Py_True, "output", output, "graph", graph->symbol().c_str());
    } catch (const std::exception& error) { return exchangeError(error); }
}
PyObject* py_session_semantic_exchange_finish(PyObject*, PyObject* args, PyObject* kwargs) {
    PyObject* capsule = nullptr;
    const char *designKey = nullptr, *top = nullptr, *stage = "split-static-array";
    static const char* names[] = {"session", "design", "top", "stage", nullptr};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "Os|zs", const_cast<char**>(names), &capsule, &designKey, &top, &stage)) return nullptr;
    auto* session = getSessionHandle(capsule);
    if (!session) return nullptr;
    auto* graph = exchangeGraph(*session, designKey, top);
    if (!graph) return nullptr;
    try {
        const auto design = session->semanticExchanges.find(designKey);
        if (design == session->semanticExchanges.end() || !design->second.contains(graph->symbol()))
            throw std::logic_error("graph has no active exchange recorder");
        design->second.at(graph->symbol())->finish(stage);
        design->second.erase(graph->symbol());
        return Py_BuildValue("{s:O,s:s}", "success", Py_True, "graph", graph->symbol().c_str());
    } catch (const std::exception& error) { return exchangeError(error); }
}
} // namespace wolvrix::app::pybind
