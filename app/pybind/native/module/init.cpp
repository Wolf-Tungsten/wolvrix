#include <Python.h>

#include "core/detail/allocator.hpp"
#include "core/detail/graph_profile.hpp"
#include "core/wolvrix.hpp"
#include "native/module/methods.hpp"

namespace wolvrix::app::pybind {

PyObject *py_graph_profile_stats(PyObject *, PyObject *) {
    if (!::wolvrix::lib::core::detail::graphProfileEnabled()) {
        Py_RETURN_NONE;
    }
    const auto stats = ::wolvrix::lib::core::detail::graphProfileStats();
    return Py_BuildValue("{s:K,s:K,s:K,s:K,s:K,s:K,s:K,s:K,s:K}",
                         "symbol_inserts", static_cast<unsigned long long>(stats.symbolInserts),
                         "attribute_writes", static_cast<unsigned long long>(stats.attributeWrites),
                         "attribute_bytes", static_cast<unsigned long long>(stats.attributeBytes),
                         "src_loc_writes", static_cast<unsigned long long>(stats.srcLocWrites),
                         "src_loc_bytes", static_cast<unsigned long long>(stats.srcLocBytes),
                         "value_creations", static_cast<unsigned long long>(stats.valueAllocations),
                         "operation_creations", static_cast<unsigned long long>(stats.operationAllocations),
                         "freeze_count", static_cast<unsigned long long>(stats.freezeCount),
                         "thaw_count", static_cast<unsigned long long>(stats.thawCount));
}

PyObject *py_allocator_configuration(PyObject *, PyObject *) {
    const auto config = wolvrix::lib::core::detail::configuration();
    PyObject *genericCollect;
    if (config.genericCollect > 0) {
        genericCollect = PyLong_FromLong(config.genericCollect);
    } else {
        Py_INCREF(Py_None);
        genericCollect = Py_None;
    }
    if (!genericCollect) {
        return nullptr;
    }
    return Py_BuildValue("{s:O,s:O,s:N}", "mimalloc", config.mimalloc ? Py_True : Py_False,
                         "project_defaults", config.projectDefaults ? Py_True : Py_False,
                         "generic_collect", genericCollect);
}

PyObject *py_allocator_statistics(PyObject *, PyObject *) {
    const auto stats = wolvrix::lib::core::detail::statistics();
    if (!stats.enabled) {
        Py_RETURN_NONE;
    }
    return Py_BuildValue("{s:s,s:K,s:K,s:K,s:L,s:O}",
                         "source", "bundled-mimalloc-MI_STAT=1",
                         "allocations", static_cast<unsigned long long>(stats.allocations),
                         "normal_allocations", static_cast<unsigned long long>(stats.normalAllocations),
                         "huge_allocations", static_cast<unsigned long long>(stats.hugeAllocations),
                         "live_allocator_threads", static_cast<long long>(stats.liveThreads),
                         "all_threads_merged", stats.liveThreads == 0 ? Py_True : Py_False);
}

} // namespace wolvrix::app::pybind

static PyMethodDef WolvrixMethods[] = {
    {"allocator_statistics", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_allocator_statistics), METH_NOARGS,
     "Private diagnostic allocation counters for the bundled MI_STAT=1 build, or None."},
    {"graph_profile_stats", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_graph_profile_stats), METH_NOARGS,
     "Private graph storage counters, or None when WOLVRIX_GRH_PROFILE is disabled."},
    {"allocator_configuration", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_allocator_configuration), METH_NOARGS,
     "Private benchmark diagnostics for the effective native allocator configuration."},
    {"create_session", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_create_session), METH_NOARGS,
     "create_session() -> Session capsule"},
    {"session_close", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_close), METH_VARARGS,
     "session_close(session)"},
    {"session_contains", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_contains), METH_VARARGS,
     "session_contains(session, key) -> bool"},
    {"session_keys", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_keys), METH_VARARGS | METH_KEYWORDS,
     "session_keys(session, prefix=None, kind=None) -> list[str]"},
    {"session_kind", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_kind), METH_VARARGS,
     "session_kind(session, key) -> str"},
    {"session_get_value", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_get_value), METH_VARARGS,
     "session_get_value(session, key) -> (storage, kind, payload)"},
    {"session_export", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_export), METH_VARARGS | METH_KEYWORDS,
     "session_export(session, key, view='text') -> object"},
    {"session_put_python", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_put_python), METH_VARARGS | METH_KEYWORDS,
     "session_put_python(session, key, value, kind, replace=False)"},
    {"session_delete", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_delete), METH_VARARGS,
     "session_delete(session, key)"},
    {"session_copy", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_copy), METH_VARARGS | METH_KEYWORDS,
     "session_copy(session, src, dst, replace=False)"},
    {"session_rename", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_rename), METH_VARARGS | METH_KEYWORDS,
     "session_rename(session, src, dst, replace=False)"},
    {"session_read_sv", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_read_sv), METH_VARARGS | METH_KEYWORDS,
     "session_read_sv(session, path, out_design, slang_args=None, replace=False, log_level='info') -> (success, diagnostics)"},
    {"session_read_sources", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_read_sources), METH_VARARGS | METH_KEYWORDS,
     "Read and link a mixed source request transactionally."},
    {"session_read_firrtl", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_read_firrtl), METH_VARARGS | METH_KEYWORDS,
     "Read FIRRTL and optional SystemVerilog implementations transactionally."},
    {"session_read_json_file", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_read_json_file), METH_VARARGS | METH_KEYWORDS,
     "session_read_json_file(session, path, out_design, replace=False) -> (success, diagnostics)"},
    {"session_load_json_text", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_load_json_text), METH_VARARGS | METH_KEYWORDS,
     "session_load_json_text(session, text, out_design, replace=False) -> (success, diagnostics)"},
    {"session_clone_design", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_clone_design), METH_VARARGS | METH_KEYWORDS,
     "session_clone_design(session, design, out_design, replace=False) -> (success, diagnostics)"},
    {"session_run_pass", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_run_pass), METH_VARARGS | METH_KEYWORDS,
     "session_run_pass(session, name, design, args=None, dryrun=False, log_level='warn') -> (success, changed, diagnostics)"},
    {"session_run_pass_batch", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_run_pass_batch), METH_VARARGS | METH_KEYWORDS,
     "Run one F33 pass on independent sessions under an aggregate native timer."},
    {"session_store_json", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_store_json), METH_VARARGS | METH_KEYWORDS,
     "session_store_json(session, design, output, mode='pretty-compact', top=None) -> (success, diagnostics)"},
    {"session_store_text", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_store_text), METH_VARARGS | METH_KEYWORDS,
     "session_store_text(session, design, output, top=None) -> (success, diagnostics)"},
    {"session_graph_metadata", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_graph_metadata), METH_VARARGS | METH_KEYWORDS,
     "Read graph metadata without exporting graph entities or resolved analysis IDs."},
    {"session_semantic_stats", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_semantic_stats), METH_VARARGS | METH_KEYWORDS,
     "Count SemanticTree nodes and value/operation SemanticId associations in a loaded design."},
    {"session_semantic_validate", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_semantic_validate), METH_VARARGS | METH_KEYWORDS,
     "Validate unique instance paths and register symbols against SemanticTree paths."},
    {"session_semantic_snapshot", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_semantic_snapshot), METH_VARARGS | METH_KEYWORDS,
     "Export the native static SemanticNode and connection inventories as two TSV files."},
    {"session_semantic_state_actions", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_semantic_state_actions), METH_VARARGS | METH_KEYWORDS,
     "Export live storage declarations and state read/write actions."},
    {"session_semantic_graphs", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_semantic_graphs), METH_VARARGS | METH_KEYWORDS,
     "Return module names with a SemanticTree."},
    {"session_semantic_exchange_start", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_semantic_exchange_start), METH_VARARGS | METH_KEYWORDS,
     "Start a native five-file SemanticNode exchange recorder."},
    {"session_semantic_exchange_finish", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_semantic_exchange_finish), METH_VARARGS | METH_KEYWORDS,
     "Finish the native recorder and export the actual after inventory and self-contained evolution."},
    {"session_emit_sv", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_emit_sv), METH_VARARGS | METH_KEYWORDS,
     "session_emit_sv(session, design, output, top=None, split_modules=False) -> (success, diagnostics)"},
    {"session_emit_grhsim_cpu_st_cpp", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_emit_grhsim_cpu_st_cpp),
     METH_VARARGS | METH_KEYWORDS, "Emit the partitioned ordinary GRH design using its current CommitSchedule."},
    {"session_emit_grhsim_single_clock_cpu_st_cpp", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_emit_grhsim_single_clock_cpu_st_cpp),
     METH_VARARGS | METH_KEYWORDS, "Emit a partitioned, single-clock FIRRTL model."},
    {"session_emit_verilator_repcut_package",
     reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_session_emit_verilator_repcut_package),
     METH_VARARGS | METH_KEYWORDS,
     "session_emit_verilator_repcut_package(session, design, output, top=None) -> (success, diagnostics)"},
    {"list_passes", reinterpret_cast<PyCFunction>(wolvrix::app::pybind::py_list_passes), METH_NOARGS,
     "list_passes() -> list[str]"},
    {nullptr, nullptr, 0, nullptr},
};

static PyModuleDef WolvrixModule = {
    PyModuleDef_HEAD_INIT,
    "_wolvrix",
    "Wolvrix native bindings",
    -1,
    WolvrixMethods,
};

PyMODINIT_FUNC PyInit__wolvrix(void)
{
    return PyModule_Create(&WolvrixModule);
}
