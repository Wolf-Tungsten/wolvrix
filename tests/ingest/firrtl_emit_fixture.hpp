#ifndef WOLVRIX_FIRRTL_EMIT_FIXTURE_HPP
#define WOLVRIX_FIRRTL_EMIT_FIXTURE_HPP

#include "firrtl_test_fixture.hpp"
#include "transform/pass_factory.hpp"

namespace firrtl_test {
inline bool runPass(::wolvrix::lib::core::Design& design, ::wolvrix::lib::core::PassManagerOptions options,
                    std::string_view name, std::span<const std::string_view> arguments, bool verifyGrh) {
    ::wolvrix::lib::core::PassManager manager(options);
    std::string error;
    auto implementation = tx::makePass(name, arguments, error);
    require(bool(implementation), error);
    manager.addPass(std::move(implementation));
    if (verifyGrh) manager.addPass(std::make_unique<tx::GrhVerifyPass>());
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    const auto result = manager.run(design, diagnostics);
    if (result.success) return result.changed;
    for (const auto& entry : diagnostics.messages()) error += entry.message + '\n';
    throw std::runtime_error(std::string(name) + ": " + error);
}

inline void pass(::wolvrix::lib::core::Design& design, ::wolvrix::lib::core::SessionStore& session, std::string_view name,
                 std::initializer_list<std::string_view> arguments = {}) {
    runPass(design, {.session = &session}, name, std::span(arguments), true);
}

inline void generate(::wolvrix::lib::core::Design& design, const std::filesystem::path& path, std::string_view driverText,
                     std::size_t capacity = 16) {
    valid(design);
    // These fixtures already provide a flattened top. Follow bin/grhsim from here.
    ::wolvrix::lib::core::SessionStore session;
    const auto stage = [&](std::string_view name, std::initializer_list<std::string_view> args = {}) {
        std::vector<std::string_view> arguments{"-top=top"};
        arguments.insert(arguments.end(), args);
        return runPass(design, {.keepDeclaredSymbols = false, .session = &session}, name, arguments, false);
    };
    stage("grhsim-simplify-two-state");
    stage("grhsim-simplify-import");
    stage("grhsim-simplify-normalize");
    const auto fold = [&] { return stage("grhsim-simplify-fold", {"-require-dead-operation"}); };
    for (int iteration = 0; iteration < 16; ++iteration) {
        bool changed = fold();
        changed |= stage("grhsim-simplify-share");
        changed |= stage("grhsim-simplify-cheapen");
        const bool stateChanged = stage("grhsim-simplify-state");
        if (!changed && !stateChanged) break;
        if (iteration == 15 && stateChanged) fold();
    }
    stage("grhsim-partition-decode");
    stage("grhsim-simplify-verify");
    const auto limit = "-capacity=" + std::to_string(capacity);
    stage("grhsim-partition-cones", {"-in-memory", "-partition-mode=event-two-layer", limit});
    stage("grhsim-partition-coarsen", {"-in-memory"});
    stage("grhsim-partition-merge", {"-in-memory", "-partition-mode=event-two-layer", limit,
                                     "-exact-wake-sources", "-same-activity", "-epsilon=0.01"});
    stage("grhsim-partition-verify-events", {"-in-memory"});
    stage("grhsim-partition-local");
    const std::initializer_list<std::string_view> emitOptions{"-dispatch=gsim-byte", "-elide-perf-counters=0"};
    stage("grhsim-partition-shape", emitOptions);
    stage("grhsim-partition-verify-plan");
    stage("grhsim-partition-skeleton", emitOptions);
    std::filesystem::remove_all(path);
    std::filesystem::create_directories(path);
    stage("grhsim-emit", {"-output=" + (path / "model").string()});
    std::ofstream(path / "driver.cpp") << driverText;
    std::ofstream(path / "run.mk") << "CXX := clang++\nCXXFLAGS := -std=c++20 -O1 -fno-strict-aliasing\n"
        << "model/libgrhsim_top.a: model/Makefile\n\t$(MAKE) -C model CXX='$(CXX)' CXXFLAGS='$(CXXFLAGS)'\n"
        << "driver: driver.cpp model/libgrhsim_top.a\n\t$(CXX) $(CXXFLAGS) $< model/libgrhsim_top.a -o $@\n"
        << ".PHONY: run\nrun: driver\n\t./driver\n";
}
}
#endif
