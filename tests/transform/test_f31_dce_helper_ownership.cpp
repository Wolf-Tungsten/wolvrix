#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "core/transform.hpp"
#include "transform/dead_code_elim.hpp"
#include "transform/verify.hpp"
#include "grhsim_oracle.hpp"

#include <algorithm>
#include <array>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace wolvrix::lib::core;
using namespace wolvrix::lib::transform;
unsigned activeCase = 0;

void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}

struct Recorder final : SemanticExchangeObserver {
    std::vector<SemanticLivenessStart> starts;
    std::map<SemanticId, SemanticNodeDceDeletionEvidence> deletions;
    void begin(std::string_view, std::string_view) override {}
    void touch(SemanticId, bool = false) override {}
    void added(SemanticId) override {}
    void commit() override {}
    void abort() noexcept override {}
    void boundary(std::string_view, std::string_view) override {}
    void lineage(SemanticId, SemanticId, std::span<const int64_t>) override {}
    void livenessStart(const SemanticLivenessStart &start) override { starts.push_back(start); }
    void decision(SemanticId node, std::string_view outcome, std::string_view,
                  std::span<const SemanticId>, std::optional<uint64_t>, std::optional<uint64_t>,
                  SemanticDecisionWitness, std::optional<SemanticNodeDceDeletionEvidence> evidence) override {
        if (outcome == "delete" && evidence) deletions[node] = *evidence;
    }
};

enum class Case {
    Plain, Indexed, NamedSource, LiveAnchor, Formal, SpecialBinding, LiveValueBinding,
    MissingRelation, WrongCurrent, WrongBinding, EnableUse, IndexUse, ClockUse,
    OtherConsumer, ForeignAnchor, Budget,
    MuxExact, MuxSingleOwner, MuxSelector, ExactExtraWriter,
    User0, User0Indexed, User0Binding, User0WrongCurrent, User0MissingRelation,
    User0WrongBinding, User0ForeignWriterBinding, User0CurrentBinding, User0ClockBinding,
    User0ResetBinding, User0TwoWriters, User0OtherFamily, User0MultipleOwners,
    User0StateRead, User0SecondCurrent, User0MultipleCurrents,
    User0EnableUse, User0IndexUse, User0ClockUse, User0Formal, User0NamedSource,
    User0LiveAnchor, User0PartialGroup,
};

bool sourceScope(Case mode) { return mode >= Case::User0; }

bool accepts(Case mode) {
    return mode == Case::Plain || mode == Case::Indexed || mode == Case::MuxExact ||
        mode == Case::MuxSingleOwner || mode == Case::MuxSelector || mode == Case::ExactExtraWriter ||
        mode == Case::User0 || mode == Case::User0Indexed || mode == Case::User0Binding;
}

struct Fixture {
    Design design;
    Graph &graph;
    SemanticId a, b, current, next;
    ValueId packed, payload;
    OperationId writer;
    std::vector<OperationId> helpers;
    std::vector<std::string> inputNames;
    std::vector<int64_t> inputNodes;

    SemanticId node(const std::string &name) {
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        return graph.addSemanticNode({0, tree.root(), name, {}, {}});
    }
    ValueId input(const std::string &name, int32_t width) {
        const auto value = graph.createValue(graph.internSymbol(name), width, false);
        graph.bindInputPort(name, value);
        const auto owner = node(name);
        graph.setValueSemanticIds(value, {&owner, 1});
        inputNames.push_back(name);
        inputNodes.push_back(owner);
        graph.setMetadata("firrtl.semanticPortNames", inputNames);
        graph.setMetadata("firrtl.semanticPortNodes", inputNodes);
        return value;
    }
    ValueId assign(ValueId value, const std::vector<SemanticId> &owners, const std::string &name) {
        const auto result = graph.createValue(graph.internSymbol(name), graph.valueLogicalType(value));
        const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign, graph.internSymbol(name + "_op"));
        graph.addOperand(operation, value);
        graph.addResult(operation, result);
        graph.setOpSemanticIds(operation, owners);
        return result;
    }
    ValueId mux(ValueId select, ValueId yes, ValueId no, const std::vector<SemanticId> &owners,
                const std::string &name) {
        const auto result = graph.createValue(graph.internSymbol(name), graph.valueLogicalType(yes));
        const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::mux, graph.internSymbol(name + "_op"));
        for (const auto operand : {select, yes, no}) graph.addOperand(operation, operand);
        graph.addResult(operation, result); graph.setOpSemanticIds(operation, owners);
        return result;
    }
    ValueId slice(ValueId value, int32_t width, const std::string &name,
                  const std::vector<SemanticId> &owners = {}) {
        const auto result = graph.createValue(graph.internSymbol(name), width, false);
        const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceStatic, graph.internSymbol(name + "_op"));
        graph.addOperand(operation, value);
        graph.addResult(operation, result);
        graph.setAttr(operation, "sliceStart", int64_t{0});
        graph.setAttr(operation, "sliceEnd", int64_t{width - 1});
        if (owners.empty()) graph.setOpSemanticIds(operation, {&next, 1});
        else graph.setOpSemanticIds(operation, owners);
        return result;
    }
    void relation(OperationId operation, SemanticId consumer, SemanticId state) {
        graph.addSemanticBoundaryUse({consumer, state, {}, operation,
            std::numeric_limits<uint32_t>::max(), "state_update"});
    }
    SemanticId otherStorage() {
        const auto owner = node("other_storage");
        const auto declaration = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("q_other"));
        ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, declaration, {ValueType::Logic, 16, false, LogicDomain::FourState, {}});
        graph.setOpSemanticIds(declaration, {&owner, 1});
        const auto output = graph.createValue(graph.internSymbol("other_output"), 16, false);
        const auto read = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerReadPort, graph.internSymbol("other_read"));
        graph.addResult(read, output); graph.setAttr(read, "regSymbol", std::string("q_other"));
        graph.setOpSemanticIds(read, {&owner, 1}); graph.setValueSemanticIds(output, {&owner, 1});
        graph.bindOutputPort("other_out", output);
        return owner;
    }
    Fixture(Case mode) : graph(design.createGraph("payload_helpers")) {
        design.markAsTop("payload_helpers");
        a = node("unused_member_a"); b = node("unused_member_b");
        current = node("storage_identity"); next = node("payload_consumer");
        const bool indexed = mode == Case::Indexed || mode == Case::IndexUse ||
            mode == Case::User0Indexed || mode == Case::User0IndexUse;
        const bool withMux = mode >= Case::MuxExact;
        const std::vector<SemanticId> helperOwners = mode == Case::MuxSingleOwner ?
            std::vector<SemanticId>{a} : std::vector<SemanticId>{a, b};
        const auto high = input("high", 8), low = input("low", 8);
        auto clock = input("clock", 1), enable = input("enable", 1);
        auto index = indexed ? input("index", 2) : ValueId{};
        auto alternate = withMux && mode != Case::User0PartialGroup ? input("alternate", 16) : ValueId{};
        packed = graph.createValue(graph.internSymbol("packed"), 16, false);
        const auto concat = graph.createOperation(::wolvrix::lib::dialect::grh::op::concat, graph.internSymbol("pack"));
        graph.addOperand(concat, high); graph.addOperand(concat, low); graph.addResult(concat, packed);
        graph.setOpSemanticIds(concat, helperOwners);
        helpers.push_back(concat);
        auto selector = enable;
        if (mode == Case::MuxSelector) {
            selector = slice(packed, 1, "payload_select", helperOwners);
            helpers.push_back(graph.valueDef(selector));
        }
        if (mode == Case::User0PartialGroup) {
            alternate = graph.createValue(graph.internSymbol("literal"), 16, false);
            const auto literal = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant, graph.internSymbol("literal_op"));
            graph.addResult(literal, alternate); graph.setAttr(literal, "constValue", std::string("16'h55aa"));
            graph.setOpSemanticIds(literal, helperOwners);
        }
        auto value = packed;
        for (unsigned i = 0; i < (mode == Case::Budget ? 70 : withMux ? 9 : 2); ++i) {
            value = withMux ? mux(selector, value, alternate, helperOwners, "helper_" + std::to_string(i)) :
                assign(value, helperOwners, "helper_" + std::to_string(i));
            helpers.push_back(graph.valueDef(value));
        }
        payload = assign(value, {next}, "actual_payload");
        if (mode == Case::EnableUse || mode == Case::User0EnableUse) enable = slice(packed, 1, "derived_enable");
        if (mode == Case::ClockUse || mode == Case::User0ClockUse) clock = slice(packed, 1, "derived_clock");
        if (mode == Case::IndexUse || mode == Case::User0IndexUse) index = slice(packed, 2, "derived_index");
        const auto declaration = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("q"));
        ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, declaration,
            {ValueType::Logic, indexed ? 64 : 16, false, LogicDomain::FourState, indexed ? std::vector<int64_t>{4} : std::vector<int64_t>{}});
        graph.setOpSemanticIds(declaration, {&current, 1});
        const auto output = graph.createValue(graph.internSymbol("output"), 16, false);
        const auto read = graph.createOperation(indexed ? ::wolvrix::lib::dialect::grh::op::registerReadArrayPort : ::wolvrix::lib::dialect::grh::op::registerReadPort,
            graph.internSymbol("read"));
        if (indexed) graph.addOperand(read, index);
        graph.addResult(read, output); graph.setAttr(read, "regSymbol", std::string("q"));
        graph.setOpSemanticIds(read, {&current, 1}); graph.setValueSemanticIds(output, {&current, 1});
        if (mode == Case::User0StateRead) graph.setOpSemanticIds(read, std::array{current, next});
        graph.bindOutputPort("out", output);
        writer = graph.createOperation(indexed ? ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort : ::wolvrix::lib::dialect::grh::op::registerWritePort,
            graph.internSymbol("write"));
        graph.addOperand(writer, enable);
        if (indexed) graph.addOperand(writer, index);
        graph.addOperand(writer, payload); graph.addOperand(writer, clock);
        graph.setAttr(writer, "regSymbol", std::string("q"));
        graph.setAttr(writer, "writerOrder", int64_t{0});
        graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
        graph.setAttr(writer, "firrtl.clockOperand", int64_t{indexed ? 3 : 2});
        graph.setOpSemanticIds(writer, {&next, 1});
        if (mode != Case::MissingRelation && mode != Case::User0MissingRelation)
            relation(sourceScope(mode) ? OperationId{} : writer, next,
                mode == Case::WrongCurrent || mode == Case::User0WrongCurrent ? a : current);
        if (mode == Case::User0SecondCurrent) relation({}, next, otherStorage());
        if (mode == Case::User0MultipleCurrents) {
            const auto other = node("second_current");
            graph.setOpSemanticIds(declaration, std::array{current, other});
            graph.setValueSemanticIds(output, std::array{current, other});
        }
        if (mode == Case::User0MultipleOwners) graph.setOpSemanticIds(writer, std::array{next, node("second_writer_owner")});
        if (mode == Case::NamedSource || mode == Case::User0NamedSource)
            graph.addSemanticBoundaryUse({a, next, value, graph.valueDef(payload), 0, "data"});
        if (mode == Case::LiveAnchor || mode == Case::User0LiveAnchor) graph.setValueSemanticIds(packed, std::array{a, b});
        if (mode == Case::Formal || mode == Case::User0Formal) graph.bindOutputPort("packed_out", packed);
        if (mode == Case::ForeignAnchor) {
            const auto other = node("real_named_boundary");
            graph.setValueSemanticIds(payload, {&other, 1});
        }
        if (mode == Case::OtherConsumer) {
            const auto other = node("second_consumer");
            const auto otherWriter = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort, graph.internSymbol("other_write"));
            for (const auto operand : {enable, packed, clock}) graph.addOperand(otherWriter, operand);
            graph.setAttr(otherWriter, "regSymbol", std::string("q"));
            graph.setAttr(otherWriter, "writerOrder", int64_t{1});
            graph.setAttr(otherWriter, "eventEdge", std::vector<std::string>{"negedge"});
            graph.setAttr(otherWriter, "firrtl.clockOperand", int64_t{2});
            graph.setOpSemanticIds(otherWriter, {&other, 1}); relation(otherWriter, other, current);
        }
        OperationId extraWriter;
        if (mode == Case::ExactExtraWriter || mode == Case::User0TwoWriters ||
            mode == Case::User0OtherFamily || mode == Case::User0ForeignWriterBinding) {
            const auto other = mode == Case::User0ForeignWriterBinding ? node("other_writer_owner") : next;
            const std::string symbol = mode == Case::User0OtherFamily ? "q_other" : "q";
            if (mode == Case::User0OtherFamily) otherStorage();
            extraWriter = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort, graph.internSymbol("extra_write"));
            for (const auto operand : {enable, alternate, clock}) graph.addOperand(extraWriter, operand);
            graph.setAttr(extraWriter, "regSymbol", symbol); graph.setAttr(extraWriter, "writerOrder", int64_t{1});
            graph.setAttr(extraWriter, "eventEdge", std::vector<std::string>{"negedge"});
            graph.setAttr(extraWriter, "firrtl.clockOperand", int64_t{2}); graph.setOpSemanticIds(extraWriter, {&other, 1});
            if (mode == Case::ExactExtraWriter) relation(extraWriter, next, current);
        }
        if (mode == Case::SpecialBinding || mode == Case::LiveValueBinding || mode == Case::WrongBinding) {
            SemanticBinding binding;
            binding.semantic = mode == Case::WrongBinding ? next : a;
            binding.role = mode == Case::WrongBinding ? SemanticBindingRole::RegisterNext :
                mode == Case::SpecialBinding ? SemanticBindingRole::MemoryReadAddress : SemanticBindingRole::Value;
            binding.value = mode == Case::WrongBinding ? high : packed;
            binding.sourceWidth = 16;
            if (mode == Case::WrongBinding) binding.operation = writer;
            graph.addSemanticBinding(std::move(binding));
        }
        if (mode == Case::User0Binding || mode == Case::User0WrongBinding || mode == Case::User0ForeignWriterBinding ||
            mode == Case::User0CurrentBinding || mode == Case::User0ClockBinding || mode == Case::User0ResetBinding) {
            SemanticBinding binding;
            binding.semantic = next; binding.sourceWidth = 16;
            binding.role = SemanticBindingRole::RegisterNext; binding.operation = writer; binding.value = payload;
            if (mode == Case::User0WrongBinding) binding.value = packed;
            if (mode == Case::User0ForeignWriterBinding) { binding.operation = extraWriter; binding.value = alternate; }
            if (mode == Case::User0CurrentBinding) {
                binding.role = SemanticBindingRole::RegisterCurrent; binding.operation = read; binding.value = output;
            }
            if (mode == Case::User0ClockBinding || mode == Case::User0ResetBinding) {
                binding.role = mode == Case::User0ClockBinding ? SemanticBindingRole::Clock : SemanticBindingRole::Reset;
                binding.operation = {}; binding.value = clock; binding.sourceWidth = 1;
            }
            graph.addSemanticBinding(std::move(binding));
        }
    }
    std::pair<bool, DeadCodeElimPass::Stats> run(bool keepDeclared = false) {
        PassManager manager;
        manager.options().keepDeclaredSymbols = keepDeclared;
        auto pass = std::make_unique<DeadCodeElimPass>();
        const auto *dce = pass.get();
        manager.addPass(std::move(pass)); manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        require(result.success && !diagnostics.hasError(), "DCE/verify failed");
        require(graph.validateUseLists().empty() && graph.validateSemanticTree().empty(), "invalid graph after DCE");
        return {result.changed, dce->stats()};
    }
};

std::vector<grhsim_test::Observation> observe(const Graph &graph) {
    grhsim_test::Oracle oracle(graph, {}, nullptr, true);
    std::vector<grhsim_test::Observation> result;
    for (unsigned i = 0; i < 16; ++i)
        result.push_back(oracle.eval({{"clock", i % 2}, {"enable", i < 12}, {"index", (i / 2) % 4},
                                    {"high", i * 17}, {"low", 255 - i * 13}, {"alternate", i * 257}}));
    return result;
}

void check(Case mode, bool keepDeclared = false) {
    activeCase = static_cast<unsigned>(mode) + (keepDeclared ? 100 : 0);
    Fixture f(mode);
    const bool accepted = !keepDeclared && accepts(mode);
    const auto expected = observe(f.graph);
    const auto nextId = f.graph.semanticTree()->nextNodeId();
    const auto operationCount = f.graph.operations().size(), valueCount = f.graph.values().size();
    const std::vector<ValueId> writerOperands(f.graph.opOperands(f.writer).begin(), f.graph.opOperands(f.writer).end());
    Recorder recorder;
    f.graph.freeze();
    f.graph.setSemanticExchangeObserver(&recorder);
    const auto [changed, stats] = f.run(keepDeclared);
    f.graph.setSemanticExchangeObserver(nullptr);
    require(f.graph.semanticTree()->contains(f.a) != accepted && f.graph.semanticTree()->contains(f.b) != accepted,
        "helper identity retirement decision differs");
    require(f.graph.semanticTree()->contains(f.current) && f.graph.semanticTree()->contains(f.next), "real state consumer retired");
    require(f.graph.semanticTree()->nextNodeId() == nextId, "DCE allocated a new public identity");
    require(f.graph.operations().size() == operationCount && f.graph.values().size() == valueCount,
        "membership repair changed physical IR");
    require(std::equal(writerOperands.begin(), writerOperands.end(), f.graph.opOperands(f.writer).begin()),
        "state writer operands changed");
    require(observe(f.graph) == expected, "state/output observations changed");
    for (const auto helper : f.helpers) {
        const auto owners = f.graph.opSemanticIds(helper);
        if (accepted) require(owners.size() == 1 && owners.front() == f.next, "helper did not reach authoritative consumer");
        else require(std::find(owners.begin(), owners.end(), f.a) != owners.end() &&
                     std::find(owners.begin(), owners.end(), f.b) != owners.end(), "failed proof changed original owner set");
    }
    if (accepted) {
        require(changed && stats.helperOpsReowned == f.helpers.size(), "missing ownership stats");
        for (const auto owner : {f.a, f.b}) {
            require(recorder.deletions.contains(owner) && recorder.deletions.at(owner).ownedOperationCount == 0 &&
                recorder.deletions.at(owner).liveOwnedOperationCount == 0, "stale final deletion ownership evidence");
            require(std::none_of(recorder.starts.begin(), recorder.starts.end(), [&](const auto &start) {
                return start.node == owner && start.kind == SemanticLivenessStartKind::OwnedOperation;
            }), "retired helper alias emitted a stale owned-operation start");
        }
    }
    require(!f.run(keepDeclared).first, "helper ownership repair is not idempotent");
}
} // namespace

int main() {
    try {
        for (const auto mode : {Case::Plain, Case::Indexed, Case::NamedSource, Case::LiveAnchor, Case::Formal,
             Case::SpecialBinding, Case::LiveValueBinding, Case::MissingRelation, Case::WrongCurrent,
             Case::WrongBinding, Case::EnableUse, Case::IndexUse, Case::ClockUse, Case::OtherConsumer,
             Case::ForeignAnchor, Case::Budget, Case::MuxExact, Case::MuxSingleOwner, Case::MuxSelector,
             Case::ExactExtraWriter, Case::User0, Case::User0Indexed, Case::User0Binding, Case::User0WrongCurrent,
             Case::User0MissingRelation, Case::User0WrongBinding, Case::User0ForeignWriterBinding,
             Case::User0CurrentBinding, Case::User0ClockBinding, Case::User0ResetBinding, Case::User0TwoWriters,
             Case::User0OtherFamily, Case::User0MultipleOwners, Case::User0StateRead, Case::User0SecondCurrent,
             Case::User0MultipleCurrents, Case::User0EnableUse, Case::User0IndexUse, Case::User0ClockUse,
             Case::User0Formal, Case::User0NamedSource, Case::User0LiveAnchor, Case::User0PartialGroup}) check(mode);
        check(Case::Plain, true);
        check(Case::User0, true);
    } catch (const std::exception &error) {
        std::cerr << "[f31-dce-helper-ownership] case=" << activeCase << ' ' << error.what() << '\n';
        return 1;
    }
    return 0;
}
