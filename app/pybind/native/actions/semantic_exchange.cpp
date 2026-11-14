#include "native/module/methods.hpp"

#include "core/semantic_exchange.hpp"
#include "native/session/storage.hpp"

#include <exception>
#include <stdexcept>
#include <string>

namespace wolvrix::app::pybind {
namespace {
wolvrix::lib::grh::Graph* exchangeGraph(SessionHandle& session, const char* designKey, const char* top) {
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
    const char *designKey = nullptr, *output = nullptr, *top = nullptr, *stage = "snapshot";
    static const char* names[] = {"session", "design", "output", "top", "stage", nullptr};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "Oss|zs", const_cast<char**>(names), &capsule, &designKey, &output, &top, &stage)) return nullptr;
    auto* session = getSessionHandle(capsule);
    if (!session) return nullptr;
    auto* graph = exchangeGraph(*session, designKey, top);
    if (!graph) return nullptr;
    try {
        wolvrix::lib::grh::writeSemanticSnapshot(*graph, output, {}, stage);
        return Py_BuildValue("{s:O,s:s,s:s}", "success", Py_True, "output", output, "graph", graph->symbol().c_str());
    } catch (const std::exception& error) { return exchangeError(error); }
}
PyObject* py_session_semantic_exchange_start(PyObject*, PyObject* args, PyObject* kwargs) {
    PyObject* capsule = nullptr;
    const char *designKey = nullptr, *output = nullptr, *top = nullptr, *stage = "flatten";
    const char *pass = "comb-loop-elim,split-static-array", *sha = "";
    int validateAtFinish = 1;
    static const char* names[] = {"session", "design", "output", "top", "stage", "pass_name", "input_sha256", "validate_at_finish", nullptr};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "Oss|zsssp", const_cast<char**>(names), &capsule, &designKey, &output, &top, &stage, &pass, &sha, &validateAtFinish)) return nullptr;
    auto* session = getSessionHandle(capsule);
    if (!session) return nullptr;
    auto* graph = exchangeGraph(*session, designKey, top);
    if (!graph) return nullptr;
    try {
        auto& exchanges = session->semanticExchanges[designKey];
        if (exchanges.contains(graph->symbol())) throw std::logic_error("graph already has an exchange recorder");
        wolvrix::lib::grh::SemanticExchangeOptions options;
        options.directory = output; options.initialStage = stage; options.pass = pass; options.inputSha256 = sha;
        options.validateAtFinish = validateAtFinish != 0;
        exchanges.emplace(graph->symbol(), std::make_unique<wolvrix::lib::grh::SemanticNodeExchange>(*graph, std::move(options)));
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
