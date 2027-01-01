cmake_minimum_required(VERSION 3.26)
project(wolvrix VERSION 0.1.0 LANGUAGES C CXX)

find_package(Git QUIET)
set(WOLVRIX_GIT_SHA "unknown")
set(WOLVRIX_GIT_DATE "unknown")
if (GIT_FOUND AND EXISTS "${CMAKE_SOURCE_DIR}/.git")
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse --short=12 HEAD
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        OUTPUT_VARIABLE WOLVRIX_GIT_SHA
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" show -s --format=%cs HEAD
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        OUTPUT_VARIABLE WOLVRIX_GIT_DATE
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
endif()

# Toolchain / language
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if (NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS "Debug" "Release" "RelWithDebInfo" "MinSizeRel")
endif()

# Generate compile_commands.json for IDEs by default.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Ensure static dependencies can link into shared libs.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Output directories (avoid per-target duplication)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# Ensure important runtime/artifact directories exist at configure time
file(MAKE_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")

# slang's mimalloc integration replaces global C++ new/delete, including GRH
# containers. Keep the allocator choice explicit at the project boundary.
option(SLANG_USE_MIMALLOC "Use mimalloc for global C++ allocations" ON)
set(WOLVRIX_MIMALLOC_GENERIC_COLLECT "1000000" CACHE STRING
    "Generic allocation slow paths between bundled mimalloc whole-heap scans")
option(WOLVRIX_MIMALLOC_STATS "Count bundled mimalloc allocations for diagnostic runs" OFF)
add_subdirectory(external/slang)

option(WOLVRIX_ENABLE_LIBFST "Enable vendored libfst integration" ON)
set(WOLVRIX_HAVE_LIBFST 0)
if (WOLVRIX_ENABLE_LIBFST AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/libfst/src/fstapi.c")
    find_package(ZLIB REQUIRED)
    add_library(wolvrix-libfst STATIC
        external/libfst/src/fastlz.c
        external/libfst/src/fstapi.c
        external/libfst/src/lz4.c
    )
    target_include_directories(wolvrix-libfst
        PUBLIC
            external/libfst/src
    )
    target_compile_definitions(wolvrix-libfst
        PRIVATE
            _GNU_SOURCE
    )
    target_link_libraries(wolvrix-libfst
        PUBLIC
            ZLIB::ZLIB
    )
    set(WOLVRIX_HAVE_LIBFST 1)
    message(STATUS "libfst enabled from vendored source")
elseif (NOT WOLVRIX_ENABLE_LIBFST)
    message(STATUS "libfst disabled by WOLVRIX_ENABLE_LIBFST=OFF")
else()
    message(WARNING "Vendored libfst not available; grhsim waveform emission will be unavailable")
endif()

# Libraries
add_library(wolvrix-grh-core-objects OBJECT
    lib/core/allocator.cpp
    lib/core/diagnostics.cpp
    lib/core/wolvrix.cpp
    lib/core/semantic_tree.cpp
    lib/core/op_definition.cpp
    lib/core/load.cpp
    lib/core/emit.cpp
    lib/core/toposort.cpp
    lib/core/store.cpp
    lib/core/transform.cpp
    lib/core/generation_options.cpp
)
target_include_directories(wolvrix-grh-core-objects PUBLIC include)
target_link_libraries(wolvrix-grh-core-objects PUBLIC slang::slang)

add_library(wolvrix-grh-core STATIC $<TARGET_OBJECTS:wolvrix-grh-core-objects>)
target_include_directories(wolvrix-grh-core PUBLIC include)
target_link_libraries(wolvrix-grh-core PUBLIC slang::slang)
add_library(wolvrix::grh-core ALIAS wolvrix-grh-core)

set(WOLVRIX_LIB_SOURCES
    lib/core/sample_replay.cpp
    lib/dialect/grh/builders.cpp
    lib/dialect/grh/ops.cpp
    lib/dialect/grhsim/ops.cpp
    lib/emit/grhsim/readable-store.cpp
    lib/emit/system_verilog.cpp
    lib/emit/verilator_repcut_package.cpp
    lib/ingest/sv.cpp
    lib/ingest/driver.cpp
    lib/ingest/mixed.cpp
    lib/ingest/node_attributes.cpp
    lib/ingest/firrtl.cpp
    lib/ingest/firrtl/incremental.cpp
    lib/ingest/firrtl/module_cache.cpp
    lib/ingest/firrtl/source.cpp
    lib/ingest/firrtl/lexer.cpp
    lib/ingest/firrtl/parser.cpp
    lib/ingest/firrtl/choices.cpp
    lib/ingest/firrtl/semantic.cpp
    lib/ingest/firrtl/memory.cpp
    lib/ingest/firrtl/annotations.cpp
    lib/ingest/firrtl/full_reset.cpp
    lib/ingest/firrtl/wiring.cpp
    lib/ingest/firrtl/lower.cpp
    lib/transform/pass_factory.cpp
    lib/transform/activity_schedule.cpp
    lib/transform/grhsim/validation.cpp
    lib/transform/grhsim/grh-to-grhsim.cpp
    lib/transform/grhsim-simplify/eliminate.cpp
    lib/transform/grhsim-simplify/import.cpp
    lib/transform/grhsim-simplify/local-rules.cpp
    lib/transform/grhsim-simplify/normalize.cpp
    lib/transform/grhsim-reconstruct/idioms.cpp
    lib/transform/grhsim-progsynth/local-synth.cpp
    lib/transform/grhsim-progsynth/route-coalesce.cpp
    lib/transform/grhsim-progsynth/masked-pop-matrix.cpp
    lib/transform/grhsim-progsynth/histogram.cpp
    lib/transform/grhsim-progsynth/decode-dictionary.cpp
    lib/transform/grhsim-progsynth/segment-tile.cpp
    lib/transform/grhsim-progsynth/array-loop-opt.cpp
    lib/transform/grhsim-simplify/passes.cpp
    lib/transform/grhsim-simplify/two-state-map.cpp
    lib/transform/grhsim-simplify/shape-rules.cpp
    lib/transform/grhsim-simplify/state-declarations.cpp
    lib/transform/grhsim-simplify/bitplane-transpose.cpp
    lib/transform/grhsim-simplify/verify.cpp
    lib/transform/grhsim-simplify/assembly-rewrite.cpp
    lib/transform/grhsim-simplify/canonical.cpp
    lib/transform/grhsim-simplify/equivalence.cpp
    lib/transform/grhsim-simplify/priority.cpp
    lib/transform/grhsim-simplify/wordmatch.cpp
    lib/transform/grhsim-guide/bool-diff.cpp
    lib/transform/grhsim-guide/model.cpp
    lib/transform/grhsim-guide/passes.cpp
    lib/transform/grhsim-guide/size.cpp
    lib/transform/grhsim-partition/checkpoint.cpp
    lib/transform/grhsim-partition/cones.cpp
    lib/transform/grhsim-partition/demand.cpp
    lib/transform/grhsim-partition/state-cut.cpp
    lib/transform/grhsim-partition/static-predef.cpp
    lib/transform/grhsim-partition/static-activity.cpp
    lib/transform/grhsim-partition/events.cpp
    lib/transform/grhsim-partition/verify-events.cpp
    lib/transform/grhsim-partition/verify-events-order.cpp
    lib/transform/grhsim-partition/event-census.cpp
    lib/transform/grhsim-partition/event-census-diagnostics.cpp
    lib/transform/grhsim-partition/effect-census.cpp
    lib/transform/grhsim-partition/effect-census-aggregation.cpp
    lib/transform/grhsim-partition/effect-census-dag.cpp
    lib/transform/grhsim-partition/event-packing-cost.cpp
    lib/transform/grhsim-partition/event-semantic-nodes.cpp
    lib/transform/grhsim-partition/decode.cpp
    lib/transform/grhsim-partition/duplicate.cpp
    lib/transform/grhsim-partition/order.cpp
    lib/transform/grhsim-partition/local.cpp
    lib/transform/grhsim-partition/mtask.cpp
    lib/transform/grhsim-partition/partition.cpp
    lib/transform/grhsim-partition/passes.cpp
    lib/transform/grhsim-partition/structure.cpp
    lib/transform/grhsim-partition/shape.cpp
    lib/transform/grhsim-partition/skeleton.cpp
    lib/transform/grhsim-partition/sticky-enable.cpp
    lib/transform/grhsim-partition/verify.cpp
    lib/transform/grhsim-partition/verify-plan.cpp
    lib/transform/grhsim-emit/passes.cpp
    lib/transform/grhsim-emit/shape.cpp
    lib/transform/grhsim-emit/reconstruct.cpp
    lib/transform/grhsim-emit/shared-rows.cpp
    lib/transform/grhsim-emit/skeleton.cpp
    lib/transform/grhsim-emit/state-transfer.cpp
    lib/emit/grhsim-emit/writer.cpp
    lib/transform/event_exemption.cpp
    lib/transform/expr_opt.cpp
    lib/transform/used_bits.cpp
    lib/transform/split_nodes.cpp
    lib/transform/grhsim/split-event-output.cpp
    lib/transform/grhsim/event-partition.cpp
    lib/transform/grhsim/split-compute-nba.cpp
    lib/transform/grhsim/activity-partition.cpp
    lib/transform/demo_stats.cpp
    lib/transform/const_fold.cpp
    lib/transform/redundant_elim.cpp
    lib/transform/dead_code_elim.cpp
    lib/transform/simplify.cpp
    lib/transform/memory_init_check.cpp
    lib/transform/memory_read_retime.cpp
    lib/transform/multidriven_guard.cpp
    lib/transform/blackbox_guard.cpp
    lib/transform/comb_loop_elim.cpp
    lib/transform/alias_analysis.cpp
    lib/transform/common_expr.cpp
    lib/transform/constant_analysis.cpp
    lib/transform/constant_state.cpp
    lib/transform/pattern_detect.cpp
    lib/transform/hier_flatten.cpp
    lib/transform/instance_inline.cpp
    lib/transform/xmr_resolve.cpp
    lib/transform/latch_transparent_read.cpp
    lib/transform/slice_index_const.cpp
    lib/transform/remove_singleton_state_axis.cpp
    lib/transform/split_static_array.cpp
    lib/transform/node_evolution.cpp
    lib/transform/mux_tree_fold.cpp
    lib/transform/register_write_normalize.cpp
    lib/transform/strip_debug.cpp
    lib/transform/repcut.cpp
    lib/transform/semantic_exchange.cpp
    lib/transform/verify.cpp
)

add_library(wolvrix-lib SHARED $<TARGET_OBJECTS:wolvrix-grh-core-objects> ${WOLVRIX_LIB_SOURCES})

# Use the same scalar four-state primitives during folding and in the standalone model.
set(GRHSIM_PACKED_HEADER "${CMAKE_CURRENT_SOURCE_DIR}/include/dialect/grhsim/packed_logic.hpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${GRHSIM_PACKED_HEADER}")
file(READ "${GRHSIM_PACKED_HEADER}" GRHSIM_PACKED_SOURCE)
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/packed_logic_text.hpp" CONTENT
    "inline constexpr char packedLogicText[] = R\"grhsim(@GRHSIM_PACKED_SOURCE@)grhsim\";\n" @ONLY)
target_include_directories(wolvrix-lib PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

target_include_directories(wolvrix-lib
    PUBLIC
        include
)

target_link_libraries(wolvrix-lib
    PUBLIC
        slang::slang
)

# Only change defaults on our private, bundled allocator. A shared or imported
# mimalloc can already be in use by other threads in an embedding application.
set(WOLVRIX_HAVE_MIMALLOC_STATS OFF)
if (SLANG_USE_MIMALLOC AND TARGET mimalloc-static)
    get_target_property(WOLVRIX_SLANG_LINK_LIBRARIES slang::slang LINK_LIBRARIES)
    get_target_property(WOLVRIX_MIMALLOC_IMPORTED mimalloc-static IMPORTED)
    if ("mimalloc-static" IN_LIST WOLVRIX_SLANG_LINK_LIBRARIES AND NOT WOLVRIX_MIMALLOC_IMPORTED)
        if (NOT WOLVRIX_MIMALLOC_GENERIC_COLLECT MATCHES "^[1-9][0-9]*$" OR
            WOLVRIX_MIMALLOC_GENERIC_COLLECT GREATER 1000000)
            message(FATAL_ERROR "WOLVRIX_MIMALLOC_GENERIC_COLLECT must be in [1, 1000000]")
        endif()
        target_compile_definitions(wolvrix-grh-core-objects PRIVATE
            WOLVRIX_BUNDLED_MIMALLOC_DEFAULTS
            WOLVRIX_MIMALLOC_GENERIC_COLLECT=${WOLVRIX_MIMALLOC_GENERIC_COLLECT})
        if (WOLVRIX_MIMALLOC_STATS)
            target_compile_definitions(mimalloc-static PRIVATE MI_STAT=1)
            target_compile_definitions(wolvrix-grh-core-objects PRIVATE WOLVRIX_MIMALLOC_STATS)
            set(WOLVRIX_HAVE_MIMALLOC_STATS ON)
        endif()
    endif()
endif()
if (WOLVRIX_MIMALLOC_STATS AND NOT WOLVRIX_HAVE_MIMALLOC_STATS)
    message(FATAL_ERROR "WOLVRIX_MIMALLOC_STATS requires the bundled static mimalloc allocator")
endif()

if (WOLVRIX_HAVE_LIBFST)
    target_link_libraries(wolvrix-lib
        PRIVATE
            wolvrix-libfst
    )
endif()

target_compile_definitions(wolvrix-lib
    PUBLIC
        WOLVRIX_HAVE_LIBFST=${WOLVRIX_HAVE_LIBFST}
    PRIVATE
        WOLVRIX_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)
set_source_files_properties(lib/transform/grhsim/activity-partition.cpp
    PROPERTIES COMPILE_DEFINITIONS "WOLVRIX_GIT_SHA=\"${WOLVRIX_GIT_SHA}\"")
set_target_properties(wolvrix-lib PROPERTIES
    BUILD_RPATH "$ORIGIN"
    INSTALL_RPATH "$ORIGIN"
)

add_library(wolvrix::lib ALIAS wolvrix-lib)

if (DEFINED WOLVRIX_BUILD_PYTHON AND WOLVRIX_BUILD_PYTHON)
    message(WARNING
        "WOLVRIX_BUILD_PYTHON is ignored. "
        "Install wolvrix into Python with `python -m pip install -e wolvrix --no-build-isolation`, "
        "which builds the bindings via scikit-build-core."
    )
endif()

set(WOLVRIX_BUILD_PYTHON_PACKAGE OFF)
if (DEFINED SKBUILD_PLATLIB_DIR OR DEFINED SKBUILD_PURELIB_DIR)
    set(WOLVRIX_BUILD_PYTHON_PACKAGE ON)
endif()

if (WOLVRIX_BUILD_PYTHON_PACKAGE)
    find_package(Python REQUIRED COMPONENTS Interpreter Development.Module)

    set(WOLVRIX_PYTHON_SOURCE_DIR "${CMAKE_SOURCE_DIR}/app/pybind")
    set(WOLVRIX_PYTHON_BUILD_DIR "${CMAKE_BINARY_DIR}/python")
    set(WOLVRIX_PYTHON_PURELIB_DIR ".")
    set(WOLVRIX_PYTHON_PLATLIB_DIR ".")
    if (DEFINED SKBUILD_PURELIB_DIR)
        set(WOLVRIX_PYTHON_PURELIB_DIR "${SKBUILD_PURELIB_DIR}")
    endif()
    if (DEFINED SKBUILD_PLATLIB_DIR)
        set(WOLVRIX_PYTHON_PLATLIB_DIR "${SKBUILD_PLATLIB_DIR}")
    endif()

    add_custom_target(wolvrix-python-sources
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${WOLVRIX_PYTHON_SOURCE_DIR}"
            "${WOLVRIX_PYTHON_BUILD_DIR}"
    )

    file(GLOB_RECURSE WOLVRIX_PYBIND_SOURCES CONFIGURE_DEPENDS
        app/pybind/*.cpp
    )

    Python_add_library(wolvrix_python MODULE ${WOLVRIX_PYBIND_SOURCES})
    target_include_directories(wolvrix_python
        PRIVATE
            "${CMAKE_SOURCE_DIR}/app/pybind"
    )
    target_link_libraries(wolvrix_python
        PRIVATE
            wolvrix-lib
            Python::Module
    )
    set_target_properties(wolvrix_python PROPERTIES
        OUTPUT_NAME "_wolvrix"
        LIBRARY_OUTPUT_DIRECTORY "${WOLVRIX_PYTHON_BUILD_DIR}/wolvrix"
        RUNTIME_OUTPUT_DIRECTORY "${WOLVRIX_PYTHON_BUILD_DIR}/wolvrix"
        BUILD_RPATH "$ORIGIN"
        INSTALL_RPATH "$ORIGIN"
    )
    add_dependencies(wolvrix_python wolvrix-python-sources)

    install(DIRECTORY "${WOLVRIX_PYTHON_SOURCE_DIR}/wolvrix"
        DESTINATION "${WOLVRIX_PYTHON_PURELIB_DIR}"
    )
    install(TARGETS wolvrix_python
        LIBRARY DESTINATION "${WOLVRIX_PYTHON_PLATLIB_DIR}/wolvrix"
        RUNTIME DESTINATION "${WOLVRIX_PYTHON_PLATLIB_DIR}/wolvrix"
    )
    install(TARGETS wolvrix-lib
        LIBRARY DESTINATION "${WOLVRIX_PYTHON_PLATLIB_DIR}/wolvrix"
        RUNTIME DESTINATION "${WOLVRIX_PYTHON_PLATLIB_DIR}/wolvrix"
    )
endif()

# Bind calls within each ELF image locally, retaining exported API symbols.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    include(CheckCXXCompilerFlag)
    include(CheckLinkerFlag)
    check_cxx_compiler_flag("-fno-semantic-interposition" WOLVRIX_LOCAL_CALLS)
    check_linker_flag(CXX "LINKER:-Bsymbolic-functions" WOLVRIX_BIND_FUNCTIONS)
    foreach(target wolvrix-grh-core-objects wolvrix-lib wolvrix_python)
        if(TARGET ${target})
            if(WOLVRIX_LOCAL_CALLS)
                target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fno-semantic-interposition>)
            endif()
            if(WOLVRIX_BIND_FUNCTIONS AND NOT "${target}" STREQUAL "wolvrix-grh-core-objects")
                target_link_options(${target} PRIVATE "LINKER:-Bsymbolic-functions")
            endif()
        endif()
    endforeach()
endif()

enable_testing()

# Experimental testbench interpreter. Kept off the RTL model link path.
add_library(wolvrix-svvm SHARED EXCLUDE_FROM_ALL lib/svvm/edge_vm.cpp)
target_include_directories(wolvrix-svvm PUBLIC include)
target_link_libraries(wolvrix-svvm PRIVATE slang::slang)
add_library(svvm-runtime STATIC EXCLUDE_FROM_ALL
    lib/svvm/main.cpp
    lib/svvm/scheduler.cpp
    lib/svvm/debug.cpp
    lib/svvm/statement.cpp
    lib/svvm/value.cpp
    lib/svvm/call.cpp
    lib/svvm/builtin.cpp
    lib/svvm/dpi.cpp
    lib/svvm/dpi_call.cpp
    lib/svvm/model.cpp
    lib/svvm/partition.cpp
    lib/svvm/random.cpp
    lib/svvm/coverage.cpp)
target_include_directories(svvm-runtime PUBLIC include)
target_link_libraries(svvm-runtime PUBLIC slang::slang ${CMAKE_DL_LIBS})
target_precompile_headers(svvm-runtime PRIVATE lib/svvm/runtime.hpp)
add_executable(svvm EXCLUDE_FROM_ALL lib/svvm/launcher.cpp)
target_link_libraries(svvm PRIVATE svvm-runtime)

# -----------------------------------------------------------------------------
# Tests
# -----------------------------------------------------------------------------
# Common test paths
set(WOLF_SV_TEST_INPUT_DIR "${CMAKE_SOURCE_DIR}/tests/data")
set(WOLF_SV_INGEST_TEST_DATA_DIR "${CMAKE_SOURCE_DIR}/tests/ingest/data")
set(WOLF_SV_TEST_ARTIFACT_DIR "${CMAKE_BINARY_DIR}/artifacts")

set(EMIT_ARTIFACT_DIR "${WOLF_SV_TEST_ARTIFACT_DIR}/emit")

# Ensure artifact directories exist
file(MAKE_DIRECTORY "${WOLF_SV_TEST_ARTIFACT_DIR}")
file(MAKE_DIRECTORY "${EMIT_ARTIFACT_DIR}")

# Helper: register an executable as a ctest by its target file (no hardcoded paths)
function(register_test_exe target_name)
    add_test(NAME "${target_name}" COMMAND $<TARGET_FILE:${target_name}>)
endfunction()

add_executable(svvm-edge-vm tests/svvm/test_edge_vm.cpp)
target_link_libraries(svvm-edge-vm PRIVATE wolvrix-svvm)
register_test_exe(svvm-edge-vm)

# Explicit diagnostic target; allocation budgets are observations, not CTests.
add_executable(grh-allocation-bench EXCLUDE_FROM_ALL tests/grh/bench_grh_allocations.cpp)
target_link_libraries(grh-allocation-bench PRIVATE wolvrix-lib)

# The same public-API mutation oracle runs in two independent processes. The
# archived target must never inherit current GRH headers or link current GRH.
add_executable(grh-storage-oracle EXCLUDE_FROM_ALL tests/grh/grh_storage_oracle.cpp)
target_link_libraries(grh-storage-oracle PRIVATE wolvrix-lib ${CMAKE_DL_LIBS})
set(WOLVRIX_GRH_ORACLE_LEGACY_SOURCE "" CACHE PATH "Archived GRH source for the F17 oracle")
set(WOLVRIX_GRH_ORACLE_LEGACY_NATIVE "" CACHE PATH "Archived native libraries for the F17 oracle")
if (WOLVRIX_GRH_ORACLE_LEGACY_SOURCE AND WOLVRIX_GRH_ORACLE_LEGACY_NATIVE)
    if (NOT EXISTS "${WOLVRIX_GRH_ORACLE_LEGACY_SOURCE}/include/core/grh.hpp" OR
        NOT EXISTS "${WOLVRIX_GRH_ORACLE_LEGACY_NATIVE}/libwolvrix-lib.so")
        message(FATAL_ERROR "The GRH oracle requires archived headers and libwolvrix-lib.so")
    endif()
    add_library(grh-oracle-legacy-library SHARED IMPORTED)
    set_target_properties(grh-oracle-legacy-library PROPERTIES
        IMPORTED_LOCATION "${WOLVRIX_GRH_ORACLE_LEGACY_NATIVE}/libwolvrix-lib.so")
    add_executable(grh-storage-oracle-legacy EXCLUDE_FROM_ALL tests/grh/grh_storage_oracle.cpp)
    target_include_directories(grh-storage-oracle-legacy PRIVATE
        "${WOLVRIX_GRH_ORACLE_LEGACY_SOURCE}/include")
    # StoreDiagnostics exposes slang types. Copy only header usage requirements,
    # including vendored Boost's single-header macro, without linking a second
    # slang/allocator implementation into the archived executable.
    foreach(header_target slang::slang fmt::fmt Boost::headers)
        target_include_directories(grh-storage-oracle-legacy SYSTEM PRIVATE
            "$<TARGET_PROPERTY:${header_target},INTERFACE_INCLUDE_DIRECTORIES>")
        target_compile_definitions(grh-storage-oracle-legacy PRIVATE
            "$<TARGET_PROPERTY:${header_target},INTERFACE_COMPILE_DEFINITIONS>")
    endforeach()
    target_link_libraries(grh-storage-oracle-legacy PRIVATE grh-oracle-legacy-library ${CMAKE_DL_LIBS})
    set_target_properties(grh-storage-oracle-legacy PROPERTIES
        BUILD_RPATH "${WOLVRIX_GRH_ORACLE_LEGACY_NATIVE}")
endif()

# grh tests
add_executable(grh-tests
    tests/grh/test_grh.cpp
)

target_link_libraries(grh-tests
    PRIVATE
        wolvrix-lib
)

target_compile_definitions(grh-tests
    PRIVATE
        GRH_STAGE1_JSON_PATH="${CMAKE_BINARY_DIR}/artifacts/grh_stage1_demo.json"
)

register_test_exe(grh-tests)

# grh roundtrip tests
add_executable(grh-roundtrip-tests
    tests/grh/test_grh_roundtrip.cpp
)

target_link_libraries(grh-roundtrip-tests
    PRIVATE
        wolvrix-lib
)

register_test_exe(grh-roundtrip-tests)

# grh clone tests
add_executable(grh-clone-tests
    tests/grh/test_grh_clone.cpp
)

target_link_libraries(grh-clone-tests
    PRIVATE
        wolvrix-lib
)

register_test_exe(grh-clone-tests)

add_executable(grh-semantic-tree tests/grh/test_semantic_tree.cpp)
target_link_libraries(grh-semantic-tree PRIVATE wolvrix-lib)
target_compile_definitions(grh-semantic-tree PRIVATE
    WOLVRIX_SEMANTIC_ARTIFACT_DIR="${WOLF_SV_TEST_ARTIFACT_DIR}/semantic-nodes")
register_test_exe(grh-semantic-tree)

add_executable(grh-semantic-node-details tests/grh/test_semantic_node_details.cpp)
target_link_libraries(grh-semantic-node-details PRIVATE wolvrix-lib)
target_compile_definitions(grh-semantic-node-details PRIVATE
    WOLVRIX_NODE_DETAILS_ARTIFACT_DIR="${WOLF_SV_TEST_ARTIFACT_DIR}/semantic-node-details")
register_test_exe(grh-semantic-node-details)

add_executable(grh-sim-foundation-tests tests/grh/test_grh_sim_foundation.cpp)
target_link_libraries(grh-sim-foundation-tests PRIVATE wolvrix-lib)
register_test_exe(grh-sim-foundation-tests)

add_executable(op-definition-tests tests/grh/test_op_definition.cpp)
target_link_libraries(op-definition-tests PRIVATE wolvrix::grh-core)
register_test_exe(op-definition-tests)

add_executable(grhsim-dialect-tests tests/transform/test_grhsim_dialect.cpp)
target_link_libraries(grhsim-dialect-tests PRIVATE wolvrix-lib)
register_test_exe(grhsim-dialect-tests)

add_executable(grhsim-reconstruction-test tests/transform/test_grhsim_reconstruction.cpp)
target_link_libraries(grhsim-reconstruction-test PRIVATE wolvrix-lib)
target_compile_definitions(grhsim-reconstruction-test PRIVATE
    WOLVRIX_RECONSTRUCTION_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/artifacts/grhsim-reconstruction")
register_test_exe(grhsim-reconstruction-test)

add_executable(grh-to-grhsim-tests tests/transform/test_grh_to_grhsim.cpp)
target_link_libraries(grh-to-grhsim-tests PRIVATE wolvrix-lib)
register_test_exe(grh-to-grhsim-tests)

add_executable(grhsim-simplify-import-test tests/transform/test_grhsim_simplify_import.cpp)
target_link_libraries(grhsim-simplify-import-test PRIVATE wolvrix-lib)
register_test_exe(grhsim-simplify-import-test)

add_executable(grhsim-simplify-normalize-test tests/transform/test_grhsim_simplify_normalize.cpp)
target_link_libraries(grhsim-simplify-normalize-test PRIVATE wolvrix-lib)
register_test_exe(grhsim-simplify-normalize-test)

add_executable(grhsim-reconstruct tests/transform/test_grhsim_reconstruct.cpp)
target_link_libraries(grhsim-reconstruct PRIVATE wolvrix-lib)
target_compile_definitions(grhsim-reconstruct PRIVATE RECONSTRUCT_DIR="${CMAKE_BINARY_DIR}/artifacts/grhsim-reconstruct")
register_test_exe(grhsim-reconstruct)

if(CMAKE_CXX_COMPILER_ID MATCHES "^(Apple)?Clang$")
    set(GRHSIM_CLANGXX "${CMAKE_CXX_COMPILER}")
else()
    set(GRHSIM_CLANGXX "clang++")
endif()

foreach(suite IN ITEMS v050 p3 p5 p13)
    set(progsynth_target "grhsim-progsynth-${suite}-test")
    set(progsynth_dir "${CMAKE_BINARY_DIR}/artifacts/${progsynth_target}")
    file(MAKE_DIRECTORY "${progsynth_dir}")
    add_executable(${progsynth_target} tests/transform/test_grhsim_progsynth_${suite}.cpp)
    target_link_libraries(${progsynth_target} PRIVATE wolvrix-lib)
    target_compile_definitions(${progsynth_target} PRIVATE WOLVRIX_CXX="${GRHSIM_CLANGXX}")
    register_test_exe(${progsynth_target})
    set_tests_properties(${progsynth_target} PROPERTIES WORKING_DIRECTORY "${progsynth_dir}")
endforeach()
target_compile_options(grhsim-progsynth-p13-test PRIVATE -UNDEBUG)

add_executable(grhsim-simplify-pass-tests tests/transform/test_grhsim_simplify_passes.cpp)
target_link_libraries(grhsim-simplify-pass-tests PRIVATE wolvrix-lib)
register_test_exe(grhsim-simplify-pass-tests)

add_executable(grhsim-simplify-canonical-test tests/transform/test_grhsim_simplify_canonical.cpp)
target_link_libraries(grhsim-simplify-canonical-test PRIVATE wolvrix-lib)
register_test_exe(grhsim-simplify-canonical-test)

add_executable(grhsim-simplify-assembly-test tests/transform/test_grhsim_simplify_assembly.cpp)
target_link_libraries(grhsim-simplify-assembly-test PRIVATE wolvrix-lib)
register_test_exe(grhsim-simplify-assembly-test)

add_executable(grhsim-simplify-differential-test tests/transform/test_grhsim_simplify_differential.cpp)
target_link_libraries(grhsim-simplify-differential-test PRIVATE wolvrix-lib)
register_test_exe(grhsim-simplify-differential-test)

add_executable(grhsim-simplify-wordmatch-test tests/transform/test_grhsim_simplify_wordmatch.cpp)
target_link_libraries(grhsim-simplify-wordmatch-test PRIVATE wolvrix-lib)
register_test_exe(grhsim-simplify-wordmatch-test)

add_executable(grhsim-guide-model-test tests/transform/test_grhsim_guide_model.cpp)
target_link_libraries(grhsim-guide-model-test PRIVATE wolvrix-lib)
register_test_exe(grhsim-guide-model-test)

add_executable(grhsim-event-compute-fixture tests/transform/generate_grhsim_event_compute.cpp)
target_link_libraries(grhsim-event-compute-fixture PRIVATE wolvrix-lib)
set(GRHSIM_EVENT_COMPUTE_HEADER "${WOLF_SV_TEST_ARTIFACT_DIR}/grhsim_event_compute_generated.hpp")
add_custom_command(OUTPUT "${GRHSIM_EVENT_COMPUTE_HEADER}"
    COMMAND grhsim-event-compute-fixture "${GRHSIM_EVENT_COMPUTE_HEADER}"
    DEPENDS grhsim-event-compute-fixture
    VERBATIM)

add_executable(grhsim-event-continuation-fixture tests/transform/generate_grhsim_event_continuation.cpp)
target_link_libraries(grhsim-event-continuation-fixture PRIVATE wolvrix-lib)
set(GRHSIM_EVENT_CONTINUATION_HEADER "${WOLF_SV_TEST_ARTIFACT_DIR}/grhsim_event_continuation_generated.hpp")
add_custom_command(OUTPUT "${GRHSIM_EVENT_CONTINUATION_HEADER}"
    COMMAND grhsim-event-continuation-fixture "${GRHSIM_EVENT_CONTINUATION_HEADER}"
    DEPENDS grhsim-event-continuation-fixture
    VERBATIM)

add_executable(grhsim-partition-pass-tests
    tests/transform/test_grhsim_partition_passes.cpp
    tests/transform/test_grhsim_event_compute.cpp
    tests/transform/test_grhsim_event_continuation.cpp
    "${GRHSIM_EVENT_COMPUTE_HEADER}"
    "${GRHSIM_EVENT_CONTINUATION_HEADER}")
target_link_libraries(grhsim-partition-pass-tests PRIVATE wolvrix-lib)
target_include_directories(grhsim-partition-pass-tests PRIVATE "${WOLF_SV_TEST_ARTIFACT_DIR}")
target_compile_definitions(grhsim-partition-pass-tests PRIVATE
    WOLVRIX_GRHSIM_PARTITION_PASS_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/artifacts/grhsim-partition-passes")
register_test_exe(grhsim-partition-pass-tests)
add_test(NAME grhsim-partition-pass-provenance-tests COMMAND $<TARGET_FILE:grhsim-partition-pass-tests> -gen-track-provenance=1)
set_tests_properties(grhsim-partition-pass-tests grhsim-partition-pass-provenance-tests
    PROPERTIES RESOURCE_LOCK grhsim_partition_pass_artifacts)

add_executable(grhsim-state-dump-fixture tests/transform/generate_grhsim_state_dump.cpp)
target_link_libraries(grhsim-state-dump-fixture PRIVATE wolvrix-lib)
set(GRHSIM_DUMP_DIR "${WOLF_SV_TEST_ARTIFACT_DIR}/grhsim-state-dump")
set(GRHSIM_DUMP_FILES
    "${GRHSIM_DUMP_DIR}/grhsim_dump.hpp"
    "${GRHSIM_DUMP_DIR}/grhsim_dump_internal.hpp"
    "${GRHSIM_DUMP_DIR}/grhsim_dump_runtime.hpp"
    "${GRHSIM_DUMP_DIR}/grhsim_dump_tables.hpp"
    "${GRHSIM_DUMP_DIR}/grhsim_dump_tu0.cpp"
    "${GRHSIM_DUMP_DIR}/grhsim_dump_api.cpp"
    "${GRHSIM_DUMP_DIR}/grhsim_dump_runtime.cpp")
add_custom_command(OUTPUT ${GRHSIM_DUMP_FILES}
    COMMAND grhsim-state-dump-fixture "${GRHSIM_DUMP_DIR}"
    DEPENDS grhsim-state-dump-fixture
    VERBATIM)
add_executable(grhsim-state-dump-test tests/transform/test_grhsim_state_dump.cpp ${GRHSIM_DUMP_FILES})
target_include_directories(grhsim-state-dump-test PRIVATE "${GRHSIM_DUMP_DIR}")
target_compile_definitions(grhsim-state-dump-test PRIVATE
    WOLVRIX_GRHSIM_DUMP_FILE="${GRHSIM_DUMP_DIR}/state.txt")
register_test_exe(grhsim-state-dump-test)

# The end-to-end fixture is generated through the public SV pipeline before
# testing. Keep a normal library-only build independent of the Python driver.
set(GRHSIM_SNAPSHOT_FIXTURE_DIR "" CACHE PATH "Directory containing the generated SnapshotTop archive")
if(GRHSIM_SNAPSHOT_FIXTURE_DIR AND TARGET wolvrix-libfst)
    add_executable(grhsim-model-snapshot-test tests/transform/test_grhsim_model_snapshot.cpp)
    target_include_directories(grhsim-model-snapshot-test PRIVATE "${GRHSIM_SNAPSHOT_FIXTURE_DIR}")
    target_link_libraries(grhsim-model-snapshot-test PRIVATE
        "${GRHSIM_SNAPSHOT_FIXTURE_DIR}/libgrhsim_SnapshotTop.a" wolvrix-libfst)
    add_test(NAME grhsim-model-snapshot-test COMMAND $<TARGET_FILE:grhsim-model-snapshot-test>
        "${CMAKE_BINARY_DIR}/artifacts/SnapshotTop.fst")
endif()

add_executable(grhsim-partition-order-test tests/transform/test_grhsim_partition_order.cpp)
target_link_libraries(grhsim-partition-order-test PRIVATE wolvrix-lib)
register_test_exe(grhsim-partition-order-test)

add_executable(grhsim-partition-verify-test tests/transform/test_grhsim_partition_verify.cpp)
target_link_libraries(grhsim-partition-verify-test PRIVATE wolvrix-lib)
register_test_exe(grhsim-partition-verify-test)

add_executable(grhsim-partition-verify-events-test tests/transform/test_grhsim_partition_verify_events.cpp)
target_link_libraries(grhsim-partition-verify-events-test PRIVATE wolvrix-lib)
register_test_exe(grhsim-partition-verify-events-test)

add_executable(grhsim-mtask-schedule-test tests/transform/test_grhsim_mtask_schedule.cpp)
target_link_libraries(grhsim-mtask-schedule-test PRIVATE wolvrix-lib)
target_compile_definitions(grhsim-mtask-schedule-test PRIVATE
    WOLVRIX_GRHSIM_MTASK_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/artifacts/grhsim-mtask")
register_test_exe(grhsim-mtask-schedule-test)

add_executable(grhsim-static-predef-test tests/transform/test_grhsim_static_predef.cpp)
target_link_libraries(grhsim-static-predef-test PRIVATE wolvrix-lib)
register_test_exe(grhsim-static-predef-test)

add_executable(grhsim-native-km1-test tests/transform/test_grhsim_native_km1.cpp)
target_link_libraries(grhsim-native-km1-test PRIVATE wolvrix-lib)
target_include_directories(grhsim-native-km1-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/lib/transform/grhsim-partition)
register_test_exe(grhsim-native-km1-test)

add_executable(grhsim-bitplane-exec tests/emit/test_grhsim_bitplane_exec.cpp)
target_link_libraries(grhsim-bitplane-exec PRIVATE wolvrix-lib)
target_compile_definitions(grhsim-bitplane-exec PRIVATE WOLVRIX_BITPLANE_ARTIFACTS="${CMAKE_BINARY_DIR}/artifacts")
register_test_exe(grhsim-bitplane-exec)

add_executable(grhsim-guard-exec tests/emit/test_grhsim_guard_exec.cpp)
target_link_libraries(grhsim-guard-exec PRIVATE wolvrix-lib)
target_compile_definitions(grhsim-guard-exec PRIVATE
    WOLVRIX_GUARD_DATA="${CMAKE_CURRENT_SOURCE_DIR}/tests/emit/data/guard"
    WOLVRIX_GUARD_ARTIFACTS="${CMAKE_BINARY_DIR}/artifacts")
register_test_exe(grhsim-guard-exec)

if(TARGET wolvrix-libfst)
    add_executable(grhsim-clock-exec tests/emit/test_grhsim_clock_exec.cpp)
    target_link_libraries(grhsim-clock-exec PRIVATE wolvrix-lib)
    target_compile_definitions(grhsim-clock-exec PRIVATE
        WOLVRIX_CLOCK_DATA="${CMAKE_CURRENT_SOURCE_DIR}/tests/emit/data/clock"
        WOLVRIX_CLOCK_ARTIFACTS="${CMAKE_BINARY_DIR}/artifacts"
        WOLVRIX_CLOCK_FST_INCLUDE="${CMAKE_CURRENT_SOURCE_DIR}/external/libfst/src"
        WOLVRIX_CLOCK_FST_LIBRARY="$<TARGET_FILE:wolvrix-libfst>")
    register_test_exe(grhsim-clock-exec)
    add_executable(grhsim-multithread-exec tests/emit/test_grhsim_multithread_exec.cpp)
    target_link_libraries(grhsim-multithread-exec PRIVATE wolvrix-lib)
    target_compile_definitions(grhsim-multithread-exec PRIVATE
        WOLVRIX_MT_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/emit/data/mt"
        WOLVRIX_MT_FST_INCLUDE="${CMAKE_CURRENT_SOURCE_DIR}/external/libfst/src"
        WOLVRIX_MT_FST_LIBRARY="$<TARGET_FILE:wolvrix-libfst>"
        WOLVRIX_MT_ARTIFACTS="${CMAKE_BINARY_DIR}/artifacts")
    register_test_exe(grhsim-multithread-exec)
    add_test(NAME grhsim-filter-exec COMMAND grhsim-multithread-exec --filters)
    add_executable(grhsim-accumulate-exec tests/emit/test_grhsim_accumulate_exec.cpp)
    target_link_libraries(grhsim-accumulate-exec PRIVATE wolvrix-lib)
    target_compile_definitions(grhsim-accumulate-exec PRIVATE
        WOLVRIX_MT_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/emit/data/mt"
        WOLVRIX_MT_FST_INCLUDE="${CMAKE_CURRENT_SOURCE_DIR}/external/libfst/src"
        WOLVRIX_MT_FST_LIBRARY="$<TARGET_FILE:wolvrix-libfst>"
        WOLVRIX_MT_ARTIFACTS="${CMAKE_BINARY_DIR}/artifacts")
    register_test_exe(grhsim-accumulate-exec)
    add_executable(grhsim-state-cut-exec tests/emit/test_grhsim_state_cut_exec.cpp)
    target_link_libraries(grhsim-state-cut-exec PRIVATE wolvrix-lib)
    target_compile_definitions(grhsim-state-cut-exec PRIVATE
        WOLVRIX_MT_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/emit/data/mt"
        WOLVRIX_MT_FST_INCLUDE="${CMAKE_CURRENT_SOURCE_DIR}/external/libfst/src"
        WOLVRIX_MT_FST_LIBRARY="$<TARGET_FILE:wolvrix-libfst>"
        WOLVRIX_MT_ARTIFACTS="${CMAKE_BINARY_DIR}/artifacts")
    register_test_exe(grhsim-state-cut-exec)
    add_executable(grhsim-hier-repcut-exec tests/emit/test_grhsim_hier_repcut_exec.cpp)
    target_link_libraries(grhsim-hier-repcut-exec PRIVATE wolvrix-lib)
    target_compile_definitions(grhsim-hier-repcut-exec PRIVATE
        WOLVRIX_CXX="${GRHSIM_CLANGXX}"
        WOLVRIX_MT_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/emit/data/mt"
        WOLVRIX_MT_FST_INCLUDE="${CMAKE_CURRENT_SOURCE_DIR}/external/libfst/src"
        WOLVRIX_MT_FST_LIBRARY="$<TARGET_FILE:wolvrix-libfst>"
        WOLVRIX_MT_ARTIFACTS="${CMAKE_BINARY_DIR}/artifacts")
    register_test_exe(grhsim-hier-repcut-exec)
endif()

add_executable(grhsim-partition-interpreter-test tests/transform/test_grhsim_partition_interpreter.cpp)
target_link_libraries(grhsim-partition-interpreter-test PRIVATE wolvrix-lib)
register_test_exe(grhsim-partition-interpreter-test)
add_executable(grhsim-emit-reference tests/transform/test_grhsim_emit_reference.cpp)
target_link_libraries(grhsim-emit-reference PRIVATE wolvrix-lib)

add_executable(grhsim-transform-tests tests/transform/test_grhsim_transforms.cpp)
target_link_libraries(grhsim-transform-tests PRIVATE wolvrix-lib)
target_compile_definitions(grhsim-transform-tests PRIVATE
    WOLVRIX_GRHSIM_TRANSFORM_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/artifacts/grhsim-transforms")
register_test_exe(grhsim-transform-tests)

add_executable(grhsim-virtual-partition-tests tests/transform/test_grhsim_virtual_partitions.cpp)
target_link_libraries(grhsim-virtual-partition-tests PRIVATE wolvrix-lib)
target_compile_definitions(grhsim-virtual-partition-tests PRIVATE
    WOLVRIX_GRHSIM_PARTITION_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/artifacts/grhsim-partitions/virtual")
register_test_exe(grhsim-virtual-partition-tests)

add_executable(grhsim-firrtl-nodes tests/transform/test_grhsim_firrtl_nodes.cpp)
target_link_libraries(grhsim-firrtl-nodes PRIVATE wolvrix-lib)
target_compile_definitions(grhsim-firrtl-nodes PRIVATE
    WOLVRIX_GRHSIM_PARTITION_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/artifacts/grhsim-partitions/firrtl")
register_test_exe(grhsim-firrtl-nodes)


add_executable(grhsim-nba-schedule-tests tests/transform/test_grhsim_nba_schedule.cpp)
target_link_libraries(grhsim-nba-schedule-tests PRIVATE wolvrix-lib)
target_compile_definitions(grhsim-nba-schedule-tests PRIVATE
    WOLVRIX_GRHSIM_PARTITION_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/artifacts/grhsim-partitions/nba")
register_test_exe(grhsim-nba-schedule-tests)

# GRH array construction
add_executable(array-create-tests tests/grh/test_array_create.cpp)
target_link_libraries(array-create-tests PRIVATE wolvrix-lib)
target_compile_definitions(array-create-tests PRIVATE
    WOLVRIX_ARRAY_CREATE_ARTIFACT_DIR="${WOLF_SV_TEST_ARTIFACT_DIR}/array_create")
register_test_exe(array-create-tests)

add_executable(array-update-tests tests/grh/test_array_update.cpp)
target_link_libraries(array-update-tests PRIVATE wolvrix-lib)
register_test_exe(array-update-tests)

add_executable(transform-f32-foundation tests/transform/test_f32_foundation.cpp)
target_link_libraries(transform-f32-foundation PRIVATE wolvrix-lib)
register_test_exe(transform-f32-foundation)

add_executable(transform-f32-used-bits tests/transform/test_f32_used_bits.cpp)
target_link_libraries(transform-f32-used-bits PRIVATE wolvrix-lib)
register_test_exe(transform-f32-used-bits)

add_executable(transform-f32-used-bits-array-state tests/transform/test_f32_used_bits_array_state.cpp)
target_link_libraries(transform-f32-used-bits-array-state PRIVATE wolvrix-lib)
target_compile_definitions(transform-f32-used-bits-array-state PRIVATE
    WOLVRIX_F32_ARRAY_STATE_INPUT_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/transform/data")
register_test_exe(transform-f32-used-bits-array-state)

add_executable(transform-f32-observable-boundaries tests/transform/test_f32_observable_boundaries.cpp)
target_link_libraries(transform-f32-observable-boundaries PRIVATE wolvrix-lib)
register_test_exe(transform-f32-observable-boundaries)

add_executable(transform-f32-split-nodes tests/transform/test_f32_split_nodes.cpp)
target_link_libraries(transform-f32-split-nodes PRIVATE wolvrix-lib)
target_compile_definitions(transform-f32-split-nodes PRIVATE
    WOLVRIX_F32_SPLIT_OUTPUT="${WOLF_SV_TEST_ARTIFACT_DIR}/f32-split-nodes"
    WOLVRIX_F32_SPLIT_RETRY_INPUT="${CMAKE_CURRENT_SOURCE_DIR}/tests/transform/data/f32-split-retry.fir")
register_test_exe(transform-f32-split-nodes)

add_executable(transform-remove-singleton-state-axis tests/transform/test_remove_singleton_state_axis.cpp)
target_link_libraries(transform-remove-singleton-state-axis PRIVATE wolvrix-lib)
target_compile_definitions(transform-remove-singleton-state-axis PRIVATE
    WOLVRIX_SINGLETON_STATE_INPUT="${CMAKE_CURRENT_SOURCE_DIR}/tests/transform/data/remove-singleton-state-axis.fir"
    WOLVRIX_FIRRTL_TEST_ARTIFACT_DIR="${WOLF_SV_TEST_ARTIFACT_DIR}/remove-singleton-state-axis")
register_test_exe(transform-remove-singleton-state-axis)

add_executable(transform-f32-split-unknown-literals tests/transform/test_f32_split_unknown_literals.cpp)
target_link_libraries(transform-f32-split-unknown-literals PRIVATE wolvrix-lib)
register_test_exe(transform-f32-split-unknown-literals)

add_executable(transform-f32-pipeline tests/transform/test_f32_pipeline.cpp)
target_link_libraries(transform-f32-pipeline PRIVATE wolvrix-lib)
target_compile_definitions(transform-f32-pipeline PRIVATE
    WOLVRIX_F32_PIPELINE_INPUT="${CMAKE_CURRENT_SOURCE_DIR}/tests/transform/data/f32-pipeline.fir"
    WOLVRIX_F32_PIPELINE_OUTPUT="${WOLF_SV_TEST_ARTIFACT_DIR}/f32-pipeline")
register_test_exe(transform-f32-pipeline)

add_executable(transform-f33-constant-analysis tests/transform/test_f33_constant_analysis.cpp)
target_link_libraries(transform-f33-constant-analysis PRIVATE wolvrix-lib)
register_test_exe(transform-f33-constant-analysis)

add_executable(transform-f33-constant-state tests/transform/test_f33_constant_state.cpp)
target_link_libraries(transform-f33-constant-state PRIVATE wolvrix-lib)
register_test_exe(transform-f33-constant-state)

add_executable(transform-f33-pipeline tests/transform/test_f33_pipeline.cpp)
target_link_libraries(transform-f33-pipeline PRIVATE wolvrix-lib)
target_compile_definitions(transform-f33-pipeline PRIVATE
    WOLVRIX_F33_PIPELINE_INPUT="${CMAKE_CURRENT_SOURCE_DIR}/tests/transform/data/f33-state-memory.fir"
    WOLVRIX_F33_PIPELINE_OUTPUT="${WOLF_SV_TEST_ARTIFACT_DIR}/f33-pipeline-trace")
register_test_exe(transform-f33-pipeline)

foreach(pass IN ITEMS alias-analysis pattern-detect common-expr)
    string(REPLACE "-" "_" source "${pass}")
    add_executable(transform-f34-${pass} tests/transform/f34_${source}.cpp)
    target_link_libraries(transform-f34-${pass} PRIVATE wolvrix-lib)
    target_compile_definitions(transform-f34-${pass} PRIVATE
        WOLVRIX_F34_TEST_ARTIFACT_DIR="${WOLF_SV_TEST_ARTIFACT_DIR}/f34-${pass}")
    register_test_exe(transform-f34-${pass})
endforeach()

target_compile_definitions(transform-f34-alias-analysis PRIVATE
    WOLVRIX_F35_DECODER_ALIAS_INPUT="${CMAKE_CURRENT_SOURCE_DIR}/tests/transform/data/f35-decoder-array-alias.fir")
target_compile_definitions(transform-f34-common-expr PRIVATE
    WOLVRIX_F34_ARRAY_READ_INPUT="${CMAKE_CURRENT_SOURCE_DIR}/tests/transform/data/f34-common-expr-array-read.fir"
    WOLVRIX_F35_ARRAY_BOUNDARY_INPUT="${CMAKE_CURRENT_SOURCE_DIR}/tests/transform/data/f35-common-expr-array-boundary.fir")

# core: toposort
add_executable(core-toposort
    tests/core/test_toposort.cpp
)

target_link_libraries(core-toposort
    PRIVATE
        wolvrix-lib
)

register_test_exe(core-toposort)

# emit base
add_executable(emit-base
    tests/emit/test_emit_base.cpp
)

target_link_libraries(emit-base
    PRIVATE
        wolvrix-lib
)

target_compile_definitions(emit-base
    PRIVATE
        WOLF_SV_EMIT_ARTIFACT_DIR="${EMIT_ARTIFACT_DIR}"
)

register_test_exe(emit-base)

add_executable(store-json
    tests/store/test_store_json.cpp
)

target_link_libraries(store-json
    PRIVATE
        wolvrix-lib
)

target_compile_definitions(store-json
    PRIVATE
        WOLF_SV_EMIT_ARTIFACT_DIR="${EMIT_ARTIFACT_DIR}"
)

register_test_exe(store-json)

add_executable(store-semantic-tree-json tests/store/test_semantic_tree_json.cpp)
target_link_libraries(store-semantic-tree-json PRIVATE wolvrix-lib)
target_compile_definitions(store-semantic-tree-json PRIVATE WOLF_SV_EMIT_ARTIFACT_DIR="${EMIT_ARTIFACT_DIR}")
register_test_exe(store-semantic-tree-json)

add_executable(load-json-file tests/store/test_load_json_file.cpp)
target_link_libraries(load-json-file PRIVATE wolvrix-lib)
target_compile_definitions(load-json-file PRIVATE WOLF_SV_EMIT_ARTIFACT_DIR="${EMIT_ARTIFACT_DIR}")
register_test_exe(load-json-file)

add_executable(store-json-ir
    tests/store/test_store_json_ir.cpp
)

target_link_libraries(store-json-ir
    PRIVATE
        wolvrix-lib
)

target_compile_definitions(store-json-ir
    PRIVATE
        WOLF_SV_EMIT_ARTIFACT_DIR="${EMIT_ARTIFACT_DIR}"
)

register_test_exe(store-json-ir)

add_executable(grhsim-readable-store tests/emit/test_grhsim_readable_store.cpp)
target_link_libraries(grhsim-readable-store PRIVATE wolvrix-lib)
target_compile_definitions(grhsim-readable-store PRIVATE WOLF_SV_EMIT_ARTIFACT_DIR="${EMIT_ARTIFACT_DIR}")
register_test_exe(grhsim-readable-store)

add_executable(store-load-origin-attrs
    tests/store/test_store_load_origin_attrs.cpp
)

target_link_libraries(store-load-origin-attrs
    PRIVATE
        wolvrix-lib
)

register_test_exe(store-load-origin-attrs)

add_executable(emit-sv-readmem
    tests/emit/test_emit_sv_readmem.cpp
)

target_link_libraries(emit-sv-readmem
    PRIVATE
        wolvrix-lib
)

target_compile_definitions(emit-sv-readmem
    PRIVATE
        WOLF_SV_EMIT_ARTIFACT_DIR="${EMIT_ARTIFACT_DIR}"
)

register_test_exe(emit-sv-readmem)

add_executable(emit-sv-storage-ports
    tests/emit/test_emit_sv_storage_ports.cpp
)

target_link_libraries(emit-sv-storage-ports
    PRIVATE
        wolvrix-lib
)

target_compile_definitions(emit-sv-storage-ports
    PRIVATE
        WOLF_SV_EMIT_ARTIFACT_DIR="${EMIT_ARTIFACT_DIR}"
)

register_test_exe(emit-sv-storage-ports)

add_executable(emit-sv-top-reachable
    tests/emit/test_emit_sv_top_reachable.cpp
)

target_link_libraries(emit-sv-top-reachable
    PRIVATE
        wolvrix-lib
)

target_compile_definitions(emit-sv-top-reachable
    PRIVATE
        WOLF_SV_EMIT_ARTIFACT_DIR="${EMIT_ARTIFACT_DIR}"
)

register_test_exe(emit-sv-top-reachable)

add_executable(emit-verilator-repcut-package
    tests/emit/test_emit_verilator_repcut_package.cpp
)

target_link_libraries(emit-verilator-repcut-package
    PRIVATE
        wolvrix-lib
)

target_compile_definitions(emit-verilator-repcut-package
    PRIVATE
        WOLF_SV_EMIT_ARTIFACT_DIR="${EMIT_ARTIFACT_DIR}"
)

register_test_exe(emit-verilator-repcut-package)

# transform tests
add_executable(transform-pass-manager
    tests/transform/test_transform_pass_manager.cpp
)

target_link_libraries(transform-pass-manager
    PRIVATE
        wolvrix-lib
)

register_test_exe(transform-pass-manager)

add_executable(transform-slice-index-const
    tests/transform/test_slice_index_const_pass.cpp
)

target_link_libraries(transform-slice-index-const
    PRIVATE
        wolvrix-lib
)

register_test_exe(transform-slice-index-const)

add_executable(transform-verify
    tests/transform/test_verify_pass.cpp
)

target_link_libraries(transform-verify
    PRIVATE
        wolvrix-lib
)

register_test_exe(transform-verify)

add_executable(transform-const-fold
    tests/transform/test_const_fold_pass.cpp
)

target_link_libraries(transform-const-fold
    PRIVATE
        wolvrix-lib
)

register_test_exe(transform-const-fold)

add_executable(transform-dead-code-elim
    tests/transform/test_dead_code_elim_pass.cpp
)

target_link_libraries(transform-dead-code-elim
    PRIVATE
        wolvrix-lib
)

register_test_exe(transform-dead-code-elim)

add_executable(transform-dce-array-update tests/transform/test_dce_array_update.cpp)
target_link_libraries(transform-dce-array-update PRIVATE wolvrix-lib)
target_compile_definitions(transform-dce-array-update PRIVATE
    WOLVRIX_DCE_ARRAY_UPDATE_ARTIFACT_DIR="${WOLF_SV_TEST_ARTIFACT_DIR}/dce-array-update")
register_test_exe(transform-dce-array-update)

foreach(f31_case IN ITEMS alias-retirement write-coverage singleton-index singleton-state-index helper-ownership)
    string(REPLACE "-" "_" f31_source "${f31_case}")
    add_executable(transform-f31-dce-${f31_case}
        tests/transform/test_f31_dce_${f31_source}.cpp)
    target_link_libraries(transform-f31-dce-${f31_case} PRIVATE wolvrix-lib)
    register_test_exe(transform-f31-dce-${f31_case})
endforeach()

add_executable(transform-split-static-array
    tests/transform/test_split_static_array_pass.cpp
)

target_link_libraries(transform-split-static-array
    PRIVATE
        wolvrix-lib
)

register_test_exe(transform-split-static-array)

add_executable(transform-split-array-update tests/transform/test_split_array_update.cpp)
target_link_libraries(transform-split-array-update PRIVATE wolvrix-lib)
target_compile_definitions(transform-split-array-update PRIVATE
    WOLVRIX_ARRAY_UPDATE_ARTIFACT_DIR="${WOLF_SV_TEST_ARTIFACT_DIR}/array-update")
register_test_exe(transform-split-array-update)

add_executable(transform-mux-tree-fold
    tests/transform/test_mux_tree_fold.cpp
)

target_link_libraries(transform-mux-tree-fold
    PRIVATE
        wolvrix-lib
)

register_test_exe(transform-mux-tree-fold)

add_executable(transform-redundant-elim
    tests/transform/test_redundant_elim_pass.cpp
)

target_link_libraries(transform-redundant-elim
    PRIVATE
        wolvrix-lib
)

register_test_exe(transform-redundant-elim)

add_executable(transform-simplify
    tests/transform/test_simplify_pass.cpp
)

target_link_libraries(transform-simplify
    PRIVATE
        wolvrix-lib
)

register_test_exe(transform-simplify)

add_executable(transform-hier-flatten
    tests/transform/test_hier_flatten_pass.cpp
)

target_compile_definitions(transform-hier-flatten PRIVATE
    WOLF_SV_TEST_ARTIFACT_DIR="${WOLF_SV_TEST_ARTIFACT_DIR}")

target_link_libraries(transform-hier-flatten
    PRIVATE
        wolvrix-lib
)

register_test_exe(transform-hier-flatten)

add_executable(transform-origin-attribution
    tests/transform/test_origin_attribution.cpp
)

target_link_libraries(transform-origin-attribution
    PRIVATE
        wolvrix-lib
)

register_test_exe(transform-origin-attribution)

add_executable(transform-instance-inline
    tests/transform/test_instance_inline_pass.cpp
)

target_link_libraries(transform-instance-inline
    PRIVATE
        wolvrix-lib
)

register_test_exe(transform-instance-inline)

add_executable(transform-comb-loop-elim
    tests/transform/test_comb_loop_elim_pass.cpp
)

target_link_libraries(transform-comb-loop-elim
    PRIVATE
        wolvrix-lib
)
target_compile_definitions(transform-comb-loop-elim PRIVATE
    WOLF_SV_TEST_ARTIFACT_DIR="${WOLF_SV_TEST_ARTIFACT_DIR}")

register_test_exe(transform-comb-loop-elim)

add_executable(transform-activity-schedule
    tests/transform/test_activity_schedule_pass.cpp
)

target_link_libraries(transform-activity-schedule
    PRIVATE
        wolvrix-lib
)

target_compile_definitions(transform-activity-schedule
    PRIVATE
        WOLF_SV_TEST_ARTIFACT_DIR="${WOLF_SV_TEST_ARTIFACT_DIR}"
)

register_test_exe(transform-activity-schedule)

add_executable(transform-xmr-resolve-inout
    tests/transform/test_xmr_resolve_inout.cpp
)

target_compile_definitions(transform-xmr-resolve-inout PRIVATE
    WOLF_SV_TEST_ARTIFACT_DIR="${WOLF_SV_TEST_ARTIFACT_DIR}")

target_link_libraries(transform-xmr-resolve-inout
    PRIVATE
        wolvrix-lib
)

register_test_exe(transform-xmr-resolve-inout)

add_executable(transform-xmr-resolve-storage
    tests/transform/test_xmr_resolve_storage.cpp
)

target_link_libraries(transform-xmr-resolve-storage
    PRIVATE
        wolvrix-lib
)

register_test_exe(transform-xmr-resolve-storage)

add_executable(transform-xmr-resolve-generate
    tests/transform/test_xmr_resolve_generate.cpp
)

target_link_libraries(transform-xmr-resolve-generate
    PRIVATE
        wolvrix-lib
)

register_test_exe(transform-xmr-resolve-generate)

# transform: latch-transparent-read
add_executable(transform-latch-transparent-read
    tests/transform/test_latch_transparent_read.cpp
)

target_link_libraries(transform-latch-transparent-read
    PRIVATE
        wolvrix-lib
)

register_test_exe(transform-latch-transparent-read)

# transform: memory-read-retime
add_executable(transform-memory-read-retime
    tests/transform/test_memory_read_retime.cpp
)

target_link_libraries(transform-memory-read-retime
    PRIVATE
        wolvrix-lib
)

register_test_exe(transform-memory-read-retime)

# transform: strip-debug
add_executable(transform-strip-debug
    tests/transform/test_strip_debug_pass.cpp
)

target_link_libraries(transform-strip-debug
    PRIVATE
        wolvrix-lib
)

register_test_exe(transform-strip-debug)

# transform: repcut
add_executable(transform-repcut
    tests/transform/test_repcut_pass.cpp
)

target_link_libraries(transform-repcut
    PRIVATE
        wolvrix-lib
)

target_compile_definitions(transform-repcut
    PRIVATE
        WOLF_SV_TEST_ARTIFACT_DIR="${WOLF_SV_TEST_ARTIFACT_DIR}"
)

register_test_exe(transform-repcut)

add_executable(transform-repcut-partition-set
    tests/transform/test_repcut_partition_set.cpp
)

target_link_libraries(transform-repcut-partition-set
    PRIVATE
        wolvrix-lib
)

register_test_exe(transform-repcut-partition-set)

add_executable(transform-repcut-boundary-bundle
    tests/transform/test_repcut_boundary_bundle.cpp
)

target_link_libraries(transform-repcut-boundary-bundle
    PRIVATE
        wolvrix-lib
)

register_test_exe(transform-repcut-boundary-bundle)

add_executable(transform-repcut-partition-count
    tests/transform/test_repcut_partition_count.cpp
)

target_link_libraries(transform-repcut-partition-count
    PRIVATE
        wolvrix-lib
)

target_compile_definitions(transform-repcut-partition-count
    PRIVATE
        WOLF_SV_TEST_ARTIFACT_DIR="${WOLF_SV_TEST_ARTIFACT_DIR}"
)

register_test_exe(transform-repcut-partition-count)

# ingest: FIRRTL syntax, combinational lowering, and semantic-tree boundaries
foreach(test_name firrtl-wiring firrtl-node-attributes firrtl-parser firrtl-comb firrtl-aggregate firrtl-array-update firrtl-widths firrtl-state firrtl-memory firrtl-effects firrtl-semantic-tree ingest-mixed ingest-indexes)
    string(REPLACE "-" "_" test_file ${test_name})
    add_executable(${test_name} tests/ingest/test_${test_file}.cpp)
    target_link_libraries(${test_name} PRIVATE wolvrix-lib)
    target_compile_definitions(${test_name} PRIVATE
        WOLVRIX_FIRRTL_TEST_DATA_DIR="${WOLF_SV_INGEST_TEST_DATA_DIR}/firrtl"
        WOLVRIX_FIRRTL_TEST_ARTIFACT_DIR="${CMAKE_BINARY_DIR}/artifacts"
    )
    register_test_exe(${test_name})
endforeach()

add_test(NAME firrtl-semantic-abi COMMAND $<TARGET_FILE:ingest-mixed> --f28-abi)
add_test(NAME firrtl-prefix-no-compaction COMMAND $<TARGET_FILE:ingest-mixed> --f30-prefix)

add_executable(inspect-firrtl app/inspect_firrtl.cpp)
target_link_libraries(inspect-firrtl PRIVATE wolvrix-lib)
add_executable(inspect-firrtl-nodes app/inspect_firrtl_nodes.cpp)
target_link_libraries(inspect-firrtl-nodes PRIVATE wolvrix-lib)

add_executable(grhsim-sample-replay app/grhsim_sample_replay.cpp)
target_link_libraries(grhsim-sample-replay PRIVATE wolvrix-lib)

add_executable(grhsim-guide-size app/grhsim_guide_size.cpp)
target_link_libraries(grhsim-guide-size PRIVATE wolvrix-lib)

# The frozen multi-gigabyte input is optional, outside the default CTest suite.
add_executable(firrtl-target tests/ingest/test_firrtl_target.cpp)
target_link_libraries(firrtl-target PRIVATE wolvrix-lib)
get_target_property(FIRRTL_TARGET_DEFINITIONS firrtl-memory COMPILE_DEFINITIONS)
target_compile_definitions(firrtl-target PRIVATE ${FIRRTL_TARGET_DEFINITIONS})

# ingest: public driver
add_executable(ingest-driver
    tests/ingest/test_ingest_driver.cpp
)
target_link_libraries(ingest-driver PRIVATE wolvrix-lib)
target_compile_definitions(ingest-driver PRIVATE
    WOLVRIX_INGEST_TEST_DATA_DIR="${WOLF_SV_INGEST_TEST_DATA_DIR}"
)
register_test_exe(ingest-driver)

# ingest: symbol collector
add_executable(ingest-symbol-collector
    tests/ingest/test_ingest_symbol_collector.cpp
)

target_link_libraries(ingest-symbol-collector
    PRIVATE
        wolvrix-lib
)

target_compile_definitions(ingest-symbol-collector
    PRIVATE
        WOLF_SV_INGEST_HDLBITS_DUT_DIR="${WOLF_SV_TEST_INPUT_DIR}/hdlbits/dut"
)

register_test_exe(ingest-symbol-collector)

# ingest: type resolver
add_executable(ingest-type-resolver
    tests/ingest/test_ingest_type_resolver.cpp
)

target_link_libraries(ingest-type-resolver
    PRIVATE
        wolvrix-lib
)

target_compile_definitions(ingest-type-resolver
    PRIVATE
        WOLF_SV_INGEST_HDLBITS_DUT_DIR="${WOLF_SV_TEST_INPUT_DIR}/hdlbits/dut"
)

register_test_exe(ingest-type-resolver)

# ingest: stmt lowerer
add_executable(ingest-stmt-lowerer
    tests/ingest/test_ingest_stmt_lowerer.cpp
)
target_link_libraries(ingest-stmt-lowerer
    PRIVATE
        wolvrix-lib
)
target_compile_definitions(ingest-stmt-lowerer
    PRIVATE
        WOLF_SV_INGEST_STMT_DATA_PATH="${WOLF_SV_INGEST_TEST_DATA_DIR}/stmt_lowerer.sv"
)
register_test_exe(ingest-stmt-lowerer)

# ingest: expression width boundaries
add_executable(ingest-expression-width
    tests/ingest/test_ingest_expression_width.cpp
)
target_link_libraries(ingest-expression-width
    PRIVATE
        wolvrix-lib
)
target_compile_definitions(ingest-expression-width
    PRIVATE
        WOLVRIX_INGEST_EXPRESSION_WIDTH_DATA_PATH="${WOLF_SV_INGEST_TEST_DATA_DIR}/expression_width.sv"
)
register_test_exe(ingest-expression-width)

# ingest: stmt lowerer error paths
add_executable(ingest-stmt-lowerer-errors
    tests/ingest/test_ingest_stmt_lowerer_errors.cpp
)
target_link_libraries(ingest-stmt-lowerer-errors
    PRIVATE
        wolvrix-lib
)
target_compile_definitions(ingest-stmt-lowerer-errors
    PRIVATE
        WOLF_SV_INGEST_STMT_ERROR_DATA_PATH="${WOLF_SV_INGEST_TEST_DATA_DIR}/stmt_lowerer_errors.sv"
)
register_test_exe(ingest-stmt-lowerer-errors)

# ingest: write-back
add_executable(ingest-write-back
    tests/ingest/test_ingest_write_back.cpp
)
target_link_libraries(ingest-write-back
    PRIVATE
        wolvrix-lib
)
target_compile_definitions(ingest-write-back
    PRIVATE
        WOLF_SV_INGEST_WRITE_BACK_DATA_PATH="${WOLF_SV_INGEST_TEST_DATA_DIR}/write_back.sv"
)
register_test_exe(ingest-write-back)

# ingest: write-back slice
add_executable(ingest-write-back-slice
    tests/ingest/test_ingest_write_back_slice.cpp
)
target_link_libraries(ingest-write-back-slice
    PRIVATE
        wolvrix-lib
)
target_compile_definitions(ingest-write-back-slice
    PRIVATE
        WOLF_SV_INGEST_WRITE_BACK_SLICE_DATA_PATH="${WOLF_SV_INGEST_TEST_DATA_DIR}/write_back_slice.sv"
)
register_test_exe(ingest-write-back-slice)

# ingest: memory port lowerer
add_executable(ingest-memory-port-lowerer
    tests/ingest/test_ingest_memory_port_lowerer.cpp
)
target_link_libraries(ingest-memory-port-lowerer
    PRIVATE
        wolvrix-lib
)
target_compile_definitions(ingest-memory-port-lowerer
    PRIVATE
        WOLF_SV_INGEST_MEMORY_PORT_DATA_PATH="${WOLF_SV_INGEST_TEST_DATA_DIR}/memory_ports.sv"
)
register_test_exe(ingest-memory-port-lowerer)

# ingest: graph assembly basic
add_executable(ingest-graph-assembly-basic
    tests/ingest/test_ingest_graph_assembly_basic.cpp
)
target_link_libraries(ingest-graph-assembly-basic
    PRIVATE
        wolvrix-lib
)
target_compile_definitions(ingest-graph-assembly-basic
    PRIVATE
        WOLF_SV_INGEST_GRAPH_ASSEMBLY_DATA_PATH="${WOLF_SV_INGEST_TEST_DATA_DIR}/graph_assembly_basic.sv"
)
register_test_exe(ingest-graph-assembly-basic)

# ingest: graph assembly register multi-write
add_executable(ingest-graph-assembly-register-multi
    tests/ingest/test_ingest_graph_assembly_register_multi.cpp
)
target_link_libraries(ingest-graph-assembly-register-multi
    PRIVATE
        wolvrix-lib
)
target_compile_definitions(ingest-graph-assembly-register-multi
    PRIVATE
        WOLF_SV_INGEST_GRAPH_ASSEMBLY_REGISTER_MULTI_DATA_PATH="${WOLF_SV_INGEST_TEST_DATA_DIR}/graph_assembly_register_multi.sv"
)
register_test_exe(ingest-graph-assembly-register-multi)

# ingest: graph assembly register declaration initializer
add_executable(ingest-graph-assembly-register-init
    tests/ingest/test_ingest_graph_assembly_register_init.cpp
)
target_link_libraries(ingest-graph-assembly-register-init
    PRIVATE
        wolvrix-lib
)
target_compile_definitions(ingest-graph-assembly-register-init
    PRIVATE
        WOLF_SV_INGEST_GRAPH_ASSEMBLY_REGISTER_INIT_DATA_PATH="${WOLF_SV_INGEST_TEST_DATA_DIR}/graph_assembly_register_init.sv"
)
register_test_exe(ingest-graph-assembly-register-init)

# ingest: generate block scope declarations
add_executable(ingest-generate-scope
    tests/ingest/test_ingest_generate_scope.cpp
)
target_link_libraries(ingest-generate-scope
    PRIVATE
        wolvrix-lib
)
target_compile_definitions(ingest-generate-scope
    PRIVATE
        WOLF_SV_INGEST_GENERATE_SCOPE_DATA_PATH="${WOLF_SV_INGEST_TEST_DATA_DIR}/generate_scope.sv"
)
register_test_exe(ingest-generate-scope)

# ingest: graph assembly memory
add_executable(ingest-graph-assembly-memory
    tests/ingest/test_ingest_graph_assembly_memory.cpp
)
target_link_libraries(ingest-graph-assembly-memory
    PRIVATE
        wolvrix-lib
)
target_compile_definitions(ingest-graph-assembly-memory
    PRIVATE
        WOLF_SV_INGEST_GRAPH_ASSEMBLY_MEMORY_DATA_PATH="${WOLF_SV_INGEST_TEST_DATA_DIR}/graph_assembly_memory.sv"
)
register_test_exe(ingest-graph-assembly-memory)

# ingest: graph assembly slice
add_executable(ingest-graph-assembly-slice
    tests/ingest/test_ingest_graph_assembly_slice.cpp
)
target_link_libraries(ingest-graph-assembly-slice
    PRIVATE
        wolvrix-lib
)
target_compile_definitions(ingest-graph-assembly-slice
    PRIVATE
        WOLF_SV_INGEST_GRAPH_ASSEMBLY_SLICE_DATA_PATH="${WOLF_SV_INGEST_TEST_DATA_DIR}/graph_assembly_slice.sv"
)
register_test_exe(ingest-graph-assembly-slice)

# ingest: graph assembly aggregate port slice
add_executable(ingest-graph-assembly-aggregate-port-slice
    tests/ingest/test_ingest_graph_assembly_aggregate_port_slice.cpp
)
target_link_libraries(ingest-graph-assembly-aggregate-port-slice
    PRIVATE
        wolvrix-lib
)
target_compile_definitions(ingest-graph-assembly-aggregate-port-slice
    PRIVATE
        WOLF_SV_INGEST_GRAPH_ASSEMBLY_AGGREGATE_PORT_SLICE_DATA_PATH="${WOLF_SV_INGEST_TEST_DATA_DIR}/graph_assembly_aggregate_port_slice.sv"
)
register_test_exe(ingest-graph-assembly-aggregate-port-slice)

# ingest: struct array field-wise expression lowering (stage-07.1)
add_executable(ingest-struct-array-fieldwise
    tests/ingest/test_ingest_struct_array_fieldwise.cpp
)
target_link_libraries(ingest-struct-array-fieldwise
    PRIVATE
        wolvrix-lib
)
target_compile_definitions(ingest-struct-array-fieldwise
    PRIVATE
        WOLF_SV_INGEST_STRUCT_ARRAY_FIELDWISE_DATA_PATH="${WOLF_SV_INGEST_TEST_DATA_DIR}/ingest_struct_array_fieldwise.sv"
)
register_test_exe(ingest-struct-array-fieldwise)

# ingest: input-port array element read must slice the port value (stage-07.1)
add_executable(ingest-port-array-elem-read
    tests/ingest/test_ingest_port_array_elem_read.cpp
)
target_link_libraries(ingest-port-array-elem-read
    PRIVATE
        wolvrix-lib
)
target_compile_definitions(ingest-port-array-elem-read
    PRIVATE
        WOLF_SV_INGEST_PORT_ARRAY_ELEM_READ_DATA_PATH="${WOLF_SV_INGEST_TEST_DATA_DIR}/ingest_port_array_elem_read.sv"
)
register_test_exe(ingest-port-array-elem-read)

# ingest: struct-array field reads in packed instance input connections
add_executable(ingest-instance-struct-array-field-read
    tests/ingest/test_ingest_instance_struct_array_field_read.cpp
)
target_link_libraries(ingest-instance-struct-array-field-read
    PRIVATE
        wolvrix-lib
)
target_compile_definitions(ingest-instance-struct-array-field-read
    PRIVATE
        WOLF_SV_INGEST_INSTANCE_STRUCT_ARRAY_FIELD_READ_DATA_PATH="${WOLF_SV_INGEST_TEST_DATA_DIR}/ingest_instance_struct_array_field_read.sv"
)
register_test_exe(ingest-instance-struct-array-field-read)

# ingest: graph assembly dpi/display
add_executable(ingest-graph-assembly-dpi-display
    tests/ingest/test_ingest_graph_assembly_dpi_display.cpp
)
target_link_libraries(ingest-graph-assembly-dpi-display
    PRIVATE
        wolvrix-lib
)
target_compile_definitions(ingest-graph-assembly-dpi-display
    PRIVATE
        WOLF_SV_INGEST_GRAPH_ASSEMBLY_DPI_DISPLAY_DATA_PATH="${WOLF_SV_INGEST_TEST_DATA_DIR}/graph_assembly_dpi_display.sv"
)
register_test_exe(ingest-graph-assembly-dpi-display)

# ingest: graph assembly instance
add_executable(ingest-graph-assembly-instance
    tests/ingest/test_ingest_graph_assembly_instance.cpp
)
target_link_libraries(ingest-graph-assembly-instance
    PRIVATE
        wolvrix-lib
)
target_compile_definitions(ingest-graph-assembly-instance
    PRIVATE
        WOLF_SV_INGEST_GRAPH_ASSEMBLY_INSTANCE_DATA_PATH="${WOLF_SV_INGEST_TEST_DATA_DIR}/graph_assembly_instance.sv"
)
register_test_exe(ingest-graph-assembly-instance)

# ingest: graph assembly instance dedup
add_executable(ingest-graph-assembly-instance-dedup
    tests/ingest/test_ingest_graph_assembly_instance_dedup.cpp
)
target_link_libraries(ingest-graph-assembly-instance-dedup
    PRIVATE
        wolvrix-lib
)
target_compile_definitions(ingest-graph-assembly-instance-dedup
    PRIVATE
        WOLF_SV_INGEST_GRAPH_ASSEMBLY_INSTANCE_DEDUP_DATA_PATH="${WOLF_SV_INGEST_TEST_DATA_DIR}/graph_assembly_instance_dedup.sv"
)
register_test_exe(ingest-graph-assembly-instance-dedup)

# Installation rules
install(TARGETS wolvrix-lib LIBRARY DESTINATION lib ARCHIVE DESTINATION lib)
