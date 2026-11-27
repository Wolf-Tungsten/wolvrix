#include "grhsim_partition_fixture.hpp"

#include "dialect/grh/ops.hpp"
#include "ingest/firrtl.hpp"

#include <algorithm>
#include <iterator>
#include <sstream>

namespace {
using namespace partition_test;
namespace core = wolvrix::lib::core;
namespace op = wolvrix::lib::dialect::grh::op;

void tag(Fixture& fixture, std::string_view name, std::initializer_list<core::ValueId> values) {
    auto& tree = fixture.graph.getOrCreateSemanticTree("partition-fixture.fir", "top", "top");
    auto node = tree.findNode(tree.root(), name);
    if (!node) node = tree.addNode(tree.root(), name);
    for (const auto value : values) {
        fixture.graph.setOpSemanticIds(fixture.graph.valueDef(value), std::array{node});
    }
    fixture.graph.setValueSemanticIds(*(values.end() - 1), std::array{node});
}

Owner path(const Fixture& fixture, core::ValueId value) {
    const auto result = owner(fixture.graph, fixture.graph.valueDef(value));
    require(result.size() == 3 && result.front() == "compute", "Compute value has no leaf owner");
    return result;
}

std::string partition(Fixture& fixture, std::string_view label,
                      std::string_view whenSize = "-merge-when-size=5") {
    fixture.convert();
    fixture.split();
    const auto trace = artifact(std::string(label) + ".tsv");
    const auto option = "-merge-trace=" + trace.string();
    run(fixture.design, "partition-compute", fixture.session,
        {"-max-supernode-nodes=2", whenSize, option});
    std::ifstream input(trace);
    require(input.is_open(), "Compute trace is missing");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

void checkReplay(std::string_view content) {
    std::map<std::string, std::set<std::string>> members;
    std::set<std::string> stages;
    std::istringstream lines{std::string(content)};
    std::string line;
    bool checkCut = false;
    while (std::getline(lines, line)) {
        std::vector<std::string> columns;
        for (std::size_t begin = 0;;) {
            const auto end = line.find('\t', begin);
            columns.emplace_back(line.substr(begin, end - begin));
            if (end == std::string::npos) break;
            begin = end + 1;
        }
        if (columns[0] == "decision" && columns[5] == "merge") {
            const auto source = columns[3], target = columns[4];
            require(source != target && members.contains(source) && members.contains(target),
                    "Merge trace references a retired or missing group");
            members[target].merge(members[source]);
            require(members.at(source).empty(), "Node was present in two groups");
            members.erase(source);
        } else if (columns[0] == "super") {
            std::set<std::string> expected;
            std::string node;
            std::istringstream list(columns[5]);
            while (std::getline(list, node, ',')) expected.insert(node);
            const auto stage = columns[1], super = columns[3];
            if (stage == "entry")
                members.emplace(super, std::move(expected));
            else
                require(members.at(super) == expected, "Merge replay disagrees with snapshot");
            stages.insert(stage);
        } else if (columns[0] == "cut") {
            checkCut = true;
        }
    }
    require(stages.contains("entry") && stages.contains("graphInitPartition") && checkCut,
            "Trace omitted partition boundaries");
}

void semanticTreeMembers() {
    Fixture fixture;
    const auto a = fixture.input("a", 8);
    const auto b = fixture.input("b", 8);
    const auto c = fixture.input("c", 8);
    const auto enable = fixture.input("enable");
    const auto clock = fixture.input("clock");
    const auto first = fixture.compute(op::add, Fixture::type(8), {a, b});
    const auto second = fixture.compute(op::bitXor, Fixture::type(8), {first, c});
    tag(fixture, "result", {first, second});
    fixture.task("display", {enable, second, clock}, {"posedge"});

    const auto trace = partition(fixture, "semantic-members");
    require(path(fixture, first) == path(fixture, second), "SemanticTree Node split across owners");
    require(trace.find("\tresult\n") != std::string::npos, "Trace lost the semantic name");
    require(fixture.graph.validateSemanticTree().empty(), "Compute changed the SemanticTree");
    checkReplay(trace);
}

void sharedSemanticOperationUsesAcyclicOwner() {
    Fixture fixture;
    const auto a = fixture.input("a", 8);
    const auto b = fixture.input("b", 8);
    const auto enable = fixture.input("enable");
    const auto clock = fixture.input("clock");
    const auto upstream = fixture.compute(op::add, Fixture::type(8), {a, b});
    const auto first = fixture.compute(op::bitAnd, Fixture::type(8), {upstream, a});
    const auto shared = fixture.compute(op::bitXor, Fixture::type(8), {first, b});
    const auto last = fixture.compute(op::bitOr, Fixture::type(8), {shared, a});
    tag(fixture, "A", {upstream});
    tag(fixture, "B", {first, last});
    const auto& tree = *fixture.graph.semanticTree();
    const std::array sources{tree.findNode(tree.root(), "A"), tree.findNode(tree.root(), "B")};
    const auto sharedOp = fixture.graph.valueDef(shared);
    fixture.graph.setOpSemanticIds(sharedOp, sources);
    fixture.task("display", {enable, last, clock}, {"posedge"});

    const auto trace = partition(fixture, "shared-semantic-owner");
    require(path(fixture, upstream).back() != path(fixture, first).back(),
            "Different source Nodes lost their identities");
    require(path(fixture, first) == path(fixture, shared) && path(fixture, shared) == path(fixture, last),
            "Shared operation did not use the acyclic source Node");
    require(trace.find("\tcyclic-owner\n") == std::string::npos,
            "Shared operation introduced an avoidable Node fragment");
    require(std::ranges::equal(fixture.graph.opSemanticIds(sharedOp), sources),
            "Choosing an execution owner dropped source provenance");
    checkReplay(trace);
}

void nonConvexMembers() {
    Fixture fixture;
    const auto a = fixture.input("a", 8);
    const auto b = fixture.input("b", 8);
    const auto c = fixture.input("c", 8);
    const auto enable = fixture.input("enable");
    const auto clock = fixture.input("clock");
    const auto first = fixture.compute(op::add, Fixture::type(8), {a, b});
    const auto middle = fixture.compute(op::bitAnd, Fixture::type(8), {first, c});
    const auto last = fixture.compute(op::bitXor, Fixture::type(8), {middle, b});
    tag(fixture, "split", {first, last});
    tag(fixture, "middle", {middle});
    fixture.task("display", {enable, last, clock}, {"posedge"});

    const auto trace = partition(fixture, "non-convex-members");
    require(path(fixture, first).back() != path(fixture, last).back(),
            "Non-convex membership created a Node cycle");
    require(trace.find("\tcyclic-owner\n") != std::string::npos, "Trace omitted Node fragment");
    require(fixture.graph.opSemanticIds(fixture.graph.valueDef(first)).front() ==
            fixture.graph.opSemanticIds(fixture.graph.valueDef(last)).front(),
            "Node fragments lost common provenance");
    checkReplay(trace);
}

void unnamedComputeChainFollowsConsumer() {
    Fixture fixture;
    const auto a = fixture.input("a", 8);
    const auto b = fixture.input("b", 8);
    const auto enable = fixture.input("enable");
    const auto clock = fixture.input("clock");
    const auto first = fixture.compute(op::add, Fixture::type(8), {a, b});
    const auto second = fixture.compute(op::bitAnd, Fixture::type(8), {first, a});
    const auto last = fixture.compute(op::bitXor, Fixture::type(8), {second, b});
    tag(fixture, "result", {last});
    fixture.task("display", {enable, last, clock}, {"posedge"});

    const auto trace = partition(fixture, "unnamed-compute-chain");
    require(path(fixture, first) == path(fixture, last) && path(fixture, second) == path(fixture, last),
            "An unnamed dependency did not follow its named consumer");
    require(fixture.graph.opSemanticIds(fixture.graph.valueDef(first)).empty() &&
            fixture.graph.opSemanticIds(fixture.graph.valueDef(second)).empty(),
            "Compute ownership manufactured source provenance");
    checkReplay(trace);
}

void mergeWhenAndDegreeRules() {
    Fixture fixture;
    const auto data = fixture.input("data", 8);
    const auto mask = fixture.input("mask", 8);
    const auto bit = fixture.input("bit");
    const auto extra = fixture.input("extra");
    const auto clock = fixture.input("clock");
    const auto cond = fixture.compute(op::bitXor, Fixture::type(1), {bit, extra});
    const auto a = fixture.compute(op::mux, Fixture::type(8), {cond, data, mask});
    const auto b = fixture.compute(op::mux, Fixture::type(8), {cond, mask, data});
    const auto tail = fixture.compute(op::bitOr, Fixture::type(8), {a, b});
    tag(fixture, "cond", {cond});
    tag(fixture, "a", {a});
    tag(fixture, "b", {b});
    tag(fixture, "tail", {tail});
    fixture.graph.setAttr(fixture.graph.valueDef(a), "firrtl.when", true);
    fixture.graph.setAttr(fixture.graph.valueDef(b), "firrtl.when", true);
    const auto task = fixture.task("display", {bit, tail, clock}, {"posedge"});

    const auto trace = partition(fixture, "merge-rules", "-merge-when-size=1");
    require(path(fixture, a)[1] == path(fixture, b)[1] &&
            path(fixture, a)[2] != path(fixture, b)[2],
            "when siblings did not become distinct Nodes in one supernode");
    require(trace.find("\tmergeWhenNodes\t") != std::string::npos &&
            trace.find("\tmergeOut1\t") != std::string::npos &&
            trace.find("\tmergeIn1\t") != std::string::npos, "Trace omitted coarsening decisions");
    require(owner(fixture.graph, task).back() != path(fixture, tail).back(),
            "Pure Node absorbed the system task's identity");
    checkReplay(trace);
}

void mergeSiblingsWithSharedPredecessors() {
    Fixture fixture;
    const auto a = fixture.input("a", 8);
    const auto b = fixture.input("b", 8);
    const auto en = fixture.input("enable");
    const auto clock = fixture.input("clock");
    const auto p = fixture.compute(op::bitOr, Fixture::type(8), {a, b});
    const auto q = fixture.compute(op::bitAnd, Fixture::type(8), {a, b});
    const auto x = fixture.compute(op::bitXor, Fixture::type(8), {p, q});
    const auto y = fixture.compute(op::add, Fixture::type(8), {p, q});
    tag(fixture, "p", {p});
    tag(fixture, "q", {q});
    tag(fixture, "x", {x});
    tag(fixture, "y", {y});
    fixture.task("display", {en, x, y, clock}, {"posedge"});
    fixture.task("display", {en, y, x, clock}, {"posedge"});

    const auto trace = partition(fixture, "merge-siblings");
    require(path(fixture, x)[1] == path(fixture, y)[1],
            "Nodes with the same two predecessors did not merge");
    const auto decision = trace.find("\tmergeSublings\t");
    require(decision != std::string::npos &&
            trace.substr(decision, trace.find('\n', decision) - decision).find("\tmerge\t") != std::string::npos,
            "Trace omitted the sibling contraction");
    require(trace.find("window\t") != std::string::npos, "Trace omitted initial partition costs");
    checkReplay(trace);
}

void firrtlGuardAndResetProvenance() {
    const auto source = artifact("branch-trace.fir");
    std::ofstream(source) << R"FIR(FIRRTL version 6.0.0
circuit top :
  public module top :
    input clock : Clock
    input reset : AsyncReset
    input select : UInt<1>
    input x : UInt<8>
    input y : UInt<8>
    output q : UInt<8>
    regreset state : UInt<8>, clock, reset, UInt<8>(0)
    wire mixed : UInt<8>
    connect mixed, x
    when select :
      connect mixed, y
    connect state, mixed
    connect q, state
)FIR";
    wolvrix::lib::ingest::IngestRequest request;
    request.sources.push_back({wolvrix::lib::ingest::SourceLanguage::Firrtl, source, "test"});
    request.firrtl.nodeAnnotations = true;
    request.firrtl.invalidPolicy = wolvrix::lib::ingest::FirrtlInvalidPolicy::Zero;
    auto loaded = wolvrix::lib::ingest::readSources(request);
    require(loaded.success(), "FIRRTL branch and reset fixture failed to ingest");
    auto& design = *loaded.design;
    const auto& graph = *design.findGraph("top");
    unsigned whens = 0, resets = 0;
    for (const auto operation : graph.operations()) {
        whens += core::readAttribute<bool>(graph, operation, "firrtl.when").value_or(false);
        resets += core::readAttribute<std::string>(graph, operation, "firrtl.resetWriter") == "async";
    }
    require(whens == 1 && resets == 1, "FIRRTL lowered branch and reset without their provenance");
    core::SessionStore session;
    for (const std::string_view pass : {"grh-to-grhsim", "split-event-output", "split-compute-commit"})
        run(design, pass, session);
    const auto trace = artifact("branch-trace.tsv");
    const auto traceOption = "-merge-trace=" + trace.string();
    run(design, "partition-compute", session, {traceOption});
    std::ifstream input(trace);
    const std::string content{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    require(content.find("reset-writer\t") != std::string::npos, "Trace did not classify the reset Commit writer");
    require(content.find("\tmixed\n") != std::string::npos, "Trace did not retain the FIRRTL Node");
    checkReplay(content);
}
} // namespace

int main() {
    try {
        semanticTreeMembers();
        sharedSemanticOperationUsesAcyclicOwner();
        nonConvexMembers();
        unnamedComputeChainFollowsConsumer();
        mergeWhenAndDegreeRules();
        mergeSiblingsWithSharedPredecessors();
        firrtlGuardAndResetProvenance();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "[grhsim-firrtl-nodes] " << error.what() << '\n';
        return 1;
    }
}
