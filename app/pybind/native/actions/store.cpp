#include "native/module/methods.hpp"

#include "core/detail/firrtl_provenance.hpp"
#include "core/store.hpp"
#include "emit/grhsim/readable-store.hpp"
#include "native/diagnostics/to_python.hpp"
#include "native/session/storage.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <algorithm>
#include <filesystem>
#include <string>
#include <type_traits>
#include <vector>

namespace wolvrix::app::pybind
{

    namespace {
    template<typename T>
    PyObject *metadataValue(const T &value) {
        if constexpr (std::is_same_v<T, bool>) return PyBool_FromLong(value);
        else if constexpr (std::is_same_v<T, int64_t>) return PyLong_FromLongLong(value);
        else if constexpr (std::is_same_v<T, double>) return PyFloat_FromDouble(value);
        else if constexpr (std::is_same_v<T, std::string>) return PyUnicode_FromStringAndSize(value.data(), value.size());
        else {
            PyObject *list = PyList_New(value.size());
            if (!list) return nullptr;
            for (std::size_t i = 0; i < value.size(); ++i) {
                PyObject *item = metadataValue(typename T::value_type(value[i]));
                if (!item) { Py_DECREF(list); return nullptr; }
                PyList_SET_ITEM(list, i, item);
            }
            return list;
        }
    }
    }

    PyObject *py_session_graph_metadata(PyObject *, PyObject *args, PyObject *kwargs) {
        PyObject *sessionObj = nullptr;
        const char *designKey = nullptr;
        const char *top = nullptr;
        static const char *kwlist[] = {"session", "design", "top", nullptr};
        if (!PyArg_ParseTupleAndKeywords(args, kwargs, "Os|z", const_cast<char **>(kwlist),
                                        &sessionObj, &designKey, &top)) return nullptr;
        SessionHandle *session = getSessionHandle(sessionObj);
        if (!session) return nullptr;
        auto *design = sessionDesign(*session, designKey);
        if (!design) { PyErr_Format(PyExc_KeyError, "design key not found: %s", designKey); return nullptr; }
        if (!top && design->topGraphs().size() != 1) {
            PyErr_SetString(PyExc_ValueError, "graph_metadata requires exactly one top or an explicit top"); return nullptr;
        }
        auto *graph = design->findGraph(top ? std::string(top) : design->topGraphs()[0]);
        if (!graph) { PyErr_SetString(PyExc_KeyError, "top graph not found"); return nullptr; }
        PyObject *metadata = PyDict_New();
        if (!metadata) return nullptr;
        for (const auto &attr : graph->metadata()) {
            PyObject *value = std::visit([](const auto &value) { return metadataValue(value); }, attr.value);
            if (!value || PyDict_SetItemString(metadata, attr.key.c_str(), value) < 0) {
                Py_XDECREF(value); Py_DECREF(metadata); return nullptr;
            }
            Py_DECREF(value);
        }
        if (!wolvrix::lib::core::detail::firrtlProvenanceEnabled())
            return Py_BuildValue("{s:s,s:N}", "symbol", graph->symbol().c_str(), "metadata", metadata);
        using wolvrix::lib::transform::simplify::fixedPointBodyMetadata;
        auto coverage = wolvrix::lib::core::detail::firrtlCoverage(*graph);
        for (const auto& [name, body] : design->graphs()) {
            if (body.get() == graph || body->metadata(fixedPointBodyMetadata) !=
                    wolvrix::lib::core::AttributeValue(true)) continue;
            const auto detail = wolvrix::lib::core::detail::firrtlCoverage(*body);
            coverage.operations += detail.operations;
            coverage.sourced += detail.sourced;
            coverage.synthetic += detail.synthetic;
            coverage.missing += detail.missing;
            coverage.truncated += detail.truncated;
        }
        return Py_BuildValue("{s:s,s:N,s:{s:K,s:K,s:K,s:K,s:K}}",
            "symbol", graph->symbol().c_str(), "metadata", metadata, "firrtl_provenance",
            "operations", static_cast<unsigned long long>(coverage.operations),
            "sourced", static_cast<unsigned long long>(coverage.sourced),
            "synthetic", static_cast<unsigned long long>(coverage.synthetic),
            "missing", static_cast<unsigned long long>(coverage.missing),
            "truncated", static_cast<unsigned long long>(coverage.truncated));
    }

    PyObject *py_session_semantic_stats(PyObject *, PyObject *args, PyObject *kwargs) {
        PyObject *sessionObj = nullptr;
        const char *designKey = nullptr;
        static const char *kwlist[] = {"session", "design", nullptr};
        if (!PyArg_ParseTupleAndKeywords(args, kwargs, "Os", const_cast<char **>(kwlist),
                                        &sessionObj, &designKey)) return nullptr;
        SessionHandle *session = getSessionHandle(sessionObj);
        if (!session) return nullptr;
        auto *design = sessionDesign(*session, designKey);
        if (!design) { PyErr_Format(PyExc_KeyError, "design key not found: %s", designKey); return nullptr; }
        uint64_t trees = 0, paths = 0, nodes = 0, nameBytes = 0;
        uint64_t totalOps = 0, memberships = 0, anchors = 0, covered = 0, uncovered = 0, shared = 0, emptyNodes = 0;
        for (const auto &[symbol, graph] : design->graphs()) {
            (void)symbol;
            if (const auto *tree = graph->semanticTree()) {
                ++trees;
                paths += tree->pathCount() - 1;
                nodes += tree->size();
                nameBytes += tree->nameBytes();
                for (const auto id : tree->nodeIds()) {
                    emptyNodes += tree->operations(id).empty();
                    anchors += tree->anchors(id).size();
                }
            }
            for (const auto op : graph->operations()) {
                const auto ids = graph->opSemanticIds(op);
                ++totalOps;
                memberships += ids.size();
                covered += !ids.empty();
                uncovered += ids.empty();
                shared += ids.size() > 1;
            }
        }
        return Py_BuildValue("{s:K,s:K,s:K,s:K,s:K,s:K,s:K,s:K,s:K,s:K,s:K,s:K}",
                             "trees", static_cast<unsigned long long>(trees),
                             "root_path_count", static_cast<unsigned long long>(trees),
                             "path_count", static_cast<unsigned long long>(paths),
                             "node_count", static_cast<unsigned long long>(nodes),
                             "name_bytes", static_cast<unsigned long long>(nameBytes),
                             "total_op_count", static_cast<unsigned long long>(totalOps),
                             "op_membership_count", static_cast<unsigned long long>(memberships),
                             "anchor_membership_count", static_cast<unsigned long long>(anchors),
                             "covered_unique_op_count", static_cast<unsigned long long>(covered),
                             "uncovered_op_count", static_cast<unsigned long long>(uncovered),
                             "shared_op_count", static_cast<unsigned long long>(shared),
                             "empty_op_node_count", static_cast<unsigned long long>(emptyNodes));
    }

    PyObject *py_session_semantic_graphs(PyObject *, PyObject *args, PyObject *kwargs) {
        PyObject *sessionObj = nullptr;
        const char *designKey = nullptr;
        static const char *kwlist[] = {"session", "design", nullptr};
        if (!PyArg_ParseTupleAndKeywords(args, kwargs, "Os", const_cast<char **>(kwlist),
                                        &sessionObj, &designKey)) return nullptr;
        auto *session = getSessionHandle(sessionObj);
        if (!session) return nullptr;
        const auto *design = sessionDesign(*session, designKey);
        if (!design) { PyErr_Format(PyExc_KeyError, "design key not found: %s", designKey); return nullptr; }
        std::vector<std::string> graphs;
        for (const auto &[symbol, graph] : design->graphs())
            if (graph->semanticTree()) graphs.push_back(symbol);
        std::sort(graphs.begin(), graphs.end());
        return metadataValue(graphs);
    }

    PyObject *py_session_semantic_validate(PyObject *, PyObject *args, PyObject *kwargs) {
        PyObject *sessionObj = nullptr;
        const char *designKey = nullptr;
        static const char *kwlist[] = {"session", "design", nullptr};
        if (!PyArg_ParseTupleAndKeywords(args, kwargs, "Os", const_cast<char **>(kwlist),
                                        &sessionObj, &designKey)) return nullptr;
        SessionHandle *session = getSessionHandle(sessionObj);
        if (!session) return nullptr;
        auto *design = sessionDesign(*session, designKey);
        if (!design) { PyErr_Format(PyExc_KeyError, "design key not found: %s", designKey); return nullptr; }

        uint64_t errorCount = 0, checkedGraphs = 0;
        std::vector<std::string> examples;
        for (const auto &[symbol, graph] : design->graphs()) {
            ++checkedGraphs;
            const auto errors = graph->validateSemanticTree();
            errorCount += errors.size();
            for (const auto &error : errors)
                if (examples.size() < 8) examples.push_back(symbol + ": " + error);
        }
        PyObject *exampleList = metadataValue(examples);
        if (!exampleList) return nullptr;
        PyObject *result = Py_BuildValue("{s:O,s:K,s:K,s:N}",
            "valid", errorCount == 0 ? Py_True : Py_False,
            "error_count", static_cast<unsigned long long>(errorCount),
            "checked_graphs", static_cast<unsigned long long>(checkedGraphs),
            "examples", exampleList);
        if (!result) Py_DECREF(exampleList);
        return result;
    }

    PyObject *py_session_store_json(PyObject * /*self*/, PyObject *args, PyObject *kwargs)
    {
        PyObject *sessionObj = nullptr;
        const char *designKey = nullptr;
        const char *output = nullptr;
        const char *modeText = "pretty-compact";
        PyObject *topListObj = Py_None;
        int emitDefUsers = 0;
        int emitSourceLocations = 0;
        static const char *kwlist[] = {"session", "design", "output", "mode", "top",
                                       "emit_def_users", "emit_source_locations", nullptr};
        if (!PyArg_ParseTupleAndKeywords(args, kwargs, "Oss|sOpp", const_cast<char **>(kwlist),
                                         &sessionObj, &designKey, &output, &modeText, &topListObj,
                                         &emitDefUsers, &emitSourceLocations))
        {
            return nullptr;
        }
        SessionHandle *session = getSessionHandle(sessionObj);
        if (!session)
        {
            return nullptr;
        }
        auto *design = sessionDesign(*session, designKey);
        if (!design)
        {
            PyErr_Format(PyExc_KeyError, "design key not found: %s", designKey);
            return nullptr;
        }

        bool ok = false;
        const auto mode = parseJsonMode(modeText, ok);
        if (!ok)
        {
            PyErr_SetString(PyExc_ValueError, "unknown json mode");
            return nullptr;
        }

        std::vector<std::string> topNames;
        std::string error;
        if (!parseStringList(topListObj, topNames, error))
        {
            PyErr_SetString(PyExc_ValueError, error.c_str());
            return nullptr;
        }

        const std::filesystem::path outPath(output);
        const auto filename = outPath.filename().string();
        if (filename.empty())
        {
            PyErr_SetString(PyExc_ValueError, "store_json(...) expects an output file path");
            return nullptr;
        }

        wolvrix::lib::core::StoreDiagnostics diagnostics;
        wolvrix::lib::core::StoreJson store(&diagnostics);
        wolvrix::lib::core::StoreOptions options;
        options.jsonMode = mode;
        options.emitDefUsers = emitDefUsers != 0;
        options.emitSourceLocations = emitSourceLocations != 0;
        options.topOverrides = std::move(topNames);
        options.outputFilename = filename;
        if (!outPath.parent_path().empty())
        {
            options.outputDir = outPath.parent_path().string();
        }
        const auto result = store.store(*design, options);
        return makeActionResult(result.success && !diagnostics.hasError(),
                                diagnostics.messages(),
                                sessionDesignSourceManager(*session, designKey));
    }

    PyObject *py_session_store_text(PyObject *, PyObject *args, PyObject *kwargs)
    {
        PyObject *sessionObj = nullptr;
        const char *designKey = nullptr;
        const char *output = nullptr;
        PyObject *topListObj = Py_None;
        static const char *kwlist[] = {"session", "design", "output", "top", nullptr};
        if (!PyArg_ParseTupleAndKeywords(args, kwargs, "Oss|O", const_cast<char **>(kwlist),
                                        &sessionObj, &designKey, &output, &topListObj)) return nullptr;
        SessionHandle *session = getSessionHandle(sessionObj);
        if (!session) return nullptr;
        auto *design = sessionDesign(*session, designKey);
        if (!design) { PyErr_Format(PyExc_KeyError, "design key not found: %s", designKey); return nullptr; }
        std::vector<std::string> tops;
        std::string error;
        if (!parseStringList(topListObj, tops, error)) {
            PyErr_SetString(PyExc_ValueError, error.c_str()); return nullptr;
        }
        const std::filesystem::path path(output);
        if (path.filename().empty()) {
            PyErr_SetString(PyExc_ValueError, "store_text(...) expects an output file path"); return nullptr;
        }
        wolvrix::lib::core::StoreDiagnostics diagnostics;
        wolvrix::lib::emit::GrhsimReadableStore store(&diagnostics, &session->nativeValues);
        wolvrix::lib::core::StoreOptions options;
        options.outputFilename = path.filename().string();
        if (!path.parent_path().empty()) options.outputDir = path.parent_path().string();
        options.topOverrides = std::move(tops);
        const auto result = store.store(*design, options);
        return makeActionResult(result.success && !diagnostics.hasError(), diagnostics.messages(),
                                sessionDesignSourceManager(*session, designKey));
    }

} // namespace wolvrix::app::pybind
