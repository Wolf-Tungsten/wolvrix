#ifndef WOLVRIX_FIRRTL_GRHSIM_FIXTURE_HPP
#define WOLVRIX_FIRRTL_GRHSIM_FIXTURE_HPP

#include "emit/grhsim_cpp.hpp"
#include "firrtl_test_fixture.hpp"
#include "transform/activity_schedule.hpp"

#include <algorithm>
#include <cstdlib>
#include <utility>

namespace firrtl_test {

inline void simulate(const ::wolvrix::lib::core::Design& source, const std::filesystem::path& output,
                     std::string_view driver, std::string_view top = "top",
                     const std::filesystem::path& driverInclude = {},
                     tx::ActivityScheduleOptions scheduleOptions = {})
{
    namespace core = wolvrix::lib::core;
    auto design = source.clone();
    core::SessionStore session;
    const auto* graph = design.findGraph(top);
    require(graph != nullptr, "missing simulation top");
    if (std::ranges::any_of(graph->operations(), [&](auto op) {
            return graph->opKind(op) == ::wolvrix::lib::dialect::grh::op::instance;
        })) {
        pass(design, session, "hier-flatten");
    }

    core::PassManager manager;
    manager.options().session = &session;
    manager.addPass(std::make_unique<tx::GrhVerifyPass>());
    scheduleOptions.path = top;
    manager.addPass(std::make_unique<tx::ActivitySchedulePass>(std::move(scheduleOptions)));
    manager.addPass(std::make_unique<tx::GrhVerifyPass>());
    core::PassDiagnostics passDiagnostics;
    if (!manager.run(design, passDiagnostics).success) {
        std::string text;
        for (const auto& diagnostic : passDiagnostics.messages()) text += diagnostic.message + '\n';
        throw std::runtime_error("FIRRTL simulation schedule: " + output.string() + "\n" + text);
    }

    core::EmitOptions options;
    options.session = &session;
    options.topOverrides = {std::string(top)};
    options.outputDir = output.string();
    options.attributes = {{"perf", "off"}, {"waveform", "off"}};
    core::EmitDiagnostics diagnostics;
    ::wolvrix::lib::emit::EmitGrhSimCpp emitter(&diagnostics);
    if (!emitter.emit(design, options).success) {
        std::string text;
        for (const auto& diagnostic : diagnostics.messages()) text += diagnostic.message + '\n';
        throw std::runtime_error("FIRRTL simulation emission: " + output.string() + "\n" + text);
    }

    std::ofstream cpp(output / "check.cpp");
    cpp << "#include \"grhsim_" << top << ".hpp\"\n" << driver;
    std::ofstream makefile(output / "Harness.mk");
    makefile << R"make(
ifeq ($(origin CXX),default)
CXX := clang++
endif
CXXFLAGS ?= -std=c++20 -O1
include Makefile

.PHONY: check
check: firrtl_check
	./firrtl_check

firrtl_check: check.cpp $(LIB)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -UNDEBUG $(LDFLAGS) -o $@ check.cpp $(LIB) $(LDLIBS)
)make";
    if (!driverInclude.empty()) {
        std::ifstream header(driverInclude);
        std::ofstream copied(output / driverInclude.filename());
        require(bool(header) && bool(copied), "could not copy FIRRTL workload");
        copied << header.rdbuf();
        copied.close();
        require(bool(copied), "could not finish FIRRTL workload");
    }
    cpp.close();
    makefile.close();
    require(bool(cpp) && bool(makefile), "could not write FIRRTL simulation harness");
    std::string quoted = "'";
    for (const char c : output.string()) quoted += c == '\'' ? "'\\''" : std::string(1, c);
    quoted += '\'';
    const auto command = "make --no-print-directory -C " + quoted + " -f Harness.mk check";
    require(std::system(command.c_str()) == 0, "FIRRTL simulation failed: " + output.string());
}

} // namespace firrtl_test

#endif
