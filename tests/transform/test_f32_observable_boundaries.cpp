#include "transform/pass_factory.hpp"
#include "transform/semantic_exchange.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "core/transform.hpp"
#include "transform/verify.hpp"
#include "grhsim_oracle.hpp"

#include <algorithm>
#include <array>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>

namespace {
using namespace wolvrix::lib::core;
namespace transform = wolvrix::lib::transform;
namespace sim = transform::grhsim;

void require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

// The behavioral model uses two ordinary words. SVInt only formats these
// independently computed words in the oracle's public observation format.
std::string text(int32_t width, uint64_t low, uint64_t high = 0)
{
    if (width <= 64)
        return slang::SVInt(width, low, false).toString(slang::LiteralBase::Hex, true, width);
    std::ostringstream literal;
    literal << "128'h" << std::hex << high << std::setfill('0') << std::setw(16) << low;
    return slang::SVInt::fromString(literal.str()).toString(slang::LiteralBase::Hex, true, width);
}

struct Sample {
    uint64_t high, low, clock, reset, enable, callEnable, taskEnable, tag;
    std::map<std::string, uint64_t> inputs() const
    {
        return {{"high", high}, {"low", low}, {"clock_bus", clock}, {"reset_bus", reset},
            {"enable_bus", enable}, {"call_enable_bus", callEnable},
            {"task_enable_bus", taskEnable}, {"tag", tag}};
    }
};

std::vector<Sample> samples()
{
    std::vector<Sample> result{
        {0x8000000000000000ULL, 0x10, 0, 0x80, 0x80, 0x80, 0x80, 0x81},
        {0x8000000000000001ULL, 0x11, 0x80, 0x80, 0x80, 0x80, 0x80, 0x82},
        {0xffff000000000001ULL, 0x22, 0x80, 0x80, 0x80, 0, 0x80, 0x83},
        {0x1111000000000001ULL, 0x33, 0, 0x80, 0x80, 0, 0x80, 0x84},
        {0x2222000000000001ULL, 0x44, 0, 0, 0, 0x80, 0x80, 0x85},
        {0x3333000000000001ULL, 0x55, 0x80, 0, 0, 0x80, 0, 0x86},
        {0x4444000000000001ULL, 0x66, 0x80, 0x80, 0x80, 0x80, 0x80, 0x87},
        {0x5555000000000001ULL, 0x77, 0, 0x80, 0x80, 0x80, 0x80, 0x88},
        // Both events fire together; each observer must execute once.
        {0x6666000000000001ULL, 0x88, 0x80, 0, 0, 0x80, 0x80, 0x89},
        {0x7777000000000001ULL, 0x99, 0, 0x80, 0, 0, 0, 0x8a},
        {0x8888000000000001ULL, 0xaa, 0x80, 0x80, 0, 0x80, 0x80, 0x8b},
        {0x9999000000000001ULL, 0xbb, 0, 0x80, 0x80, 0x80, 0x80, 0x8c},
        {0xaaaa000000000001ULL, 0xcc, 0x80, 0x80, 0x80, 0x80, 0x80, 0x8d},
    };
    for (uint64_t step = 0; step < 128; ++step)
        result.push_back({0x8000000000000000ULL ^ (step * 0x102030405ULL),
            0xf000000000000000ULL ^ (step * 137 + 19),
            step % 2 ? 0x80u : 0u, step % 7 ? 0x80u : 0u,
            step % 3 ? 0x80u : 0u, step % 5 ? 0x80u : 0u,
            step % 11 ? 0x80u : 0u, (step * 29 + 0x80) & 0xff});
    return result;
}

struct Fixture {
    Design design;
    Graph& graph = design.createGraph("top");
    ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
    bool annotated;
    std::map<std::string, SemanticId> nodes;
    ValueId narrowData, effectData, formalData, payload, clock, reset, update;
    OperationId writer, state, call, task;

    explicit Fixture(bool semantic) : annotated(semantic)
    {
        design.markAsTop("top");
        const auto high = input("high", 64), low = input("low", 64);
        const auto clockBus = input("clock_bus", 8), resetBus = input("reset_bus", 8);
        const auto enableBus = input("enable_bus", 8), callBus = input("call_enable_bus", 8);
        const auto taskBus = input("task_enable_bus", 8), tag = input("tag", 8);
        clock = compute("clock", ::wolvrix::lib::dialect::grh::op::reduceOr, 1, {clockBus});
        reset = compute("reset", ::wolvrix::lib::dialect::grh::op::reduceOr, 1, {resetBus});
        const auto enable = compute("enable", ::wolvrix::lib::dialect::grh::op::reduceOr, 1, {enableBus});
        const auto callEnable = compute("call_enable", ::wolvrix::lib::dialect::grh::op::reduceOr, 1, {callBus});
        const auto taskEnable = compute("task_enable", ::wolvrix::lib::dialect::grh::op::reduceOr, 1, {taskBus});
        const auto raw = compute("raw", ::wolvrix::lib::dialect::grh::op::concat, 128, {high, low});
        const auto bias = constant("bias", "128'h9abcdef0123456780123456789abcdef");
        effectData = compute("effect_data", ::wolvrix::lib::dialect::grh::op::bitXor, 128, {raw, bias});
        const auto taskData = compute("task_data", ::wolvrix::lib::dialect::grh::op::bitOr, 128, {raw, bias});
        const auto taskOther = compute("task_other", ::wolvrix::lib::dialect::grh::op::bitAnd, 128, {raw, bias});
        formalData = compute("formal_data", ::wolvrix::lib::dialect::grh::op::bitNot, 128, {raw});
        narrowData = compute("narrow_data", ::wolvrix::lib::dialect::grh::op::bitXor, 128,
            {raw, constant("five", "128'h5")});
        slice("narrow_low", narrowData, 3);
        slice("effect_low", effectData, 3);
        slice("task_low", taskData, 3);
        slice("task_other_low", taskOther, 3);
        slice("formal_low", formalData, 3);
        // A formal output port is itself a complete packed-value observer.
        graph.bindOutputPort("formal", formalData);

        const auto resetActive = compute("reset_active", ::wolvrix::lib::dialect::grh::op::logicNot, 1, {reset});
        update = compute("update", ::wolvrix::lib::dialect::grh::op::bitOr, 1, {enable, resetActive});
        payload = compute("payload", ::wolvrix::lib::dialect::grh::op::mux, 128,
            {reset, narrowData, constant("zero", "128'h0")});
        state = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("state"));
        ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, state, type(128));
        ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, state, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "128'h5"}});
        const auto current = compute("current", ::wolvrix::lib::dialect::grh::op::registerReadPort, 128, {});
        graph.setAttr(graph.valueDef(current), "regSymbol", std::string("state"));
        bind("current", SemanticBindingRole::RegisterCurrent, current, graph.valueDef(current), 128);
        slice("state_low", current, 3);
        writer = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort, graph.internSymbol("writer"));
        for (const auto value : {update, payload, clock, reset}) graph.addOperand(writer, value);
        graph.setAttr(writer, "regSymbol", std::string("state"));
        graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge", "negedge"});
        writerOrder.assign(graph, writer, "state");
        own("next", writer, {});
        bind("next", SemanticBindingRole::RegisterNext, payload, writer, 128);
        bind("next", SemanticBindingRole::Clock, clock, writer, 1);
        bind("next", SemanticBindingRole::Reset, reset, writer, 1);
        boundaries("next", writer, {"dependency", "dependency", "clock", "reset"});
        if (annotated) graph.addSemanticBoundaryUse({nodes.at("next"), nodes.at("current"), {}, {},
            std::numeric_limits<uint32_t>::max(), "state_update"});

        const auto imported = graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport, graph.internSymbol("dpi"));
        graph.setAttr(imported, "argsName", std::vector<std::string>{"wide", "tag"});
        graph.setAttr(imported, "argsDirection", std::vector<std::string>{"input", "input"});
        graph.setAttr(imported, "argsWidth", std::vector<int64_t>{128, 8});
        graph.setAttr(imported, "argsSigned", std::vector<bool>{false, false});
        graph.setAttr(imported, "argsType", std::vector<std::string>{"logic", "logic"});
        graph.setAttr(imported, "hasReturn", true);
        graph.setAttr(imported, "returnWidth", int64_t{8});
        graph.setAttr(imported, "returnSigned", false);
        graph.setAttr(imported, "returnType", std::string("logic"));
        const auto result = compute("dpi_result", ::wolvrix::lib::dialect::grh::op::dpicCall, 8, {callEnable, effectData, tag, clock});
        call = graph.valueDef(result);
        graph.setAttr(call, "targetImportSymbol", std::string("dpi"));
        graph.setAttr(call, "eventEdge", std::vector<std::string>{"posedge"});
        graph.setAttr(call, "hasReturn", true);
        graph.bindOutputPort("dpi_result", result);
        bind("dpi_result", SemanticBindingRole::Effect, {}, call, 0);
        bind("dpi_result", SemanticBindingRole::Clock, clock, call, 1);
        boundaries("dpi_result", call, {"dependency", "data", "data", "clock"});
        task = graph.createOperation(::wolvrix::lib::dialect::grh::op::systemTask, graph.internSymbol("display"));
        for (const auto value : {taskEnable, taskData, taskOther, reset}) graph.addOperand(task, value);
        graph.setAttr(task, "name", std::string("display"));
        graph.setAttr(task, "hasReturn", false);
        graph.setAttr(task, "eventEdge", std::vector<std::string>{"negedge"});
        own("display", task, {});
        bind("display", SemanticBindingRole::Effect, {}, task, 0);
        bind("display", SemanticBindingRole::Reset, reset, task, 1);
        boundaries("display", task, {"dependency", "data", "data", "reset"});
    }

    static LogicalType type(int32_t width)
    {
        return {ValueType::Logic, width, false, LogicDomain::FourState, {}};
    }
    void own(const std::string& name, OperationId operation, ValueId value)
    {
        if (!annotated) return;
        auto& tree = graph.getOrCreateSemanticTree("observable-boundaries", "test", "top");
        nodes.emplace(name, graph.addSemanticNode({0, tree.root(), name,
            operation ? std::vector<OperationId>{operation} : std::vector<OperationId>{},
            value ? std::vector<ValueId>{value} : std::vector<ValueId>{}}));
    }
    void bind(const std::string& name, SemanticBindingRole role, ValueId value, OperationId operation, int32_t width)
    {
        if (!annotated) return;
        SemanticBinding binding;
        binding.semantic = nodes.at(name);
        binding.role = role;
        binding.value = value;
        binding.operation = operation;
        binding.sourceWidth = width;
        graph.addSemanticBinding(binding);
    }
    void boundaries(const std::string& target, OperationId operation, std::initializer_list<const char*> kinds = {})
    {
        if (!annotated) return;
        const auto args = graph.opOperands(operation);
        for (uint32_t slot = 0; slot < args.size(); ++slot) {
            const auto kind = slot < kinds.size() ? *(kinds.begin() + slot) : "dependency";
            for (const auto source : graph.valueSemanticIds(args[slot]))
                graph.addSemanticBoundaryUse({source, nodes.at(target), args[slot], operation, slot, kind});
        }
    }
    ValueId input(const std::string& name, int32_t width)
    {
        const auto value = graph.createValue(graph.internSymbol(name), type(width));
        graph.bindInputPort(name, value);
        own(name, {}, value);
        bind(name, SemanticBindingRole::Value, value, {}, width);
        return value;
    }
    ValueId compute(const std::string& name, OperationKind kind, int32_t width,
                    std::initializer_list<ValueId> operands)
    {
        const auto operation = graph.createOperation(kind, graph.internSymbol(name + "_op"));
        const auto value = graph.createValue(graph.internSymbol(name), type(width));
        for (const auto input : operands) graph.addOperand(operation, input);
        graph.addResult(operation, value);
        own(name, operation, value);
        bind(name, SemanticBindingRole::Value, value, operation, width);
        // Calls get their precise data/event kinds after their attrs exist.
        if (kind != ::wolvrix::lib::dialect::grh::op::dpicCall) boundaries(name, operation);
        return value;
    }
    ValueId constant(const std::string& name, const std::string& literal)
    {
        const auto bits = slang::SVInt::fromString(literal);
        const auto value = compute(name, ::wolvrix::lib::dialect::grh::op::constant, bits.getBitWidth(), {});
        graph.setAttr(graph.valueDef(value), "constValue", literal);
        return value;
    }
    void slice(const std::string& name, ValueId source, int32_t width)
    {
        const auto value = compute(name, ::wolvrix::lib::dialect::grh::op::sliceStatic, width, {source});
        graph.setAttr(graph.valueDef(value), "sliceStart", int64_t{0});
        graph.setAttr(graph.valueDef(value), "sliceEnd", int64_t{width - 1});
        graph.bindOutputPort(name, value);
    }

    void run(const std::string& passName)
    {
        ::wolvrix::lib::core::PassManager manager;
        manager.options().keepDeclaredSymbols = false;
        if (!passName.empty()) {
            std::string error;
            auto pass = transform::makePass(passName, {}, error);
            require(bool(pass), error);
            manager.addPass(std::move(pass));
        }
        manager.addPass(std::make_unique<transform::GrhVerifyPass>());
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success)
            for (const auto& message : diagnostics.messages()) std::cerr << message.message << '\n';
        require(result.success, "pass/verify failed: " + passName);
        require(graph.validateSemanticTree().empty() && graph.validateUseLists().empty(),
            "invalid semantic tree or physical uses after " + passName);
    }
};

void checkNativeBoundaries(const Fixture& f, uint32_t stage)
{
    const auto& graph = f.graph;
    require(graph.valueWidth(graph.opOperands(f.call)[1]) == 128 &&
            graph.valueWidth(graph.opOperands(f.task)[1]) == 128 &&
            graph.valueWidth(graph.opOperands(f.task)[2]) == 128 &&
            graph.valueWidth(graph.outputPortValue("formal")) == 128,
        "full-width external/formal observer was truncated");
    require(graph.valueWidth(f.clock) == 1 && graph.valueWidth(f.reset) == 1,
        "event/control endpoint changed width");
    for (const auto name : {"clock_bus", "reset_bus", "enable_bus", "call_enable_bus", "task_enable_bus", "tag"})
        require(graph.valueWidth(graph.inputPortValue(name)) == 8, "control or ABI input was narrowed");
    require(graph.valueWidth(f.narrowData) == (stage < 2 ? 128 : 3) &&
            ::wolvrix::lib::dialect::grh::stateLogicalType(graph, f.state).width == (stage < 2 ? 128 : 3),
        "low-only cone/state did not retain the expected F32 narrowing");
    if (!f.annotated) return;
    const auto nextBindings = graph.semanticBindingsForNode(f.nodes.at("next"));
    require(std::count_if(nextBindings.begin(), nextBindings.end(), [&](const auto& binding) {
        return binding.role == SemanticBindingRole::RegisterNext && binding.operation == f.writer &&
            binding.value == graph.opOperands(f.writer)[1] && binding.sourceWidth == 128 &&
            binding.sourceBitOffset == 0 && binding.sourceBitWidth == (stage < 2 ? -1 : 3);
    }) == 1, "sampled writer endpoint lost its original source width or retained interval");
    const std::array targets{f.nodes.at("next"), f.nodes.at("dpi_result"), f.nodes.at("display")};
    const auto connections = ::wolvrix::lib::transform::semanticConnections(graph, targets);
    require(connections.complete, "observable target connections have unresolved native references");
    for (const auto [operation, target, names, kinds] : {
        std::tuple{f.writer, std::string("next"), std::array{"update", "payload", "clock", "reset"},
            std::array{"dependency", "dependency", "clock", "reset"}},
        std::tuple{f.call, std::string("dpi_result"), std::array{"call_enable", "effect_data", "tag", "clock"},
            std::array{"dependency", "data", "data", "clock"}},
        std::tuple{f.task, std::string("display"), std::array{"task_enable", "task_data", "task_other", "reset"},
            std::array{"dependency", "data", "data", "reset"}}}) {
        std::set<uint32_t> found;
        for (const auto& use : graph.semanticBoundaryUsesForNode(f.nodes.at(target))) {
            if (use.target != f.nodes.at(target) || use.user != operation) continue;
            require(use.operandIndex < 4 && use.value == graph.opOperands(operation)[use.operandIndex] &&
                    use.source == f.nodes.at(names[use.operandIndex]) && use.kind == kinds[use.operandIndex],
                "observable source/op/slot boundary drifted");
            require(found.insert(use.operandIndex).second, "observable operand boundary duplicated");
            require(std::any_of(connections.connections.begin(), connections.connections.end(), [&](const auto& row) {
                // Public connections normalize native data/clock/reset roles.
                return row.source == use.source && row.target == use.target && row.kind == "dependency";
            }), "public connections lost an observable operand source");
        }
        require(found.size() == 4, "observable operation lost an exact operand boundary");
    }
    for (const auto [target, role, value, operation] : {
        std::tuple{std::string("next"), SemanticBindingRole::Clock, f.clock, f.writer},
        std::tuple{std::string("next"), SemanticBindingRole::Reset, f.reset, f.writer},
        std::tuple{std::string("dpi_result"), SemanticBindingRole::Clock, f.clock, f.call},
        std::tuple{std::string("display"), SemanticBindingRole::Reset, f.reset, f.task}}) {
        const auto bindings = graph.semanticBindingsForNode(f.nodes.at(target));
        require(std::count_if(bindings.begin(), bindings.end(), [&](const auto& binding) {
            return binding.role == role && binding.operation == operation && binding.value == value &&
                binding.sourceWidth == 1 && binding.sourceBitOffset == 0 && binding.sourceBitWidth == -1;
        }) == 1, "clock/reset binding changed its exact source endpoint");
    }
}

void checkBehavior(const Fixture& f)
{
    grhsim_test::Oracle oracle(f.graph, {"state_low"});
    bool previousClock = false, previousReset = false;
    uint64_t state = 5, returned = 0;
    std::size_t sampleIndex = 0;
    for (const auto& sample : samples()) {
        const bool clock = sample.clock != 0, reset = sample.reset != 0;
        const bool rising = !previousClock && clock, fallingReset = previousReset && !reset;
        const auto effectLow = sample.low ^ 0x0123456789abcdefULL;
        const auto effectHigh = sample.high ^ 0x9abcdef012345678ULL;
        std::vector<std::string> effects;
        if (rising && sample.callEnable) {
            effects.push_back("dpi_result_op:" + text(128, effectLow, effectHigh) + "," + text(8, sample.tag) + ",");
            returned = ((uint64_t{17} * 131 + effectLow) * 131 + sample.tag) & 0xff;
        }
        if (fallingReset && sample.taskEnable)
            effects.push_back("display:" +
                text(128, sample.low | 0x0123456789abcdefULL, sample.high | 0x9abcdef012345678ULL) + "," +
                text(128, sample.low & 0x0123456789abcdefULL, sample.high & 0x9abcdef012345678ULL) + ",");
        if ((rising || fallingReset) && (sample.enable || !reset))
            state = reset ? (sample.low ^ 5) & 7 : 0;
        const std::map<std::string, std::string> outputs{
            {"narrow_low", text(3, (sample.low ^ 5) & 7)}, {"effect_low", text(3, effectLow & 7)},
            {"task_low", text(3, (sample.low | 0x0123456789abcdefULL) & 7)},
            {"task_other_low", text(3, (sample.low & 0x0123456789abcdefULL) & 7)},
            {"formal_low", text(3, ~sample.low & 7)}, {"formal", text(128, ~sample.low, ~sample.high)},
            {"state_low", text(3, state)}, {"dpi_result", text(8, returned)}};
        const auto observed = oracle.eval(sample.inputs());
        const auto context = " at sample " + std::to_string(sampleIndex++);
        require(observed.outputs == outputs, "independent output/event model disagrees" + context);
        require(observed.effects == effects, "independent call order/count/full arguments disagree" + context);
        require(observed.states == std::map<std::string, std::string>{{"state_low", text(3, state)}},
            "independent state model disagrees" + context);
        require(!observed.rounds.empty(), "missing state convergence observations" + context);
        for (const auto& round : observed.rounds)
            require(round == observed.states, "projected convergence changed a logical event result" + context);
        previousClock = clock;
        previousReset = reset;
    }
}

void pipeline(bool annotated)
{
    Fixture fixture(annotated);
    uint32_t stage = 0;
    for (const std::string pass : {"", "expr-opt", "used-bits", "split-nodes", "dead-code-elim"}) {
        fixture.run(pass);
        try {
            checkNativeBoundaries(fixture, stage);
            checkBehavior(fixture);
        } catch (const std::exception& error) {
            throw std::runtime_error(std::string(annotated ? "tree" : "plain") + " P" +
                std::to_string(stage) + ": " + error.what());
        }
        ++stage;
    }
}
} // namespace

int main()
{
    try { pipeline(false); pipeline(true); return 0; }
    catch (const std::exception& error) {
        std::cerr << "[f32-observable-boundaries] " << error.what() << '\n';
        return 1;
    }
}
