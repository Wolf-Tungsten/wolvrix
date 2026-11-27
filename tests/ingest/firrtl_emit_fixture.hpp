#ifndef WOLVRIX_FIRRTL_EMIT_FIXTURE_HPP
#define WOLVRIX_FIRRTL_EMIT_FIXTURE_HPP

#include "transform/pass_factory.hpp"
#include "firrtl_test_fixture.hpp"
#include "dialect/grh/ops.hpp"
#include "emit/grhsim/cpu-st-cpp.hpp"

namespace firrtl_test {
inline void requireCombArrayUpdateConversionRejected(::wolvrix::lib::core::Design& design, std::string_view name) {
    require(count(*design.findGraph("top"), ::wolvrix::lib::dialect::grh::op::combArrayUpdate) > 0,
            std::string(name) + " no longer exercises the F30 operation boundary");
    const auto before = wolvrix::lib::core::StoreJson{}.storeToString(design);
    require(before.has_value(), "F30 conversion preflight snapshot failed");
    ::wolvrix::lib::core::PassManager manager;
    std::string error;
    auto conversion = tx::makePass("grhsim-dialect-translate", {}, error);
    require(bool(conversion), error);
    manager.addPass(std::move(conversion));
    ::wolvrix::lib::core::PassDiagnostics rejected;
    const auto outcome = manager.run(design, rejected);
    require(!outcome.success && !outcome.changed && outcome.stages.empty(),
            "F30 conversion did not fail before executing the unsupported pass");
    require(std::any_of(rejected.messages().begin(), rejected.messages().end(), [](const auto& entry) {
        return entry.passName == "grhsim-dialect-translate" && entry.message.find("grh.combArrayUpdate") != std::string::npos;
    }), "F30 conversion failed without the explicit preflight diagnostic");
    require(wolvrix::lib::core::StoreJson{}.storeToString(design) == before,
            "F30 conversion preflight changed the graph");
}

inline void pass(::wolvrix::lib::core::Design& design, ::wolvrix::lib::core::SessionStore& session, std::string_view name,
                 std::initializer_list<std::string_view> arguments = {}) {
    ::wolvrix::lib::core::PassManagerOptions options; options.session = &session;
    ::wolvrix::lib::core::PassManager manager(options); std::string error;
    auto implementation = tx::makePass(name, std::span(arguments.begin(), arguments.size()), error); require(bool(implementation), error);
    manager.addPass(std::move(implementation)); manager.addPass(std::make_unique<tx::GrhVerifyPass>());
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    if (!manager.run(design, diagnostics).success) {
        std::string text; for (const auto& entry : diagnostics.messages()) text += entry.message + '\n';
        throw std::runtime_error(std::string(name) + ": " + text);
    }
}
inline void generate(::wolvrix::lib::core::Design& design, const std::filesystem::path& path, std::string_view driverText,
                     std::initializer_list<std::string_view> partitionOptions = {}) {
    ::wolvrix::lib::core::SessionStore session;
    for (const auto name : {"grhsim-dialect-translate", "split-event-and-output", "split-nonsink-and-sink", "partition-nonsink", "partition-sink"})
        pass(design, session, name, std::string_view(name) == "partition-nonsink" ? partitionOptions : std::initializer_list<std::string_view>{});
    valid(design);
    std::filesystem::remove_all(path); std::filesystem::create_directories(path);
    namespace emit = wolvrix::lib::emit;
    ::wolvrix::lib::core::EmitDiagnostics diagnostics; emit::GrhSimCpuStCpp emitter(&diagnostics);
    ::wolvrix::lib::core::EmitOptions options; options.outputDir = (path / "model").string(); options.session = &session; options.attributes = {{"waveform", "none"}};
    if (!emitter.emit(design, options).success) {
        std::string text; for (const auto& entry : diagnostics.messages()) text += entry.message + '\n';
        throw std::runtime_error(text);
    }
    std::ofstream(path / "driver.cpp") << driverText;
    std::ofstream(path / "run.mk") << "CXX := clang++\nCXXFLAGS := -std=c++20 -O1 -fno-strict-aliasing -DWOLVRIX_GRHSIM_PERF=1\n"
        << "model/libgrhsim_top.a: model/Makefile\n\t$(MAKE) -C model CXX='$(CXX)' CXXFLAGS='$(CXXFLAGS)'\n"
        << "driver: driver.cpp model/libgrhsim_top.a\n\t$(CXX) $(CXXFLAGS) -I" << WOLVRIX_FIRRTL_FST_DIR << " $< model/libgrhsim_top.a -lz -o $@\n"
        << ".PHONY: run\nrun: driver\n\t./driver\n";
}
}
#endif
