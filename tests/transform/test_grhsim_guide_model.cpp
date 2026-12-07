#include "dialect/grh/ops.hpp"
#include "transform/grhsim-guide/model.hpp"
#include "transform/pass_factory.hpp"

#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {

namespace core = wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace transform = wolvrix::lib::transform;
namespace guide = transform::guide;

void require(bool condition, std::string_view message)
{
    if (!condition)
        throw std::runtime_error(std::string(message));
}

void testEmptyModel()
{
    const guide::Model model;
    constexpr core::GraphId graph{1, 1};
    constexpr core::ValueId value{1, 1, graph};
    constexpr core::OperationId operation{1, 1, graph};
    constexpr core::ValueId condition{2, 1, graph};
    require(model.sampleCount() == 0, "Expected an empty sample");

    const auto changed = model.chg(value);
    const auto needed = model.need(operation);
    const auto trueWhen = model.tru(condition);
    const guide::BitView records[]{changed, needed, trueWhen};
    for (const auto record : records) {
        require(record.samples == 0 && record.words.empty(), "Expected an empty record");
        require(guide::count(record) == 1 && guide::frequency(1, record.samples) == 1.0,
                "Unknown activity must be treated as always active");
    }
    require(guide::countOr(changed, needed) == 1, "Expected always-active union");
    require(guide::countAnd(needed, trueWhen) == 1, "Expected always-active intersection");
    require(guide::countAndNot(changed, needed) == 0 && guide::frequency(0, model.sampleCount()) == 0.0,
            "Always-active records have no exclusive cycles");
    require(model.size(grh::op::add, 8) == 1, "Expected the static size placeholder");
}

void testSampleQueries()
{
    // Only the low eight bits are sampled cycles.
    const std::uint64_t aWords[]{0b011'01100100};
    const std::uint64_t bWords[]{0b110'00100101};
    const guide::BitView a{aWords, 8};
    const guide::BitView b{bWords, 8};
    require(guide::count(a) == 3 && guide::count(b) == 3, "Expected three active cycles in each record");
    require(guide::countAnd(a, b) == 2, "Expected two shared cycles");
    require(guide::countAndNot(a, b) == 1, "Expected one cycle exclusive to A");
    require(guide::countAndNot(b, a) == 1, "Expected one cycle exclusive to B");
    require(guide::countOr(a, b) == 4, "Expected four active cycles in the union");
    require(guide::frequency(guide::countOr(a, b), a.samples) == 0.5, "Expected activity in half the sample");
}

void testGuidePass()
{
    core::Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto revision = design.revision();
    core::SessionStore session;
    core::PassManagerOptions options;
    options.session = &session;
    core::PassManager manager(options);
    std::string error;
    auto pass = transform::makePass("grhsim-guide-model", {}, error);
    require(pass != nullptr, error);
    manager.addPass(std::move(pass));
    core::PassDiagnostics diagnostics;
    const auto result = manager.run(design, diagnostics);
    require(result.success, diagnostics.messages().empty() ? "Guide model pass failed"
                                                           : diagnostics.messages().front().message);
    require(design.revision() == revision, "Guide model pass changed the graph");
    const auto& model = core::requireSessionValue<guide::Model>(&session, guide::modelSessionKey(graph));
    require(model.sampleCount() == 0, "Guide model pass did not publish an empty model");
}

} // namespace

int main()
{
    try {
        testEmptyModel();
        testSampleQueries();
        testGuidePass();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
