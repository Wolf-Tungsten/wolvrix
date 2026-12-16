#include "core/wolvrix.hpp"
#include "dialect/grh/ops.hpp"
#include "core/transform.hpp"
#include "transform/dead_code_elim.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace transform = wolvrix::lib::transform;

namespace {

int fail(const std::string &message) {
    std::cerr << "[f31-dce-alias-retirement] " << message << '\n';
    return 1;
}

::wolvrix::lib::core::ValueId constant(::wolvrix::lib::core::Graph &graph, const std::string &name, int32_t width,
                      const std::string &literal, ::wolvrix::lib::core::SemanticId owner) {
    const auto value = graph.createValue(graph.internSymbol(name), width, false);
    const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant,
                                                  graph.internSymbol(name + "_op"));
    graph.addResult(operation, value);
    graph.setAttr(operation, "constValue", literal);
    graph.setValueSemanticIds(value, {&owner, 1});
    graph.setOpSemanticIds(operation, {&owner, 1});
    return value;
}

struct SharedAliasFixture {
    ::wolvrix::lib::core::Design design;
    ::wolvrix::lib::core::Graph &graph;
    ::wolvrix::lib::core::SemanticTree &tree;
    ::wolvrix::lib::core::SemanticId producer, used, unused, consumer;
    ::wolvrix::lib::core::ValueId source, output;
    ::wolvrix::lib::core::OperationId assignment;

    SharedAliasFixture(const std::string &name, bool recordUse = true)
        : graph(design.createGraph(name)),
          tree(graph.getOrCreateSemanticTree("unit", "circuit", name)),
          producer(tree.addNode(tree.root(), "producer")),
          used(tree.addNode(tree.root(), "a_1")),
          unused(tree.addNode(tree.root(), "a_0")),
          consumer(tree.addNode(tree.root(), "consumer")) {
        source = constant(graph, "shared_source", 8, "8'h53", producer);
        const std::array members{producer, used, unused};
        graph.setValueSemanticIds(source, members);
        output = graph.createValue(graph.internSymbol("output"), 8, false);
        assignment = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                           graph.internSymbol("consume_a_1"));
        graph.addOperand(assignment, source);
        graph.addResult(assignment, output);
        graph.setOpSemanticIds(assignment, {&consumer, 1});
        graph.setValueSemanticIds(output, {&consumer, 1});
        graph.bindOutputPort("out", output);
        if (recordUse)
            graph.addSemanticBoundaryUse({used, consumer, source, assignment, 0, "data"});
    }

    bool run(bool keepDeclared = false, bool *changed = nullptr) {
        ::wolvrix::lib::core::PassManager manager;
        manager.options().keepDeclaredSymbols = keepDeclared;
        manager.addPass(std::make_unique<transform::DeadCodeElimPass>());
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (changed) *changed = result.changed;
        return result.success && !diagnostics.hasError() && graph.validateSemanticTree().empty();
    }
};

int retireUnusedIdentity() {
    SharedAliasFixture fixture("shared_scalar_identity");
    const auto definition = fixture.graph.valueDef(fixture.source);
    const auto nextId = fixture.tree.nextNodeId();
    const auto operations = fixture.graph.operations().size();
    const auto values = fixture.graph.values().size();
    if (!fixture.tree.contains(fixture.unused) || !fixture.tree.contains(fixture.used))
        return fail("both split member identities must exist before DCE");
    if (!fixture.run() || fixture.tree.contains(fixture.unused) ||
        !fixture.tree.contains(fixture.used) || !fixture.tree.contains(fixture.producer) ||
        fixture.graph.valueDef(fixture.source) != definition ||
        fixture.graph.opOperands(fixture.assignment).front() != fixture.source ||
        fixture.graph.operations().size() != operations || fixture.graph.values().size() != values ||
        fixture.tree.nextNodeId() != nextId || fixture.tree.name(fixture.used) != "a_1")
        return fail("unused identity must retire without changing shared physical implementation or IDs");
    bool changed = true;
    if (!fixture.run(false, &changed) || changed)
        return fail("shared identity retirement must be idempotent");
    return 0;
}

int preserveUnknownSources() {
    for (const bool ambiguous : {false, true}) {
        SharedAliasFixture fixture(ambiguous ? "ambiguous_native_source" : "missing_native_source", ambiguous);
        if (ambiguous)
            fixture.graph.addSemanticBoundaryUse({fixture.unused, fixture.consumer, fixture.source,
                                                   fixture.assignment, 0, "data"});
        if (!fixture.run() || !fixture.tree.contains(fixture.used) || !fixture.tree.contains(fixture.unused))
            return fail("missing or ambiguous native source evidence must preserve all candidate identities");
    }
    return 0;
}

int preserveNamedChain() {
    SharedAliasFixture fixture("native_alias_chain");
    const auto intermediate = fixture.tree.addNode(fixture.tree.root(), "forwarding_alias");
    fixture.graph.addValueSemanticIds(fixture.source, {&intermediate, 1});
    fixture.graph.addSemanticBoundaryUse({intermediate, fixture.used, fixture.source, {},
        std::numeric_limits<uint32_t>::max(), "data"});
    if (!fixture.run() || !fixture.tree.contains(intermediate) || !fixture.tree.contains(fixture.used) ||
        fixture.tree.contains(fixture.unused))
        return fail("a live named alias must retain its actual forwarding identity dependency");
    return 0;
}

int preserveNativeSourceSets() {
    enum Case : unsigned { ExactSet, ExactWildcardSet, MissingOwner, NamedSet, SelectedReadSet };
    for (unsigned mode = ExactSet; mode <= SelectedReadSet; ++mode) {
        SharedAliasFixture fixture("native_source_set_" + std::to_string(mode), mode != NamedSet && mode != SelectedReadSet);
        auto &graph = fixture.graph;
        auto &tree = fixture.tree;
        const auto outside = tree.addNode(tree.root(), "outside_complete_source_set");
        graph.addValueSemanticIds(fixture.source, {&outside, 1});
        const auto noOperand = std::numeric_limits<uint32_t>::max();
        if (mode == NamedSet || mode == SelectedReadSet) {
            const auto user = mode == NamedSet ? ::wolvrix::lib::core::OperationId{} : graph.valueDef(fixture.source);
            for (const auto source : {fixture.used, fixture.unused})
                graph.addSemanticBoundaryUse({source, fixture.consumer, fixture.source, user, noOperand, "data"});
        } else {
            graph.addSemanticBoundaryUse({fixture.unused, fixture.consumer, fixture.source, fixture.assignment,
                mode == ExactWildcardSet ? noOperand : 0, "data"});
        }
        if (mode == MissingOwner) {
            const auto missing = tree.addNode(tree.root(), "ordinary_owner_without_source");
            graph.addOpSemanticIds(fixture.assignment, {&missing, 1});
            graph.addValueSemanticIds(fixture.output, {&missing, 1});
        }
        const auto nextId = tree.nextNodeId();
        const auto definition = graph.valueDef(fixture.source);
        const auto operations = graph.operations().size(), values = graph.values().size();
        if (!fixture.run() || !tree.contains(fixture.used) || !tree.contains(fixture.unused) ||
            tree.contains(outside) != (mode == MissingOwner) || graph.valueDef(fixture.source) != definition ||
            graph.opOperands(fixture.assignment).front() != fixture.source || tree.nextNodeId() != nextId ||
            graph.operations().size() != operations || graph.values().size() != values)
            return fail("native source sets must retain every member and retire only an exterior identity, case " +
                std::to_string(mode));
        bool changed = true;
        if (!fixture.run(false, &changed) || changed)
            return fail("source-set alias retirement must be idempotent, case " + std::to_string(mode) +
                ";used=" + std::to_string(tree.contains(fixture.used)) +
                ";other=" + std::to_string(tree.contains(fixture.unused)) +
                ";exterior=" + std::to_string(tree.contains(outside)) +
                ";changed=" + std::to_string(changed));
    }
    return 0;
}

int retireCoveredNamedFallback() {
    enum Case : unsigned {
        Covered, SelectedReadCovered, SelectedTarget, MissingOtherOwner, MultiSourceContainsAlias,
        WildcardContainsAlias, NamedOnly, NoTargetSlots, FormalTarget, SpecialTarget,
        OpaqueTarget, StateTarget, ClockRelation, MixedNamedSlot, MultiSourceCovered,
    };
    for (unsigned mode = Covered; mode <= MultiSourceCovered; ++mode) {
        SharedAliasFixture fixture("covered_named_fallback_" + std::to_string(mode),
            mode != SelectedReadCovered && mode != NamedOnly);
        auto &graph = fixture.graph;
        auto &tree = fixture.tree;
        const auto noOperand = std::numeric_limits<uint32_t>::max();
        const auto observe = [&](::wolvrix::lib::core::ValueId input, const std::string &name) {
            const auto downstream = tree.addNode(tree.root(), name);
            const auto value = graph.createValue(graph.internSymbol(name + "_value"), 8, false);
            const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot, graph.internSymbol(name + "_op"));
            graph.addOperand(operation, input);
            graph.addResult(operation, value);
            graph.setOpSemanticIds(operation, {&downstream, 1});
            graph.setValueSemanticIds(value, {&downstream, 1});
            graph.bindOutputPort(name + "_out", value);
        };
        if (mode != FormalTarget) {
            graph.removeOutputPort("out");
            observe(fixture.output, "downstream");
        }
        auto target = fixture.consumer;
        if (mode == SelectedReadCovered)
            graph.addSemanticBoundaryUse({fixture.used, target, fixture.source, graph.valueDef(fixture.source),
                noOperand, "data"});
        if (mode == NamedOnly)
            graph.addSemanticBoundaryUse({fixture.used, target, fixture.source, {}, noOperand, "data"});
        if (mode == MixedNamedSlot) {
            const auto value = graph.createValue(graph.internSymbol("second_target_value"), 8, false);
            const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot, graph.internSymbol("second_target_op"));
            graph.addOperand(operation, fixture.source);
            graph.addResult(operation, value);
            graph.setOpSemanticIds(operation, {&target, 1});
            graph.setValueSemanticIds(value, {&target, 1});
            observe(value, "second_downstream");
        }
        if (mode == SelectedTarget) {
            target = fixture.used;
            const auto value = graph.createValue(graph.internSymbol("target_value"), 8, false);
            const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign, graph.internSymbol("target_op"));
            graph.addOperand(operation, fixture.source);
            graph.addResult(operation, value);
            graph.setOpSemanticIds(operation, {&target, 1});
            graph.setValueSemanticIds(value, {&target, 1});
            observe(value, "target_downstream");
            graph.addSemanticBoundaryUse({fixture.producer, target, fixture.source, operation, 0, "data"});
        }
        if (mode == MissingOtherOwner) {
            const auto missing = tree.addNode(tree.root(), "ordinary_missing_owner");
            graph.addOpSemanticIds(fixture.assignment, {&missing, 1});
        }
        if (mode == MultiSourceContainsAlias || mode == WildcardContainsAlias)
            graph.addSemanticBoundaryUse({fixture.unused, target, fixture.source, fixture.assignment,
                mode == WildcardContainsAlias ? noOperand : 0, "data"});
        if (mode == MultiSourceCovered) {
            const auto second = tree.addNode(tree.root(), "second_known_source");
            graph.addValueSemanticIds(fixture.source, {&second, 1});
            graph.addSemanticBoundaryUse({second, target, fixture.source, fixture.assignment, 0, "data"});
        }
        if (mode == NoTargetSlots) {
            target = tree.addNode(tree.root(), "named_forwarding_target");
            graph.addValueSemanticIds(fixture.source, {&target, 1});
            graph.addSemanticBoundaryUse({target, fixture.used, fixture.source, {}, noOperand, "data"});
        }
        if (mode == SpecialTarget) {
            ::wolvrix::lib::core::SemanticBinding binding;
            binding.semantic = target;
            binding.role = ::wolvrix::lib::core::SemanticBindingRole::MemoryReadAddress;
            binding.value = fixture.source;
            binding.sourceWidth = 8;
            graph.addSemanticBinding(binding);
        }
        if (mode == OpaqueTarget)
            graph.addSemanticBoundaryUse({target, fixture.producer, {}, {}, noOperand, "external_binding"});
        if (mode == StateTarget) {
            const auto declaration = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("unobserved_q"));
            graph.setAttr(declaration, "width", int64_t{8});
            graph.setAttr(declaration, "isSigned", false);
            graph.setOpSemanticIds(declaration, {&target, 1});
            const auto value = graph.createValue(graph.internSymbol("held_q"), 8, false);
            const auto read = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerReadPort, graph.internSymbol("held_q_read"));
            graph.addResult(read, value);
            graph.setAttr(read, "regSymbol", std::string("unobserved_q"));
            graph.setOpSemanticIds(read, {&target, 1});
            graph.setValueSemanticIds(value, {&target, 1});
            observe(value, "state_downstream");
        }
        graph.addSemanticBoundaryUse({fixture.unused, target, fixture.source, {}, noOperand,
            mode == ClockRelation ? "clock" : "data"});
        const auto nextId = tree.nextNodeId();
        const auto definition = graph.valueDef(fixture.source);
        const bool retire = mode == Covered || mode == SelectedReadCovered || mode == MultiSourceCovered;
        if (!fixture.run() || tree.contains(fixture.unused) == retire || !tree.contains(fixture.used) ||
            !tree.contains(target) || graph.valueDef(fixture.source) != definition ||
            graph.opOperands(fixture.assignment).front() != fixture.source || tree.nextNodeId() != nextId ||
            !graph.validateUseLists().empty())
            return fail("precise operand coverage must supersede only stale named fallback, case " + std::to_string(mode));
        if (retire) {
            bool changed = true;
            if (!fixture.run(false, &changed) || changed)
                return fail("covered named fallback retirement must be idempotent");
        }
    }
    return 0;
}

int preserveProtectedIdentities() {
    for (const unsigned mode : {0u, 1u, 2u, 3u, 4u}) {
        SharedAliasFixture fixture("protected_alias_" + std::to_string(mode));
        if (mode == 0)
            fixture.graph.bindOutputPort("formal_alias", fixture.source);
        if (mode == 1) {
            ::wolvrix::lib::core::SemanticBinding binding;
            binding.semantic = fixture.unused;
            binding.sourceWidth = 0;
            fixture.graph.addSemanticBinding(binding);
        }
        if (mode == 2)
            fixture.graph.addSemanticBoundaryUse({fixture.unused, fixture.producer, {}, {},
                std::numeric_limits<uint32_t>::max(), "state_update"});
        if (mode == 4) {
            ::wolvrix::lib::core::SemanticBinding binding;
            binding.semantic = fixture.unused;
            binding.role = ::wolvrix::lib::core::SemanticBindingRole::MemoryReadAddress;
            binding.value = fixture.source;
            binding.sourceWidth = 8;
            fixture.graph.addSemanticBinding(binding);
        }
        if (!fixture.run(mode == 3) || !fixture.tree.contains(fixture.unused))
            return fail("formal, zero, state, declaration, and non-value binding identities must remain protected");
    }
    return 0;
}

int retireUndemandedOperandIdentity() {
    ::wolvrix::lib::core::Design design;
    auto &graph = design.createGraph("ordinary_alias_operand_slots");
    auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
    const auto producer = tree.addNode(tree.root(), "producer");
    const auto high = tree.addNode(tree.root(), "high_alias");
    const auto low = tree.addNode(tree.root(), "low_alias");
    const auto consumer = tree.addNode(tree.root(), "consumer");
    const auto source = constant(graph, "source", 8, "8'h35", producer);
    const std::array members{producer, high, low};
    graph.setValueSemanticIds(source, members);
    const auto joined = graph.createValue(graph.internSymbol("joined"), 16, false);
    const auto concat = graph.createOperation(::wolvrix::lib::dialect::grh::op::concat, graph.internSymbol("concat"));
    graph.addOperand(concat, source);
    graph.addOperand(concat, source);
    graph.addResult(concat, joined);
    graph.setOpSemanticIds(concat, {&consumer, 1});
    graph.setValueSemanticIds(joined, {&consumer, 1});
    const auto output = graph.createValue(graph.internSymbol("output"), 8, false);
    const auto slice = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceStatic, graph.internSymbol("low_bits"));
    graph.addOperand(slice, joined);
    graph.addResult(slice, output);
    graph.setAttr(slice, "sliceStart", int64_t{0});
    graph.setAttr(slice, "sliceEnd", int64_t{7});
    graph.setOpSemanticIds(slice, {&consumer, 1});
    graph.setValueSemanticIds(output, {&consumer, 1});
    graph.bindOutputPort("out", output);
    graph.addSemanticBoundaryUse({high, consumer, source, concat, 0, "data"});
    graph.addSemanticBoundaryUse({low, consumer, source, concat, 1, "data"});
    ::wolvrix::lib::core::PassManager manager;
    manager.addPass(std::make_unique<transform::DeadCodeElimPass>());
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    const auto result = manager.run(design, diagnostics);
    if (!result.success || diagnostics.hasError() || tree.contains(high) || !tree.contains(low) ||
        !tree.contains(producer) || !graph.validateSemanticTree().empty())
        return fail("ordinary shared aliases must follow their own demanded operand slot");
    return 0;
}

int preserveLiveClockIdentity() {
    ::wolvrix::lib::core::Design design;
    auto &graph = design.createGraph("live_clock_alias");
    auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
    const auto producer = tree.addNode(tree.root(), "clock_source");
    const auto clockAlias = tree.addNode(tree.root(), "live_clock_alias");
    const auto unused = tree.addNode(tree.root(), "unused_clock_alias");
    const auto current = tree.addNode(tree.root(), "state");
    const auto next = tree.addNode(tree.root(), "state$NEXT");
    const auto clock = constant(graph, "clock_value", 1, "1'b1", producer);
    const std::array members{producer, clockAlias, unused};
    graph.setValueSemanticIds(clock, members);
    const auto declaration = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("q"));
    graph.setAttr(declaration, "width", int64_t{8});
    graph.setAttr(declaration, "isSigned", false);
    graph.setOpSemanticIds(declaration, {&current, 1});
    const auto value = graph.createValue(graph.internSymbol("q_value"), 8, false);
    const auto read = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerReadPort, graph.internSymbol("q_read"));
    graph.addResult(read, value);
    graph.setAttr(read, "regSymbol", std::string("q"));
    graph.setOpSemanticIds(read, {&current, 1});
    graph.setValueSemanticIds(value, {&current, 1});
    graph.bindOutputPort("out", value);
    const auto enable = constant(graph, "enable", 1, "1'b1", next);
    const auto data = constant(graph, "data", 8, "8'h46", next);
    const auto write = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort, graph.internSymbol("q_write"));
    graph.addOperand(write, enable);
    graph.addOperand(write, data);
    graph.addOperand(write, clock);
    graph.setAttr(write, "regSymbol", std::string("q"));
    graph.setAttr(write, "writerOrder", int64_t{0});
    graph.setAttr(write, "eventEdge", std::vector<std::string>{"posedge"});
    graph.setAttr(write, "firrtl.clockOperand", int64_t{2});
    graph.setOpSemanticIds(write, {&next, 1});
    graph.addSemanticBoundaryUse({clockAlias, next, clock, write, 2, "clock"});
    ::wolvrix::lib::core::PassManager manager;
    manager.addPass(std::make_unique<transform::DeadCodeElimPass>());
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    const auto result = manager.run(design, diagnostics);
    if (!result.success || diagnostics.hasError() || !tree.contains(clockAlias) || tree.contains(unused) ||
        !tree.contains(current) || !tree.contains(next) || graph.opOperands(write)[2] != clock ||
        !graph.validateSemanticTree().empty())
        return fail("live state clock use must preserve its exact identity and shared implementation");
    return 0;
}

int proveNextPayloadCoowner() {
    enum Case : unsigned {
        NamedStateRelation, ExactStateRelation, NoStateRelation, UnrelatedPayload,
        EnableOnly, ClockOnly, WrongCurrent, AmbiguousSource, ConflictingSources,
        MissingAllSources, HoldOnly, ClosureBudget, ForeignWriterContext,
        CrossOwnerBoundary, MultipleStateTargets, StickyConflictingSources,
    };
    for (unsigned mode = NamedStateRelation; mode <= StickyConflictingSources; ++mode) {
        SharedAliasFixture fixture("next_payload_coowner_" + std::to_string(mode), mode != MissingAllSources);
        auto &graph = fixture.graph;
        auto &tree = fixture.tree;
        const auto current = tree.addNode(tree.root(), "current_state");
        // The proof uses the temporal relation and actual storage, not a name suffix.
        const auto next = tree.addNode(tree.root(), "projected_payload_owner");
        const auto unrelated = tree.addNode(tree.root(), "unrelated_owner");
        const std::array owners{fixture.consumer, next};
        graph.setOpSemanticIds(fixture.assignment, owners);
        graph.addValueSemanticIds(fixture.output, {&next, 1});
        const auto state = [&](const std::string &name, ::wolvrix::lib::core::SemanticId owner) {
            const auto declaration = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol(name));
            graph.setAttr(declaration, "width", int64_t{8});
            graph.setAttr(declaration, "isSigned", false);
            graph.setOpSemanticIds(declaration, {&owner, 1});
            const auto value = graph.createValue(graph.internSymbol(name + "_read"), 8, false);
            const auto read = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerReadPort,
                                                     graph.internSymbol(name + "_read_op"));
            graph.addResult(read, value);
            graph.setAttr(read, "regSymbol", name);
            graph.setOpSemanticIds(read, {&owner, 1});
            graph.setValueSemanticIds(value, {&owner, 1});
            graph.bindOutputPort(name + "_out", value);
        };
        state("q", current);
        const auto enable = constant(graph, "write_enable", 1, "1'b1", next);
        const auto clock = constant(graph, "write_clock", 1, "1'b1", fixture.producer);
        ::wolvrix::lib::core::ValueId payload = fixture.output, writerEnable = enable, writerClock = clock;
        if (mode == UnrelatedPayload || mode == EnableOnly || mode == ClockOnly)
            payload = constant(graph, "unrelated_payload", 8, "8'h39", next);
        if (mode == EnableOnly || mode == ClockOnly) {
            const auto reduced = graph.createValue(graph.internSymbol("reduced"), 1, false);
            const auto reduce = graph.createOperation(::wolvrix::lib::dialect::grh::op::reduceOr, graph.internSymbol("reduce"));
            graph.addOperand(reduce, fixture.output);
            graph.addResult(reduce, reduced);
            graph.setOpSemanticIds(reduce, {&next, 1});
            graph.setValueSemanticIds(reduced, {&next, 1});
            if (mode == EnableOnly) writerEnable = reduced;
            else writerClock = reduced;
        }
        if (mode == ClosureBudget || mode == CrossOwnerBoundary) {
            const unsigned count = mode == ClosureBudget ? 4096 : 1;
            const auto owner = mode == ClosureBudget ? next : fixture.consumer;
            for (unsigned index = 0; index < count; ++index) {
                const auto value = graph.createValue(graph.internSymbol("payload_" + std::to_string(index)), 8, false);
                const auto forward = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                    graph.internSymbol("payload_op_" + std::to_string(index)));
                graph.addOperand(forward, payload);
                graph.addResult(forward, value);
                graph.setOpSemanticIds(forward, {&owner, 1});
                graph.setValueSemanticIds(value, {&owner, 1});
                payload = value;
            }
        }
        const auto writer = [&](const std::string &name, ::wolvrix::lib::core::SemanticId owner, int64_t order) {
            const auto write = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort,
                graph.internSymbol(name + "_write_" + std::to_string(order)));
            for (const auto operand : {writerEnable, payload, writerClock}) graph.addOperand(write, operand);
            graph.setAttr(write, "regSymbol", name);
            graph.setAttr(write, "writerOrder", order);
            graph.setAttr(write, "eventEdge", std::vector<std::string>{"posedge"});
            graph.setAttr(write, "firrtl.clockOperand", int64_t{2});
            graph.setOpSemanticIds(write, {&owner, 1});
            return write;
        };
        ::wolvrix::lib::core::OperationId write;
        if (mode != HoldOnly) write = writer("q", next, 0);
        if (mode != NoStateRelation) {
            auto context = mode == ExactStateRelation ? write : ::wolvrix::lib::core::OperationId{};
            if (mode == ForeignWriterContext) context = writer("q", unrelated, 1);
            graph.addSemanticBoundaryUse({next, mode == WrongCurrent ? unrelated : current, {}, context,
                std::numeric_limits<uint32_t>::max(), "state_update"});
        }
        if (mode == MultipleStateTargets) {
            state("other_q", unrelated);
            const auto otherWrite = writer("other_q", next, 0);
            graph.addSemanticBoundaryUse({next, unrelated, {}, otherWrite,
                std::numeric_limits<uint32_t>::max(), "state_update"});
        }
        if (mode == AmbiguousSource) {
            graph.addSemanticBoundaryUse({fixture.used, next, fixture.source, fixture.assignment, 0, "data"});
            graph.addSemanticBoundaryUse({fixture.unused, next, fixture.source, fixture.assignment, 0, "data"});
        }
        if (mode == ConflictingSources) {
            graph.addOpSemanticIds(fixture.assignment, {&unrelated, 1});
            graph.addSemanticBoundaryUse({fixture.unused, unrelated, fixture.source,
                fixture.assignment, 0, "data"});
        }
        ::wolvrix::lib::core::SemanticId exterior = 0;
        if (mode == StickyConflictingSources) {
            // A, B, A then a missing real next owner must stay conflicting.
            // A later equal source cannot reset a previous donor conflict.
            const auto first = tree.addNode(tree.root(), "first_donor");
            const auto second = tree.addNode(tree.root(), "second_donor");
            exterior = tree.addNode(tree.root(), "exterior_alias");
            graph.addValueSemanticIds(fixture.source, {&exterior, 1});
            const std::array stickyOwners{fixture.consumer, first, second, next};
            graph.setOpSemanticIds(fixture.assignment, stickyOwners);
            graph.addSemanticBoundaryUse({fixture.unused, first, fixture.source, fixture.assignment, 0, "data"});
            graph.addSemanticBoundaryUse({fixture.used, second, fixture.source, fixture.assignment, 0, "data"});
        }
        const auto nextId = tree.nextNodeId();
        const auto sourceDefinition = graph.valueDef(fixture.source);
        const auto operationCount = graph.operations().size(), valueCount = graph.values().size();
        const bool retire = mode == NamedStateRelation || mode == ExactStateRelation;
        if (!fixture.run() || tree.contains(fixture.unused) == retire ||
            !tree.contains(fixture.used) || !tree.contains(next) ||
            graph.valueDef(fixture.source) != sourceDefinition || tree.nextNodeId() != nextId ||
            graph.opOperands(fixture.assignment).front() != fixture.source ||
            !graph.validateUseLists().empty())
            return fail("next payload coowner proof failed case " + std::to_string(mode));
        if (exterior && !tree.contains(exterior))
            return fail("a conflicting donor set must not fill a missing next owner");
        if (retire) {
            bool changed = true;
            if (graph.operations().size() != operationCount || graph.values().size() != valueCount ||
                !fixture.run(false, &changed) || changed || tree.nextNodeId() != nextId)
                return fail("next payload proof must preserve frozen implementation IDs and be idempotent");
        }
    }
    return 0;
}

int retireDeadStateAlias() {
    enum Case : unsigned {
        NamedDeadWriter, ExactDeadWriter, LiveFamily, LiveHold, WrongCurrent,
        ForeignWriter, MultipleFamilies, NamedIdentityUser, SpecialBinding,
        FormalValue, ZeroBinding, KeepDeclared, OpaqueRelation, MissingSource,
        ActualSource, CurrentReadRole, NoActualWriter,
    };
    for (unsigned mode = NamedDeadWriter; mode <= NoActualWriter; ++mode) {
        SharedAliasFixture fixture("dead_state_alias_" + std::to_string(mode),
                                    mode != MissingSource && mode != ActualSource);
        auto &graph = fixture.graph;
        auto &tree = fixture.tree;
        const auto current = tree.addNode(tree.root(), "current");
        const auto other = tree.addNode(tree.root(), "other");
        const auto state = [&](const std::string &name, ::wolvrix::lib::core::SemanticId owner, bool observable) {
            const auto declaration = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol(name));
            graph.setAttr(declaration, "width", int64_t{8});
            graph.setAttr(declaration, "isSigned", false);
            graph.setOpSemanticIds(declaration, {&owner, 1});
            const auto value = graph.createValue(graph.internSymbol(name + "_value"), 8, false);
            const auto read = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerReadPort,
                graph.internSymbol(name + "_read"));
            graph.addResult(read, value);
            graph.setAttr(read, "regSymbol", name);
            graph.setOpSemanticIds(read, {&owner, 1});
            graph.setValueSemanticIds(value, {&owner, 1});
            if (observable) graph.bindOutputPort(name + "_out", value);
            return std::pair{declaration, value};
        };
        const auto [declaration, currentValue] = state("q", current, mode == LiveFamily || mode == LiveHold);
        const auto enable = constant(graph, "enable", 1, "1'b1", fixture.producer);
        const auto clock = constant(graph, "clock", 1, "1'b1", fixture.producer);
        const auto writer = [&](const std::string &name, ::wolvrix::lib::core::SemanticId owner, int64_t order) {
            const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort,
                graph.internSymbol(name + "_write_" + std::to_string(order)));
            for (const auto operand : {enable, fixture.source, clock}) graph.addOperand(operation, operand);
            graph.setAttr(operation, "regSymbol", name);
            graph.setAttr(operation, "writerOrder", order);
            graph.setAttr(operation, "eventEdge", std::vector<std::string>{"posedge"});
            graph.setAttr(operation, "firrtl.clockOperand", int64_t{2});
            graph.setOpSemanticIds(operation, {&owner, 1});
            return operation;
        };
        ::wolvrix::lib::core::OperationId write;
        if (mode != LiveHold && mode != NoActualWriter) write = writer("q", fixture.unused, 0);
        if (mode == LiveHold) {
            const std::array sourceMembers{fixture.producer, fixture.used};
            graph.setValueSemanticIds(fixture.source, sourceMembers);
            graph.addValueSemanticIds(currentValue, {&fixture.unused, 1});
            graph.addSemanticBoundaryUse({current, fixture.unused, currentValue, {},
                std::numeric_limits<uint32_t>::max(), "data"});
        }
        auto context = mode == ExactDeadWriter ? write : ::wolvrix::lib::core::OperationId{};
        if (mode == ForeignWriter) context = writer("q", other, 1);
        graph.addSemanticBoundaryUse({fixture.unused, mode == WrongCurrent ? other : current, {}, context,
            std::numeric_limits<uint32_t>::max(), "state_update"});
        if (mode == MultipleFamilies) {
            state("other_q", other, false);
            const auto otherWrite = writer("other_q", fixture.unused, 0);
            graph.addSemanticBoundaryUse({fixture.unused, other, {}, otherWrite,
                std::numeric_limits<uint32_t>::max(), "state_update"});
        }
        if (mode == NamedIdentityUser)
            graph.addSemanticBoundaryUse({fixture.unused, fixture.used, fixture.source, {},
                std::numeric_limits<uint32_t>::max(), "data"});
        if (mode == SpecialBinding || mode == ZeroBinding) {
            ::wolvrix::lib::core::SemanticBinding binding;
            binding.semantic = fixture.unused;
            binding.sourceWidth = mode == ZeroBinding ? 0 : 8;
            if (mode == SpecialBinding) {
                binding.role = ::wolvrix::lib::core::SemanticBindingRole::MemoryReadAddress;
                binding.value = fixture.source;
            }
            graph.addSemanticBinding(binding);
        }
        if (mode == FormalValue) graph.bindOutputPort("formal_rhs", fixture.source);
        if (mode == OpaqueRelation)
            graph.addSemanticBoundaryUse({fixture.unused, fixture.consumer, {}, {},
                std::numeric_limits<uint32_t>::max(), "external_binding"});
        if (mode == ActualSource)
            graph.addSemanticBoundaryUse({fixture.unused, fixture.consumer, fixture.source,
                fixture.assignment, 0, "data"});
        if (mode == CurrentReadRole)
            graph.addOpSemanticIds(graph.valueDef(currentValue), {&fixture.unused, 1});
        const auto nextId = tree.nextNodeId();
        const auto sourceDefinition = graph.valueDef(fixture.source);
        const bool retire = mode == NamedDeadWriter || mode == ExactDeadWriter;
        if (!fixture.run(mode == KeepDeclared) || tree.contains(fixture.unused) == retire ||
            graph.valueDef(fixture.source) != sourceDefinition ||
            graph.opOperands(fixture.assignment).front() != fixture.source || tree.nextNodeId() != nextId ||
            !graph.validateUseLists().empty())
            return fail("dead state alias proof failed case " + std::to_string(mode));
        if (retire) {
            const auto operations = graph.operations();
            if (tree.contains(current) || std::find(operations.begin(), operations.end(), declaration) != operations.end() ||
                std::find(operations.begin(), operations.end(), write) != operations.end())
                return fail("dead state alias retirement must leave the dead family eliminated");
            bool changed = true;
            if (!fixture.run(false, &changed) || changed || tree.nextNodeId() != nextId)
                return fail("dead state alias retirement must preserve frozen IDs and be idempotent");
        }
    }
    return 0;
}

} // namespace

int main() {
    if (retireUnusedIdentity() || preserveUnknownSources() || preserveNamedChain() ||
        preserveNativeSourceSets() || retireCoveredNamedFallback() ||
        preserveProtectedIdentities() || retireUndemandedOperandIdentity() || preserveLiveClockIdentity() ||
        proveNextPayloadCoowner() || retireDeadStateAlias())
        return 1;
    return 0;
}
