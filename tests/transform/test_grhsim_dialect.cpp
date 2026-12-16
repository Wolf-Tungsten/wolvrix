#include "core/store.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim/validation.hpp"
#include "transform/verify.hpp"

#include <iostream>
#include <stdexcept>

namespace grhsim = wolvrix::lib::dialect::grhsim;
namespace sim = wolvrix::lib::transform::grhsim;
namespace transform = wolvrix::lib::transform;

namespace {
void require(bool condition, std::string_view message)
{
    if (!condition) throw std::runtime_error(std::string(message));
}

void testRegisteredNames()
{
    struct RegisteredName {
        ::wolvrix::lib::core::OperationKind kind;
        std::string_view name;
    };
    constexpr RegisteredName names[]{
        {::wolvrix::lib::dialect::grh::op::constant, "grh.constant"},
        {::wolvrix::lib::dialect::grh::op::add, "grh.add"},
        {::wolvrix::lib::dialect::grh::op::sub, "grh.sub"},
        {::wolvrix::lib::dialect::grh::op::mul, "grh.mul"},
        {::wolvrix::lib::dialect::grh::op::div, "grh.div"},
        {::wolvrix::lib::dialect::grh::op::mod, "grh.mod"},
        {::wolvrix::lib::dialect::grh::op::eq, "grh.eq"},
        {::wolvrix::lib::dialect::grh::op::ne, "grh.ne"},
        {::wolvrix::lib::dialect::grh::op::caseEq, "grh.caseEq"},
        {::wolvrix::lib::dialect::grh::op::caseNe, "grh.caseNe"},
        {::wolvrix::lib::dialect::grh::op::wildcardEq, "grh.wildcardEq"},
        {::wolvrix::lib::dialect::grh::op::wildcardNe, "grh.wildcardNe"},
        {::wolvrix::lib::dialect::grh::op::lt, "grh.lt"},
        {::wolvrix::lib::dialect::grh::op::le, "grh.le"},
        {::wolvrix::lib::dialect::grh::op::gt, "grh.gt"},
        {::wolvrix::lib::dialect::grh::op::ge, "grh.ge"},
        {::wolvrix::lib::dialect::grh::op::bitAnd, "grh.bitAnd"},
        {::wolvrix::lib::dialect::grh::op::bitOr, "grh.bitOr"},
        {::wolvrix::lib::dialect::grh::op::bitXor, "grh.bitXor"},
        {::wolvrix::lib::dialect::grh::op::bitXnor, "grh.bitXnor"},
        {::wolvrix::lib::dialect::grh::op::bitNot, "grh.bitNot"},
        {::wolvrix::lib::dialect::grh::op::logicAnd, "grh.logicAnd"},
        {::wolvrix::lib::dialect::grh::op::logicOr, "grh.logicOr"},
        {::wolvrix::lib::dialect::grh::op::logicNot, "grh.logicNot"},
        {::wolvrix::lib::dialect::grh::op::reduceAnd, "grh.reduceAnd"},
        {::wolvrix::lib::dialect::grh::op::reduceOr, "grh.reduceOr"},
        {::wolvrix::lib::dialect::grh::op::reduceXor, "grh.reduceXor"},
        {::wolvrix::lib::dialect::grh::op::reduceNor, "grh.reduceNor"},
        {::wolvrix::lib::dialect::grh::op::reduceNand, "grh.reduceNand"},
        {::wolvrix::lib::dialect::grh::op::reduceXnor, "grh.reduceXnor"},
        {::wolvrix::lib::dialect::grh::op::shl, "grh.shl"},
        {::wolvrix::lib::dialect::grh::op::lShr, "grh.lShr"},
        {::wolvrix::lib::dialect::grh::op::aShr, "grh.aShr"},
        {::wolvrix::lib::dialect::grh::op::mux, "grh.mux"},
        {::wolvrix::lib::dialect::grh::op::assign, "grh.assign"},
        {::wolvrix::lib::dialect::grh::op::concat, "grh.concat"},
        {::wolvrix::lib::dialect::grh::op::arrayCreate, "grh.arrayCreate"},
        {::wolvrix::lib::dialect::grh::op::replicate, "grh.replicate"},
        {::wolvrix::lib::dialect::grh::op::sliceStatic, "grh.sliceStatic"},
        {::wolvrix::lib::dialect::grh::op::sliceDynamic, "grh.sliceDynamic"},
        {::wolvrix::lib::dialect::grh::op::sliceArray, "grh.sliceArray"},
        {::wolvrix::lib::dialect::grh::op::latch, "grh.latch"},
        {::wolvrix::lib::dialect::grh::op::latchReadPort, "grh.latchReadPort"},
        {::wolvrix::lib::dialect::grh::op::latchWritePort, "grh.latchWritePort"},
        {::wolvrix::lib::dialect::grh::op::registerDecl, "grh.registerDecl"},
        {::wolvrix::lib::dialect::grh::op::registerReadPort, "grh.registerReadPort"},
        {::wolvrix::lib::dialect::grh::op::registerReadArrayPort, "grh.registerReadArrayPort"},
        {::wolvrix::lib::dialect::grh::op::registerWritePort, "grh.registerWritePort"},
        {::wolvrix::lib::dialect::grh::op::registerWriteMaskPort, "grh.registerWriteMaskPort"},
        {::wolvrix::lib::dialect::grh::op::registerWriteArrayPort, "grh.registerWriteArrayPort"},
        {::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort, "grh.registerWriteArrayMaskPort"},
        {::wolvrix::lib::dialect::grh::op::registerFillPort, "grh.registerFillPort"},
        {::wolvrix::lib::dialect::grh::op::instance, "grh.instance"},
        {::wolvrix::lib::dialect::grh::op::blackbox, "grh.blackbox"},
        {::wolvrix::lib::dialect::grh::op::systemFunction, "grh.systemFunction"},
        {::wolvrix::lib::dialect::grh::op::systemTask, "grh.systemTask"},
        {::wolvrix::lib::dialect::grh::op::dpicImport, "grh.dpicImport"},
        {::wolvrix::lib::dialect::grh::op::dpicCall, "grh.dpicCall"},
        {::wolvrix::lib::dialect::grh::op::xmrRead, "grh.xmrRead"},
        {::wolvrix::lib::dialect::grh::op::xmrWrite, "grh.xmrWrite"},
        {::wolvrix::lib::dialect::grh::op::combArrayUpdate, "grh.combArrayUpdate"},
        {grhsim::op::edgeDetect, "grhsim.edgeDetect"},
        {grhsim::op::registerWritePort, "grhsim.registerWritePort"},
        {grhsim::op::registerWriteMaskPort, "grhsim.registerWriteMaskPort"},
        {grhsim::op::registerWriteArrayPort, "grhsim.registerWriteArrayPort"},
        {grhsim::op::registerWriteArrayMaskPort, "grhsim.registerWriteArrayMaskPort"},
        {grhsim::op::registerFillPort, "grhsim.registerFillPort"},
        {grhsim::op::latchWritePort, "grhsim.latchWritePort"},
        {grhsim::op::systemTask, "grhsim.systemTask"},
        {grhsim::op::systemFunction, "grhsim.systemFunction"},
        {grhsim::op::dpicCall, "grhsim.dpicCall"},
    };
    for (const auto& [kind, name] : names) {
        require(::wolvrix::lib::core::toString(kind) == name, "Wrong registered name for " + std::string(name));
        require(::wolvrix::lib::core::parseOperationKind(name) == kind, "Wrong registered kind for " + std::string(name));
    }
    for (const std::string_view removed : {
             "grhsim.write", "grhsim.writeMask", "grhsim.writeArray", "grhsim.writeArrayMask",
             "grhsim.fill", "grhsim.latchWrite", "grhsim.dpiCall", "grhsim.bitSelect",
             "grhsim.prioritySelect", "grhsim.historyWrite", "grhsim.cpu.maskedOr", "grhsim.xmrWrite"}) {
        require(!::wolvrix::lib::core::parseOperationKind(removed),
                "Unexpected registered name " + std::string(removed));
    }
}

bool verifies(::wolvrix::lib::core::Design& design)
{
    ::wolvrix::lib::core::PassManager manager;
    manager.addPass(std::make_unique<transform::GrhVerifyPass>());
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    return manager.run(design, diagnostics).success;
}

::wolvrix::lib::core::ValueId constant(::wolvrix::lib::core::Graph& graph, const ::wolvrix::lib::core::LogicalType& type, std::string literal)
{
    const auto value = graph.createValue(type);
    const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant);
    graph.addResult(op, value);
    graph.setAttr(op, "constValue", std::move(literal));
    return value;
}

::wolvrix::lib::core::ValueId detector(::wolvrix::lib::core::Graph& graph, ::wolvrix::lib::core::ValueId input)
{
    const auto value = graph.createValue({::wolvrix::lib::core::ValueType::Logic, 1, false, ::wolvrix::lib::core::LogicDomain::TwoState, {}});
    const auto op = graph.createOperation(grhsim::op::edgeDetect);
    graph.addOperand(op, input);
    graph.addResult(op, value);
    graph.setAttr(op, "edge", std::string("posedge"));
    graph.setAttr(op, "prevInit", std::string("1'h0"));
    graph.setAttr(op, "sampleScope", std::string("event-round"));
    graph.setAttr(op, "historyUpdate", std::string("unconditional"));
    return value;
}

void testContractsAndCheckpoint()
{
    ::wolvrix::lib::core::Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const ::wolvrix::lib::core::LogicalType bit{::wolvrix::lib::core::ValueType::Logic, 1, false, ::wolvrix::lib::core::LogicDomain::TwoState, {}};
    const ::wolvrix::lib::core::LogicalType byte{::wolvrix::lib::core::ValueType::Logic, 8, false, ::wolvrix::lib::core::LogicDomain::TwoState, {}};
    auto memory = byte;
    memory.width = 16;
    memory.shape = {2};
    const auto state = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("memory"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, state, memory);
    const ::wolvrix::lib::dialect::grh::InitSpec init{{::wolvrix::lib::dialect::grh::InitKind::Fill, "8'h00"},
                            {::wolvrix::lib::dialect::grh::InitKind::Fill, "8'haa", {}, {}, 1, 1},
                            {::wolvrix::lib::dialect::grh::InitKind::Fill, "8'hff", {}, {}, 0, 0}};
    ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, state, init);
    require(::wolvrix::lib::dialect::grh::stateInitSpec(graph, state) == init, "typed InitSpec lost order/ranges");
    const auto clk = graph.createValue(graph.internSymbol("clk"), bit);
    graph.bindInputPort("clk", clk);
    const auto fire = detector(graph, clk);
    const auto one = constant(graph, bit, "1'h1");
    const auto data = constant(graph, byte, "8'h42");
    const auto index = constant(graph, bit, "1'h0");
    const auto write = graph.createOperation(grhsim::op::registerWriteArrayPort);
    for (const auto operand : {fire, one, index, data}) graph.addOperand(write, operand);
    graph.setAttr(write, "regSymbol", std::string("memory"));
    graph.setAttr(write, "writerOrder", int64_t{0});
    const auto task = graph.createOperation(grhsim::op::systemTask);
    for (const auto operand : {fire, one, data}) graph.addOperand(task, operand);
    graph.setAttr(task, "name", std::string("display"));
    graph.setAttr(task, "procKind", std::string("always_ff"));
    graph.setAttr(task, "hasTiming", true);
    graph.setAttr(task, "eventDriven", true);
    const auto function = graph.createOperation(grhsim::op::systemFunction);
    const auto random = graph.createValue({::wolvrix::lib::core::ValueType::Logic, 32, true, ::wolvrix::lib::core::LogicDomain::TwoState, {}});
    graph.addResult(function, random);
    graph.bindOutputPort("random", random);
    graph.setAttr(function, "name", std::string("random"));
    graph.setAttr(function, "effect", std::string("sample"));
    graph.setAttr(function, "sampleId", std::string("sample/random"));
    graph.setAttr(function, "sampleScope", std::string("eval"));
    graph.setMetadata("grhsim.logicDomain", std::string("2state"));
    require(verifies(design), "legal dialect graph failed verification");
    require(!::wolvrix::lib::core::canCseOperation(graph, function) && !::wolvrix::lib::core::canCloneOperation(graph, function),
            "random treated as pure");
    require(!::wolvrix::lib::core::canCseOperation(graph, graph.valueDef(fire)), "edge history treated as pure CSE");
    graph.replaceOperand(write, 0, clk);
    require(!verifies(design), "raw clock accepted in the fire position");
    graph.replaceOperand(write, 0, fire);
    graph.setAttr(write, "eventEdge", std::vector<std::string>{"posedge"});
    require(verifies(design) && !sim::verifyGraph(graph).empty(),
            "raw event annotation did not stay a simulation workflow constraint");
    graph.eraseAttr(write, "eventEdge");
    graph.setAttr(write, sim::kPartition, std::vector<std::string>{"general"});
    require(verifies(design) && !sim::verifyGraph(graph).empty(),
            "partition placement did not stay a simulation workflow constraint");
    graph.eraseAttr(write, sim::kPartition);
    require(verifies(design) && sim::verifyGraph(graph).empty(), "failed to restore valid graph");

    for (const auto mode : {wolvrix::lib::core::JsonPrintMode::Compact,
                            wolvrix::lib::core::JsonPrintMode::PrettyCompact})
    {
        wolvrix::lib::core::StoreJson serializer;
        wolvrix::lib::core::StoreOptions options;
        options.jsonMode = mode;
        const auto json = serializer.storeToString(design, options);
        require(json.has_value(), "dialect checkpoint store failed");
        auto loaded = ::wolvrix::lib::core::Design::fromJsonString(*json);
        require(verifies(loaded), "dialect checkpoint verify failed");
        auto& restored = *loaded.findGraph("top");
        require(::wolvrix::lib::dialect::grh::stateInitSpec(restored, restored.findOperation("memory")) == init,
                "checkpoint lost typed initialization");
        require(sim::simulationStage(restored) == "converted" && !restored.metadata("grhsim.stage"),
                "checkpoint did not restore the execution configuration");
        for (const auto name : {"unregistered.write", "kConstant", "kRegister", "kBitSelect",
                                "grhsim.edge-detect", "grhsim.system-task", "grhsim.system-function",
                                "grhsim.dpi-call", "grhsim.history-write"}) {
            auto invalid = *json;
            constexpr std::string_view originalName = "grhsim.registerWriteArrayPort";
            const auto kind = invalid.find(originalName);
            require(kind != std::string::npos, "checkpoint is missing the array writer");
            invalid.replace(kind, originalName.size(), name);
            bool rejected = false;
            try {
                ::wolvrix::lib::core::Design::fromJsonString(invalid);
            } catch (const std::runtime_error& error) {
                rejected = std::string_view(error.what()) == "Unknown operation kind: " + std::string(name);
            }
            require(rejected, "Expected unknown operation kind for " + std::string(name));
        }
    }
}

void testDpiContract()
{
    ::wolvrix::lib::core::Design design;
    auto& graph = design.createGraph("top");
    const ::wolvrix::lib::core::LogicalType bit{::wolvrix::lib::core::ValueType::Logic, 1, false, ::wolvrix::lib::core::LogicDomain::TwoState, {}};
    const ::wolvrix::lib::core::LogicalType byte{::wolvrix::lib::core::ValueType::Logic, 8, false, ::wolvrix::lib::core::LogicDomain::TwoState, {}};
    const auto imported = graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport, graph.internSymbol("dpi"));
    graph.setAttr(imported, "argsDirection", std::vector<std::string>{"input", "output", "inout"});
    graph.setAttr(imported, "argsWidth", std::vector<int64_t>{8, 8, 8});
    graph.setAttr(imported, "argsSigned", std::vector<bool>{false, false, false});
    graph.setAttr(imported, "argsName", std::vector<std::string>{"a", "b", "c"});
    graph.setAttr(imported, "hasReturn", true);
    graph.setAttr(imported, "returnWidth", int64_t{8});
    const auto one = constant(graph, bit, "1'h1");
    const auto data = constant(graph, byte, "8'h42");
    const auto call = graph.createOperation(grhsim::op::dpicCall);
    graph.setAttr(call, "eventDriven", false);
    for (const auto value : {one, one, data, data}) graph.addOperand(call, value);
    for (int i = 0; i < 3; ++i) graph.addResult(call, graph.createValue(byte));
    graph.setAttr(call, "targetImportSymbol", std::string("dpi"));
    graph.setAttr(call, "procKind", std::string("always_comb"));
    graph.setAttr(call, "hasTiming", false);
    require(verifies(design), "DPI input/output/inout/return ABI rejected");
    graph.eraseResult(call, 2);
    require(!verifies(design), "missing DPI inout result accepted");
}

void testLiteralFormatContract()
{
    ::wolvrix::lib::core::Design design;
    auto& graph = design.createGraph("top"); design.markAsTop("top");
    const ::wolvrix::lib::core::LogicalType bit{::wolvrix::lib::core::ValueType::Logic, 1, false, ::wolvrix::lib::core::LogicDomain::TwoState, {}};
    const auto one = constant(graph, bit, "1'h1");
    const auto task = graph.createOperation(grhsim::op::systemTask, graph.internSymbol("literal"));
    graph.addOperand(task, one); graph.addOperand(task, one);
    graph.setAttr(task, "name", std::string("write"));
    graph.setAttr(task, "procKind", std::string("always_comb"));
    graph.setAttr(task, "hasTiming", false); graph.setAttr(task, "eventDriven", false);
    graph.setAttr(task, "firrtl.effectKind", std::string("printf"));
    graph.setAttr(task, grhsim::kLiteralFormat, std::string{});
    graph.setMetadata("grhsim.logicDomain", std::string("2state"));
    require(verifies(design), "empty literal printf format rejected");
    graph.setAttr(task, grhsim::kLiteralFormat, int64_t{1});
    require(!verifies(design), "non-string literal printf format accepted");
    const std::string format("quote=\"\\ @ UTF-8:\xc3\xa9\0tail", sizeof("quote=\"\\ @ UTF-8:\xc3\xa9\0tail") - 1);
    graph.setAttr(task, grhsim::kLiteralFormat, format);
    for (const auto name : {"display", "fatal", "monitor", "strobe"}) {
        graph.setAttr(task, "name", std::string(name));
        require(!verifies(design), "literal format accepted for a non-write task");
    }
    graph.setAttr(task, "name", std::string("write"));
    graph.eraseAttr(task, "firrtl.effectKind");
    require(!verifies(design), "literal format accepted without FIRRTL printf provenance");
    graph.setAttr(task, "firrtl.effectKind", std::string("printf"));
    require(verifies(design), "legal literal printf format rejected");
    wolvrix::lib::core::StoreJson serializer;
    const auto checkpoint = serializer.storeToString(design);
    require(checkpoint.has_value(), "literal printf checkpoint store failed");
    auto restored = ::wolvrix::lib::core::Design::fromJsonString(*checkpoint);
    auto& restoredGraph = *restored.findGraph("top");
    require(verifies(restored) && ::wolvrix::lib::core::readAttribute<std::string>(restoredGraph,
            restoredGraph.findOperation("literal"), grhsim::kLiteralFormat) == format,
            "literal printf checkpoint lost format bytes");
    graph.eraseAttr(task, grhsim::kLiteralFormat);
    const auto formatValue = constant(graph, {::wolvrix::lib::core::ValueType::String, 1, false, ::wolvrix::lib::core::LogicDomain::TwoState, {}}, "%0d");
    graph.addOperand(task, formatValue); graph.addOperand(task, one);
    require(verifies(design), "String format operand rejected");
}

void testDpiTypeNames()
{
    for (const auto name : {"logic", "bit", "byte", "shortint", "int", "longint", "integer", "time"})
        require(grhsim::parseDpiValueType(name) == ::wolvrix::lib::core::ValueType::Logic, "SV integral DPI type rejected");
    for (const auto name : {"real", "shortreal", "realtime"})
        require(grhsim::parseDpiValueType(name) == ::wolvrix::lib::core::ValueType::Real, "SV real DPI type rejected");
    require(grhsim::parseDpiValueType("string") == ::wolvrix::lib::core::ValueType::String, "DPI string type rejected");
    require(!grhsim::parseDpiValueType("unknown") && !grhsim::parseDpiValueType("chandle"),
            "unsupported DPI type accepted");

    ::wolvrix::lib::core::Design design;
    auto& graph = design.createGraph("top");
    const ::wolvrix::lib::core::LogicalType bit{::wolvrix::lib::core::ValueType::Logic, 1, false, ::wolvrix::lib::core::LogicDomain::TwoState, {}};
    const ::wolvrix::lib::core::LogicalType word{::wolvrix::lib::core::ValueType::Logic, 64, true, ::wolvrix::lib::core::LogicDomain::TwoState, {}};
    const auto imported = graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport, graph.internSymbol("dpi"));
    graph.setAttr(imported, "argsDirection", std::vector<std::string>{"input"});
    graph.setAttr(imported, "argsName", std::vector<std::string>{"a"});
    graph.setAttr(imported, "argsWidth", std::vector<int64_t>{64});
    graph.setAttr(imported, "argsSigned", std::vector<bool>{true});
    graph.setAttr(imported, "argsType", std::vector<std::string>{"longint"});
    graph.setAttr(imported, "hasReturn", true);
    graph.setAttr(imported, "returnType", std::string("longint"));
    graph.setAttr(imported, "returnWidth", int64_t{64});
    graph.setAttr(imported, "returnSigned", true);
    const auto call = graph.createOperation(grhsim::op::dpicCall);
    const auto one = constant(graph, bit, "1'h1");
    const auto argument = constant(graph, word, "64'hfedcba9876543210");
    for (const auto value : {one, one, argument}) graph.addOperand(call, value);
    graph.addResult(call, graph.createValue(word));
    graph.setAttr(call, "targetImportSymbol", std::string("dpi"));
    graph.setAttr(call, "eventDriven", false);
    graph.setAttr(call, "procKind", std::string("always_comb"));
    graph.setAttr(call, "hasTiming", false);
    require(verifies(design), "longint argument/return rejected");
    graph.setAttr(imported, "argsType", std::vector<std::string>{"unknown"});
    require(!verifies(design), "unknown DPI metadata type accepted");
    graph.setAttr(imported, "argsType", std::vector<std::string>{"longint"});
    graph.setAttr(imported, "argsWidth", std::vector<int64_t>{32});
    require(!verifies(design), "DPI alias bypassed width checking");
    graph.setAttr(imported, "argsWidth", std::vector<int64_t>{64});
    graph.setAttr(imported, "argsSigned", std::vector<bool>{false});
    require(!verifies(design), "DPI alias bypassed signedness checking");
    graph.setAttr(imported, "argsSigned", std::vector<bool>{true});
    auto shaped = word; shaped.shape = {2};
    graph.setValueLogicalType(argument, shaped);
    require(!verifies(design), "DPI alias bypassed shape checking");
}
}

int main()
{
    try {
        testRegisteredNames();
        testContractsAndCheckpoint();
        testDpiContract();
        testDpiTypeNames();
        testLiteralFormatContract();
    }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    return 0;
}
