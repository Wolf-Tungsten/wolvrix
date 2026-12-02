#include "native/module/methods.hpp"

#include "emit/system_verilog.hpp"
#include "emit/grhsim/cpu-st-cpp.hpp"
#include "emit/verilator_repcut_package.hpp"
#include "native/diagnostics/to_python.hpp"
#include "native/session/storage.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace wolvrix::app::pybind
{

    template<class Emitter>
    static PyObject *emitGrhSimCpp(PyObject *args, PyObject *kwargs)
    {
        PyObject *sessionObj = nullptr;
        const char *designKey = nullptr;
        const char *output = nullptr;
        PyObject *topObj = Py_None;
        unsigned long long maxFunctionLines = 1024;
        unsigned long long maxTuBytes = 1024 * 1024;
        unsigned long long maxRound = 100000;
        int waveform = 0;
        int traceUnderscore = 0;
        int executionCounters = 0;
        unsigned long long maxOutputFileBytes = 4ULL * 1024 * 1024 * 1024;
        int shadowCommit = 1, inlineSupernodes = 1, branchlessPublications = 1;
        int privateMuxRegions = 1, compactBoundaries = 1, privateMuxThreshold = 5;
        int inspectionArtifacts = 1;
        int splitSiblingMarking = 0;
        int hoistCommitWordEnable = 0;
        int groupCommitEvents = 0;
        const char *sparseCommitWords = "";
        const char *sparseComputeBytes = "";
        int guardComputeBatches = 0;
        int unrollSiblingMarking = 0;
        int preciseScalarShadows = 0;
        int restoreConsumedSiblingBit = 0;
        int guardWriteArguments = 0;
        int nestedPrivateMuxRegions = 0;
        unsigned long long inlineComputeSegmentBytes = 0;
        int guardInlineComputeWords = 0;
        int commitDirtyHints = 0;
        int denseNextArrays = 0;
        int sparseNextCommit = 0;
        int compactSupernodeExpressions = 0;
        int fusePrivateMuxRegions = 0;
        int compactNextArrays = 0;
        int compactComputeDispatch = 0;
        int groupScalarNext = 0;
        unsigned long long smallNextArrayBytes = 0;
        int bitmapNextArrayRows = 0, prioritizeArrayWriters = 0, alignArrayWriterChunks = 0;
        int sparseComputeWords = 0;
        int computeInlineMaxLines = -1;
        static const char *kwlist[] = {"session", "design", "output", "top", "max_function_lines", "max_tu_bytes",
                                      "max_round", "waveform", "trace_underscore_values", "execution_counters",
                                      "max_output_file_bytes", "shadow_commit", "inline_supernodes", "branchless_publications",
                                      "private_mux_regions", "compact_boundaries", "private_mux_threshold",
                                      "inspection_artifacts", "split_sibling_marking", "sparse_commit_words",
                                      "hoist_commit_word_enable", "sparse_compute_bytes", "group_commit_events",
                                      "guard_compute_batches", "unroll_sibling_marking", "precise_scalar_shadows",
                                      "restore_consumed_sibling_bit", "guard_write_arguments",
                                      "inline_compute_segment_bytes", "nested_private_mux_regions",
                                      "guard_inline_compute_words", "commit_dirty_hints", "dense_next_arrays",
                                      "sparse_next_commit", "compact_supernode_expressions",
                                      "compact_next_arrays", "compact_compute_dispatch", "group_scalar_next",
                                      "fuse_private_mux_regions", "small_next_array_bytes", "bitmap_next_array_rows",
                                      "prioritize_array_writers", "align_array_writer_chunks", "sparse_compute_words",
                                      "compute_inline_max_lines", nullptr};
        if (!PyArg_ParseTupleAndKeywords(args, kwargs, "Oss|OKKKpppKpppppippspsppppppKppppppppppKppppi", const_cast<char **>(kwlist),
                &sessionObj, &designKey, &output, &topObj, &maxFunctionLines, &maxTuBytes, &maxRound,
                &waveform, &traceUnderscore, &executionCounters, &maxOutputFileBytes,
                &shadowCommit, &inlineSupernodes, &branchlessPublications, &privateMuxRegions, &compactBoundaries,
                &privateMuxThreshold, &inspectionArtifacts, &splitSiblingMarking, &sparseCommitWords,
                &hoistCommitWordEnable, &sparseComputeBytes, &groupCommitEvents, &guardComputeBatches,
                &unrollSiblingMarking, &preciseScalarShadows, &restoreConsumedSiblingBit, &guardWriteArguments,
                &inlineComputeSegmentBytes, &nestedPrivateMuxRegions, &guardInlineComputeWords,
                &commitDirtyHints, &denseNextArrays, &sparseNextCommit, &compactSupernodeExpressions,
                &compactNextArrays, &compactComputeDispatch, &groupScalarNext, &fusePrivateMuxRegions,
                &smallNextArrayBytes, &bitmapNextArrayRows, &prioritizeArrayWriters, &alignArrayWriterChunks,
                &sparseComputeWords, &computeInlineMaxLines)) return nullptr;
        if (!maxOutputFileBytes) { PyErr_SetString(PyExc_ValueError, "max_output_file_bytes must be positive"); return nullptr; }
        if (privateMuxThreshold < 0) { PyErr_SetString(PyExc_ValueError, "private_mux_threshold must be nonnegative"); return nullptr; }
        SessionHandle *session = getSessionHandle(sessionObj);
        if (!session) return nullptr;
        auto *design = sessionDesign(*session, designKey);
        if (!design) { PyErr_Format(PyExc_KeyError, "design key not found: %s", designKey); return nullptr; }
        wolvrix::lib::core::EmitOptions options;
        std::string error;
        if (!parseStringList(topObj, options.topOverrides, error)) {
            PyErr_SetString(PyExc_ValueError, error.c_str()); return nullptr;
        }
        options.outputDir = output;
        options.maxOutputFileBytes = maxOutputFileBytes;
        options.session = &session->nativeValues;
        options.traceUnderscoreValues = traceUnderscore != 0;
        options.attributes = {{"max-function-lines", std::to_string(maxFunctionLines)},
                              {"max-tu-bytes", std::to_string(maxTuBytes)}, {"max-round", std::to_string(maxRound)},
                              {"waveform", waveform ? "declared-symbols" : "none"},
                              {"shadow-commit", shadowCommit ? "on" : "off"},
                              {"inline-supernodes", inlineSupernodes ? "on" : "off"},
                              {"branchless-publications", branchlessPublications ? "on" : "off"},
                              {"private-mux-regions", privateMuxRegions ? "on" : "off"},
                              {"compact-boundaries", compactBoundaries ? "on" : "off"},
                              {"inspection-artifacts", inspectionArtifacts ? "on" : "off"},
                              {"private-mux-threshold", std::to_string(privateMuxThreshold)}};
        if (executionCounters) options.attributes["execution-counters"] = "on";
        if (splitSiblingMarking) options.attributes["split-sibling-marking"] = "on";
        if (*sparseCommitWords) options.attributes["sparse-commit-words"] = sparseCommitWords;
        if (hoistCommitWordEnable) options.attributes["hoist-commit-word-enable"] = "on";
        if (*sparseComputeBytes) options.attributes["sparse-compute-bytes"] = sparseComputeBytes;
        if (groupCommitEvents) options.attributes["group-commit-events"] = "on";
        if (guardComputeBatches) options.attributes["guard-compute-batches"] = "on";
        if (unrollSiblingMarking) options.attributes["unroll-sibling-marking"] = "on";
        if (preciseScalarShadows) options.attributes["precise-scalar-shadows"] = "on";
        if (restoreConsumedSiblingBit) options.attributes["restore-consumed-sibling-bit"] = "on";
        if (guardWriteArguments) options.attributes["guard-write-arguments"] = "on";
        if (nestedPrivateMuxRegions) options.attributes["nested-private-mux-regions"] = "on";
        if (guardInlineComputeWords) options.attributes["guard-inline-compute-words"] = "on";
        if (commitDirtyHints) options.attributes["commit-dirty-hints"] = "on";
        if (denseNextArrays) options.attributes["dense-next-arrays"] = "on";
        if (sparseNextCommit) options.attributes["sparse-next-commit"] = "on";
        if (compactSupernodeExpressions) options.attributes["compact-supernode-expressions"] = "on";
        if (fusePrivateMuxRegions) options.attributes["fuse-private-mux-regions"] = "on";
        if (compactNextArrays) options.attributes["compact-next-arrays"] = "on";
        if (compactComputeDispatch) options.attributes["compact-compute-dispatch"] = "on";
        if (groupScalarNext) options.attributes["group-scalar-next"] = "on";
        if (smallNextArrayBytes)
            options.attributes["small-next-array-bytes"] = std::to_string(smallNextArrayBytes);
        if (bitmapNextArrayRows) options.attributes["bitmap-next-array-rows"] = "on";
        if (prioritizeArrayWriters) options.attributes["prioritize-array-writers"] = "on";
        if (alignArrayWriterChunks) options.attributes["align-array-writer-chunks"] = "on";
        if (sparseComputeWords) options.attributes["sparse-compute-words"] = "on";
        if (computeInlineMaxLines >= 0)
            options.attributes["compute-inline-max-lines"] = std::to_string(computeInlineMaxLines);
        if (inlineComputeSegmentBytes)
            options.attributes["inline-compute-segment-bytes"] = std::to_string(inlineComputeSegmentBytes);
        wolvrix::lib::core::EmitDiagnostics diagnostics;
        Emitter emitter(&diagnostics);
        const auto result = emitter.emit(*design, options);
        return makeActionResult(result.success && !diagnostics.hasError(), diagnostics.messages(),
                                sessionDesignSourceManager(*session, designKey));
    }

    PyObject *py_session_emit_grhsim_cpu_st_cpp(PyObject *, PyObject *args, PyObject *kwargs)
    {
        return emitGrhSimCpp<wolvrix::lib::emit::GrhSimCpuStCpp>(args, kwargs);
    }

    PyObject *py_session_emit_grhsim_single_clock_cpu_st_cpp(PyObject *, PyObject *args, PyObject *kwargs)
    {
        return emitGrhSimCpp<wolvrix::lib::emit::GrhSimSingleClockCpuStCpp>(args, kwargs);
    }

    PyObject *py_session_emit_sv(PyObject * /*self*/, PyObject *args, PyObject *kwargs)
    {
        PyObject *sessionObj = nullptr;
        const char *designKey = nullptr;
        const char *output = nullptr;
        PyObject *topListObj = Py_None;
        int splitModules = 0;
        static const char *kwlist[] = {"session", "design", "output", "top", "split_modules", nullptr};
        if (!PyArg_ParseTupleAndKeywords(args, kwargs, "Oss|Op", const_cast<char **>(kwlist),
                                         &sessionObj, &designKey, &output, &topListObj, &splitModules))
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

        std::vector<std::string> topNames;
        std::string error;
        if (!parseStringList(topListObj, topNames, error))
        {
            PyErr_SetString(PyExc_ValueError, error.c_str());
            return nullptr;
        }

        wolvrix::lib::core::EmitDiagnostics diagnostics;
        wolvrix::lib::emit::EmitSystemVerilog emitter(&diagnostics);
        wolvrix::lib::core::EmitOptions options;
        options.splitModules = splitModules != 0;
        const std::filesystem::path outPath(output);
        if (options.splitModules)
        {
            if (outPath.has_extension() && outPath.extension() == ".sv")
            {
                PyErr_SetString(PyExc_ValueError,
                                "emit_sv(..., split_modules=True) expects an output directory, not a .sv file path");
                return nullptr;
            }
            options.outputDir = outPath.string();
        }
        else
        {
            const auto filename = outPath.filename().string();
            if (filename.empty())
            {
                PyErr_SetString(PyExc_ValueError,
                                "emit_sv(..., split_modules=False) expects an output file path");
                return nullptr;
            }
            options.outputFilename = filename;
            if (!outPath.parent_path().empty())
            {
                options.outputDir = outPath.parent_path().string();
            }
        }
        options.topOverrides = std::move(topNames);

        const auto result = emitter.emit(*design, options);
        return makeActionResult(result.success && !diagnostics.hasError(),
                                diagnostics.messages(),
                                sessionDesignSourceManager(*session, designKey));
    }

    PyObject *py_session_emit_verilator_repcut_package(PyObject * /*self*/, PyObject *args, PyObject *kwargs)
    {
        PyObject *sessionObj = nullptr;
        const char *designKey = nullptr;
        const char *output = nullptr;
        PyObject *topListObj = Py_None;
        static const char *kwlist[] = {"session", "design", "output", "top", nullptr};
        if (!PyArg_ParseTupleAndKeywords(args, kwargs, "Oss|O", const_cast<char **>(kwlist),
                                         &sessionObj, &designKey, &output, &topListObj))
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

        std::vector<std::string> topNames;
        std::string error;
        if (!parseStringList(topListObj, topNames, error))
        {
            PyErr_SetString(PyExc_ValueError, error.c_str());
            return nullptr;
        }

        wolvrix::lib::core::EmitDiagnostics diagnostics;
        wolvrix::lib::emit::EmitVerilatorRepCutPackage emitter(&diagnostics);
        wolvrix::lib::core::EmitOptions options;
        const std::filesystem::path outPath(output);
        if (outPath.empty())
        {
            PyErr_SetString(PyExc_ValueError,
                            "emit_verilator_repcut_package(...) expects an output directory");
            return nullptr;
        }
        options.outputDir = outPath.string();
        options.topOverrides = std::move(topNames);

        const auto result = emitter.emit(*design, options);
        return makeActionResult(result.success && !diagnostics.hasError(),
                                diagnostics.messages(),
                                sessionDesignSourceManager(*session, designKey));
    }

} // namespace wolvrix::app::pybind
