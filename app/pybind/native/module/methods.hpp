#ifndef WOLVRIX_APP_PYBIND_NATIVE_MODULE_METHODS_HPP
#define WOLVRIX_APP_PYBIND_NATIVE_MODULE_METHODS_HPP

#include <Python.h>

namespace wolvrix::app::pybind
{

    PyObject *py_allocator_configuration(PyObject *self, PyObject *args);
    PyObject *py_allocator_statistics(PyObject *self, PyObject *args);
    PyObject *py_graph_profile_stats(PyObject *self, PyObject *args);
    PyObject *py_create_session(PyObject *self, PyObject *args);
    PyObject *py_session_close(PyObject *self, PyObject *args);
    PyObject *py_session_contains(PyObject *self, PyObject *args);
    PyObject *py_session_keys(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_kind(PyObject *self, PyObject *args);
    PyObject *py_session_get_value(PyObject *self, PyObject *args);
    PyObject *py_session_export(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_put_python(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_delete(PyObject *self, PyObject *args);
    PyObject *py_session_copy(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_rename(PyObject *self, PyObject *args, PyObject *kwargs);

    PyObject *py_session_read_sv(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_read_sources(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_read_firrtl(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_read_json_file(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_load_json_text(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_clone_design(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_run_pass(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_run_pass_batch(PyObject *self, PyObject *args, PyObject *kwargs);

    PyObject *py_session_store_json(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_store_text(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_graph_metadata(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_semantic_stats(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_semantic_validate(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_semantic_snapshot(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_semantic_state_actions(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_semantic_graphs(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_semantic_exchange_start(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_semantic_exchange_finish(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_emit_sv(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_emit_grhsim_cpu_st_cpp(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_emit_grhsim_single_clock_cpu_st_cpp(PyObject *self, PyObject *args, PyObject *kwargs);
    PyObject *py_session_emit_verilator_repcut_package(PyObject *self, PyObject *args, PyObject *kwargs);

    PyObject *py_list_passes(PyObject *self, PyObject *args);

} // namespace wolvrix::app::pybind

#endif // WOLVRIX_APP_PYBIND_NATIVE_MODULE_METHODS_HPP
