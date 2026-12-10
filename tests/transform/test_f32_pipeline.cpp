#include "../ingest/firrtl_test_fixture.hpp"
#include "core/op_definition.hpp"
#include "transform/pass_factory.hpp"
#include "transform/semantic_exchange.hpp"
#include "core/transform.hpp"
#include "ingest/firrtl.hpp"

#include <filesystem>
#include <iostream>
#include <stdexcept>

namespace {
using namespace wolvrix::lib;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

void run(::wolvrix::lib::core::Design& design, const std::string& name) {
    std::string error;
    const std::vector<std::string_view> arguments = name == "expr-opt" || name == "used-bits" || name == "split-nodes" ?
        std::vector<std::string_view>{"-semantics=2state"} : std::vector<std::string_view>{};
    auto pass = transform::makePass(name, arguments, error);
    require(bool(pass), error);
    ::wolvrix::lib::core::PassManager manager;
    manager.options().keepDeclaredSymbols = false;
    manager.addPass(std::move(pass));
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    const auto result = manager.run(design, diagnostics);
    if (!result.success)
        for (const auto& message : diagnostics.messages()) std::cerr << message.message << '\n';
    require(result.success, "F32 pipeline failed at " + name);
}

void checkBehavior(const core::Graph& graph, std::string_view stage) {
    require(std::ranges::none_of(graph.operations(), [&](auto op) {
        const auto effect = core::operationEffect(graph, op);
        return effect == core::OpEffect::External || effect == core::OpEffect::WriteState;
    }), "F32 combinational fixture has an observable effect after " + std::string(stage));

    firrtl_test::Oracle evaluator(graph);
    for (uint64_t sample = 0; sample < 256; ++sample) {
        const uint64_t a = sample;
        const uint64_t b = (sample * 71 + 19) & 0xff;
        const uint64_t index = (sample / 2) % 8;
        const std::map<std::string, uint64_t> inputs{{"a", a}, {"b", b}, {"choose", sample % 2}, {"index", index}};
        const uint64_t combined = ~a | b;
        const auto message = "F32 changed observable data after " + std::string(stage) +
                             " at input " + std::to_string(sample);
        require(evaluator.output("low", inputs) == (combined & 7) &&
                evaluator.output("high", inputs) == ((combined >> 6) & 3) &&
                evaluator.output("selected", inputs) == ((index == 1 ? a : b) & 7), message);
    }
}

void pipeline(bool annotations) {
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::Firrtl, WOLVRIX_F32_PIPELINE_INPUT, "f32"});
    request.firrtl.nodeAnnotations = annotations;
    request.firrtl.invalidPolicy = ingest::FirrtlInvalidPolicy::Zero;
    auto result = ingest::readSources(request);
    for (const auto& diagnostic : result.diagnostics)
        if (!result.success()) std::cerr << diagnostic.message << '\n';
    require(result.success(), "F32 native FIRRTL ingest failed");
    auto& design = *result.design;
    for (const std::string name : {"xmr-resolve", "hier-flatten", "comb-loop-elim", "split-static-array", "dead-code-elim"})
        run(design, name);
    auto& graph = *design.findGraph("top");
    checkBehavior(graph, "the FIRRTL prefix");
    const auto directory = std::filesystem::path(WOLVRIX_F32_PIPELINE_OUTPUT) / (annotations ? "nodes" : "plain");
    if (annotations) ::wolvrix::lib::transform::writeSemanticSnapshot(graph, directory / "P0", {}, "P0");
    std::size_t stage = 0;
    for (const std::string name : {"expr-opt", "used-bits", "split-nodes", "dead-code-elim"}) {
        run(design, name);
        checkBehavior(graph, name);
        require(graph.validateSemanticTree().empty() && graph.validateUseLists().empty(),
                "native semantic/use links failed after " + name);
        if (annotations && name == "used-bits") {
            const auto bank = graph.findValue("bank");
            require(bank && graph.valueLogicalType(bank).leafWidth() == 3 &&
                    graph.valueShape(bank).size() == 1 && graph.valueShape(bank)[0] == 4,
                    "UsedBits must narrow bank cells from 8 to 3 bits while retaining shape [4]");
        }
        ++stage;
        if (annotations) ::wolvrix::lib::transform::writeSemanticSnapshot(graph, directory / ("P" + std::to_string(stage)), {},
                                                     "P" + std::to_string(stage));
    }
    // A pass without SemanticTree support must reject before mutation.
    const auto stamp = ::wolvrix::lib::core::DesignStamp::capture(graph);
    std::string error;
    auto later = transform::makePass("simplify", {}, error);
    require(bool(later), error);
    ::wolvrix::lib::core::PassManager manager;
    manager.addPass(std::move(later));
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    const auto outcome = manager.run(design, diagnostics);
    if (annotations) require(!outcome.success && !outcome.changed && stamp.matches(graph),
                             "A pass without SemanticTree support was admitted");
}
} // namespace

int main() {
    try { pipeline(false); pipeline(true); return 0; }
    catch (const std::exception& error) { std::cerr << "[f32-pipeline] " << error.what() << '\n'; return 1; }
}
