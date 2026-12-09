#include "firrtl_four_state_fixture.hpp"
#include "firrtl_grhsim_fixture.hpp"
#include "core/attributes.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "slang/numeric/SVInt.h"

namespace {
using namespace firrtl_test;

const auto fixtures = std::filesystem::path(WOLVRIX_FIRRTL_TEST_DATA_DIR) / "state";
const auto simOutput = std::filesystem::path(WOLVRIX_FIRRTL_TEST_ARTIFACT_DIR) / "firrtl-state-sim";

constexpr std::string_view boundsDriver = R"CPP(#include <cassert>

int main() {
    GrhSIM_top model;
    model.init();
    for (unsigned i = 0; i < 4; ++i) {
        model.i = i;
        model.clk = 0;
        model.eval();
        model.clk = 1;
        model.eval();
        assert(model.exactOut == 3 && model.rowOut == 0x65);
        assert(model.selectedOut == (i < 2 ? 3 + i : 0) && model.missingOut == 0);
    }
}
)CPP";

std::string traceDriver(bool rename)
{
    std::string driver = R"CPP(#include "workload.hpp"
#include <cassert>

int main() {
    GrhSIM_top model;
    for (unsigned epoch = 0; epoch < 3; ++epoch) {
        model.init();
)CPP";
    driver += rename ? "        firrtl_state_test::renameTrace" : "        firrtl_state_test::priorityTrace";
    driver += R"CPP(([&](const auto& in, const auto& expected) {
            model.clk = in.at("clk");
)CPP";
    if (rename) {
        driver += R"CPP(
            model.reset = in.at("reset");
            model.initialValue = in.at("initialValue");
            model.en0 = in.at("en0");
            model.en1 = in.at("en1");
            model.copy = in.at("copy");
            model.addr0 = in.at("addr0");
            model.addr1 = in.at("addr1");
            model.data0 = in.at("data0");
            model.data1 = in.at("data1");
            model.eval();
            assert(model.tableOut == expected.at("tableOut"));
            assert(model.readOut == expected.at("readOut"));
)CPP";
    } else {
        driver += R"CPP(
            model.arst = in.at("arst");
            model.srst = in.at("srst");
            model.resetData = in.at("resetData");
            model.value = in.at("value");
            model.enable = in.at("enable");
            model.whole = in.at("whole");
            model.row = in.at("row");
            model.last = in.at("last");
            model.overwrite = in.at("overwrite");
            model.i = in.at("i");
            model.j = in.at("j");
            model.source__DOT__data = in.at("source__DOT__data");
            model.source__DOT__flag = in.at("source__DOT__flag");
            model.eval();
            assert(model.asyncOut == expected.at("asyncOut"));
            assert(model.syncOut == expected.at("syncOut"));
            assert(model.nextOut == expected.at("nextOut"));
            assert(model.result__DOT__data == expected.at("result__DOT__data"));
            assert(model.result__DOT__flag == expected.at("result__DOT__flag"));
)CPP";
    }
    return driver + "        });\n    }\n}\n";
}

void checkState(const ::wolvrix::lib::core::Design& design, std::string_view name, std::string_view body)
{
    std::string driver = "#include <cassert>\nint main() {\n    GrhSIM_top model;\n    model.init();\n";
    driver += body;
    driver += "}\n";
    simulate(design, simOutput / name, driver);
}

void checkUnknownAsyncReset(const wolvrix::lib::core::Graph& graph) {
    namespace core = wolvrix::lib::core;
    namespace grh = wolvrix::lib::dialect::grh;
    const FourStateFixture fixture(graph);
    const auto clock = graph.inputPortValue("clk");
    const auto reset = graph.inputPortValue("arst");
    const auto data = graph.outputPortValue("y__DOT__data");
    const auto validBits = graph.outputPortValue("y__DOT__valid");
    require(clock && reset && data && validBits, "invalid reset fixture has a missing port");

    std::vector<core::OperationId> writers;
    FourStateFixture::Registers registers;
    int32_t markedResetDataBits = 0;
    for (const auto operation : graph.operations()) {
        const auto kind = graph.opKind(operation);
        if (kind == grh::op::registerDecl) {
            const auto init = grh::stateInitSpec(graph, operation);
            require(init.size() == 1 && init.front().kind == grh::InitKind::Constant,
                    "invalid reset fixture expects a constant state initializer");
            registers.emplace(std::string(graph.getOperation(operation).symbolText()),
                              slang::SVInt::fromString(init.front().value));
        }
        if (!grh::isRegisterWritePortKind(kind)) continue;
        require(kind == grh::op::registerWritePort || kind == grh::op::registerWriteArrayPort,
                "invalid reset fixture expects an unmasked writer");
        const auto target = core::readAttribute<std::string>(graph, operation, "regSymbol").value();
        if (kind == grh::op::registerWritePort && target.starts_with("r__DOT__data") &&
            core::readAttribute<std::string>(graph, operation, "firrtl.resetWriter") == "async") {
            markedResetDataBits += graph.valueWidth(graph.opOperands(operation)[1]);
        }
        writers.push_back(operation);
    }
    require(markedResetDataBits == 16, "expected async reset data for both fields");
    std::ranges::sort(writers, {}, [&](const auto writer) {
        return core::readAttribute<int64_t>(graph, writer, "writerOrder").value();
    });

    const auto control = [&](core::ValueId value, const FourStateFixture::Inputs& inputs) {
        const auto bits = fixture.evaluate(value, inputs, registers);
        require(bits.getBitWidth() == 1 && !bits.hasUnknown(), "invalid reset fixture expects a known bit control");
        return static_cast<bool>(bits[0]);
    };
    const auto step = [&](const FourStateFixture::Inputs& previous, const FourStateFixture::Inputs& current) {
        auto next = registers;
        for (const auto writer : writers) {
            const auto operands = graph.opOperands(writer);
            const auto edges = core::readAttribute<std::vector<std::string>>(graph, writer, "eventEdge").value();
            const bool indexed = graph.opKind(writer) == grh::op::registerWriteArrayPort;
            const std::size_t eventStart = indexed ? 3 : 2;
            require(operands.size() == eventStart + edges.size(), "invalid reset fixture has a malformed writer");
            bool triggered = false;
            for (std::size_t event = 0; event < edges.size(); ++event) {
                require(edges[event] == "posedge", "invalid reset fixture expects rising edges");
                const auto signal = operands[eventStart + event];
                triggered |= !control(signal, previous) && control(signal, current);
            }
            if (!triggered || !control(operands[0], current)) continue;
            const auto target = core::readAttribute<std::string>(graph, writer, "regSymbol").value();
            auto& packed = next.at(target);
            auto payload = fixture.evaluate(operands[eventStart - 1], current, registers);
            if (!indexed) {
                packed = std::move(payload);
                continue;
            }
            const auto type = grh::stateLogicalType(graph, graph.findOperation(target));
            const auto index = fixture.evaluate(operands[1], current, registers).as<uint64_t>();
            require(type.shape.size() == 1 && index && *index < static_cast<uint64_t>(type.shape.front()) &&
                    payload.getBitWidth() == static_cast<unsigned>(type.leafWidth()),
                    "invalid reset fixture has a malformed indexed write");
            const auto low = static_cast<int32_t>(*index) * type.leafWidth();
            const auto end = low + type.leafWidth();
            std::vector<slang::SVInt> parts;
            if (end < type.width) parts.push_back(packed.slice(type.width - 1, end));
            parts.push_back(std::move(payload));
            if (low > 0) parts.push_back(packed.slice(low - 1, 0));
            packed = slang::SVInt::concat(parts);
        }
        registers = std::move(next);
    };

    const FourStateFixture::Inputs low{{clock, 0}, {reset, 0}};
    const FourStateFixture::Inputs high{{clock, 1}, {reset, 0}};
    step(low, high);
    require(exactlyEqual(fixture.evaluate(data, high, registers), slang::SVInt(16, 0x0b07, false)) &&
            exactlyEqual(fixture.evaluate(validBits, high, registers), slang::SVInt(2, 3, false)),
            "invalid reset fixture did not first write defined data and valid bits");

    const FourStateFixture::Inputs asserted{{clock, 1}, {reset, 1}};
    step(high, asserted);
    require(exactlyEqual(fixture.evaluate(data, asserted, registers), slang::SVInt::createFillX(16, false)) &&
            exactlyEqual(fixture.evaluate(validBits, asserted, registers), slang::SVInt(2, 0, false)),
            "asynchronous reset lost X data bits or known valid bits");
}

ingest::IngestResult source(std::string_view name, ingest::FirrtlInitPolicy policy = ingest::FirrtlInitPolicy::Zero) {
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::Firrtl, fixtures / (std::string(name) + ".fir"), "state"});
    request.firrtl.invalidPolicy = ingest::FirrtlInvalidPolicy::Zero; request.firrtl.initPolicy = policy;
    request.firrtl.nodeAnnotations = false;
    return ingest::readSources(request);
}
void constantStateIndexBounds() {
    auto result = unannotatedText("constant-state-index-bounds", R"FIR(    input clk : Clock
    input i : UInt<2>
    output exactOut : UInt<4>
    output rowOut : UInt<4>[2]
    output selectedOut : UInt<4>
    output missingOut : UInt<4>
    reg r : UInt<4>[2][2], clk
    connect r[0][0], UInt<4>(3)
    connect r[0][1], UInt<4>(4)
    connect r[1][0], UInt<4>(5)
    connect r[1][1], UInt<4>(6)
    connect r[UInt<2>(2)][i], UInt<4>(15)
    node exact = r[0][0]
    node row = r[1]
    node selected = r[UInt<2>(0)][i]
    node missing = r[UInt<2>(2)][i]
    connect exactOut, exact
    connect rowOut, row
    connect selectedOut, selected
    connect missingOut, missing
)FIR");
    require(result.success(), diagnostics(result));
    auto& graph = *result.design->findGraph("top");
    require(count(graph, ::wolvrix::lib::dialect::grh::op::lt) == 1, "constant state indices created runtime bounds checks");
    require(count(graph, ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort) == 4,
        "constant out-of-bounds state write was materialized");
    for (const auto op : graph.operations())
        if (graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort || ::wolvrix::lib::dialect::grh::isRegisterWritePortKind(graph.opKind(op)))
            require(!graph.getOperation(op).attr("firrtl.node.members"), "indexed state access entered node scope");
    run(*result.design, std::make_unique<tx::GrhVerifyPass>()); node::requireValid(graph);
    const auto restored = roundTrip(*result.design);
    simulate(*result.design, simOutput / "index-bounds-raw", boundsDriver);
    simulate(restored, simOutput / "index-bounds-json", boundsDriver);
}
void typesAndPolicies() {
    error("state-clock", "    input clk : UInt<1>\n    reg r : UInt<4>, clk\n", "Clock type");
    error("state-reset", "    input clk : Clock\n    input rst : UInt<2>\n    regreset r : UInt<4>, clk, rst, UInt<4>(0)\n", "one-bit");
    error("state-reset-kind", "    input clk : Clock\n    input rst : SInt<1>\n    regreset r : UInt<4>, clk, rst, UInt<4>(0)\n", "register reset must");
    error("state-reset-init", "    input clk : Clock\n    input rst : UInt<1>\n    regreset r : UInt<4>, clk, rst, SInt<4>(0)\n", "non-equivalent");
    error("state-async-nonconst", "    input clk : Clock\n    input rst : AsyncReset\n    input data : UInt<4>\n    regreset r : UInt<4>, clk, rst, data\n", "const type");
    error("state-flipped", "    input clk : Clock\n    reg r : { flip x : UInt<4> }, clk\n", "storable");
    error("state-const", "    input clk : Clock\n    reg r : const UInt<4>, clk\n", "storable");
    error("state-clock-data", "    input clk : Clock\n    reg r : Clock, clk\n", "storable");
    auto unknown = source("rename", ingest::FirrtlInitPolicy::Unknown);
    require(unknown.success(), diagnostics(unknown));
    const auto& graph = *unknown.design->findGraph("top");
    const auto reg = graph.findOperation("table");
    require(::wolvrix::lib::dialect::grh::stateLogicalType(graph, reg).shape == std::vector<int64_t>{4}, "register shape lost");
    require(::wolvrix::lib::dialect::grh::stateLogicalType(graph, reg).domain == ::wolvrix::lib::core::LogicDomain::FourState, "state domain silently projected");
    require(::wolvrix::lib::dialect::grh::stateInitSpec(graph, reg).at(0).value == "32'bx", "default state init is not indeterminate");
    auto requestDefault = unannotatedText("state-default", "    input clk : Clock\n    regreset r : UInt<4>, clk, UInt<1>(0), UInt<4>(7)\n");
    require(requestDefault.success(), diagnostics(requestDefault));
    auto& defaultGraph = *requestDefault.design->findGraph("top");
    require(::wolvrix::lib::dialect::grh::stateInitSpec(defaultGraph, defaultGraph.findOperation("r")).at(0).value == "4'bx", "regreset value used as initial value");
    auto inferred = unannotatedText("state-inferred", "    input clk : Clock\n    input arst : AsyncReset\n    output y : UInt<7>\n    wire rst : Reset\n    connect rst, arst\n    regreset r : UInt, clk, rst, UInt<7>(65)\n    connect y, r\n");
    require(inferred.success(), diagnostics(inferred));
    auto& inf = *inferred.design->findGraph("top");
    require(::wolvrix::lib::dialect::grh::stateLogicalType(inf, inf.findOperation("r")).width == 7, "reset value did not constrain register width");
    bool async = false;
    for (const auto op : inf.operations()) if (::wolvrix::lib::dialect::grh::isRegisterWritePortKind(inf.opKind(op)))
        async |= std::get<std::vector<std::string>>(*inf.getOperation(op).attr("eventEdge")).size() == 2;
    require(async, "abstract reset inference did not reach writer events");
    auto scoped = unannotatedText("state-scoped", R"FIR(    input clk : Clock
    input sel : UInt<1>
    when sel :
      reg r : UInt<4>, clk
      wire w : UInt<4>
      connect w, UInt<4>(3)
      connect r, w
      when not(sel) :
        connect r, UInt<4>(9)
)FIR");
    require(scoped.success(), diagnostics(scoped));
    auto& scopedGraph = *scoped.design->findGraph("top");
    namespace grh = ::wolvrix::lib::dialect::grh;
    const auto scopedRegister = scopedGraph.findOperation("r");
    require(bool(scopedRegister), "scoped register missing");
    const auto scopedRead = scopedGraph.createTemporaryOperation(grh::op::registerReadPort);
    const auto scopedValue = scopedGraph.createTemporaryValue(grh::stateLogicalType(scopedGraph, scopedRegister));
    scopedGraph.setAttr(scopedRead, "regSymbol", std::string("r"));
    scopedGraph.addResult(scopedRead, scopedValue);
    scopedGraph.bindOutputPort("observed", scopedValue);
    checkState(*scoped.design, "scoped", R"CPP(
    model.sel = 0;
    model.clk = 0;
    model.eval();
    model.clk = 1;
    model.eval();
    assert(model.observed == 9);
)CPP");
    auto self = unannotatedText("state-self-reset", "    input clk : Clock\n    input rst : UInt<1>\n    output y : UInt<4>\n    regreset r : UInt<4>, clk, rst, r\n    connect r, UInt<4>(5)\n    connect y, r\n");
    require(self.success(), diagnostics(self));
    run(*self.design, std::make_unique<tx::GrhVerifyPass>());
    checkState(*self.design, "self-reset", R"CPP(
    model.clk = 0;
    model.rst = 0;
    model.eval();
    model.clk = 1;
    model.eval();
    assert(model.y == 5);
    model.clk = 0;
    model.rst = 1;
    model.eval();
    model.clk = 1;
    model.eval();
    assert(model.y == 5);
)CPP");
    auto signedState = unannotatedText("state-signed", R"FIR(    input clk : Clock
    input en : UInt<1>
    input data : SInt<3>
    output y : SInt<6>
    reg r : SInt<6>, clk
    when en :
      connect r, data
    connect y, r
)FIR");
    require(signedState.success(), diagnostics(signedState));
    checkState(*signedState.design, "signed", R"CPP(
    model.clk = 0;
    model.en = 1;
    model.data = 7;
    model.eval();
    model.clk = 1;
    model.eval();
    assert((unsigned(model.y) & 63) == 63);
)CPP");
    const std::string invalidBody = R"FIR(    input clk : Clock
    input en : UInt<1>
    output y : UInt<4>
    reg r : UInt<4>, clk
    connect r, UInt<4>(7)
    when en :
      invalidate r
    connect y, r
)FIR";
    for (const auto policy : {ingest::FirrtlInvalidPolicy::Unknown, ingest::FirrtlInvalidPolicy::Zero}) {
        auto inv = unannotatedText("state-invalid", invalidBody, policy); require(inv.success(), diagnostics(inv));
        auto& graph = *inv.design->findGraph("top"); bool found = false;
        for (const auto op : graph.operations()) if (graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::constant)
            found |= std::get<std::string>(*graph.getOperation(op).attr("constValue")) == (policy == ingest::FirrtlInvalidPolicy::Unknown ? "4'bx" : "4'b0");
        require(found, "state invalid policy was ignored");
        run(*inv.design, std::make_unique<tx::GrhVerifyPass>());
        checkState(*inv.design, policy == ingest::FirrtlInvalidPolicy::Unknown ? "invalid-unknown" : "invalid-zero",
                   R"CPP(
    model.clk = 0;
    model.en = 0;
    model.eval();
    model.clk = 1;
    model.eval();
    assert(model.y == 7);
    model.clk = 0;
    model.en = 1;
    model.eval();
    model.clk = 1;
    model.eval();
    assert(model.y == 0);
)CPP");
    }
    auto empty = unannotatedText("state-empty", "    input clk : Clock\n    reg r : UInt<0>[3], clk\n    reg e : UInt<4>[0], clk\n");
    require(empty.success(), diagnostics(empty));
    require(count(*empty.design->findGraph("top"), ::wolvrix::lib::dialect::grh::op::registerDecl) == 0, "zero-width state materialized");
    auto asyncConst = unannotatedText("state-const-reset-input", "    input clk : Clock\n    input rst : AsyncReset\n    input data : const UInt<4>\n    regreset r : UInt<4>, clk, rst, data\n");
    require(asyncConst.success(), diagnostics(asyncConst));
    auto aggregateReset = unannotatedText("state-constant-wire-reset", R"FIR(    input clk : Clock
    input arst : AsyncReset
    output y : UInt<8>[2]
    wire value : UInt<8>[2]
    connect value[0], UInt<8>(7)
    connect value[1], UInt<8>(11)
    regreset r : UInt<8>[2], clk, arst, value
    connect r, r
    connect y, r
)FIR");
    require(aggregateReset.success(), diagnostics(aggregateReset));
    checkState(*aggregateReset.design, "constant-wire-reset", R"CPP(
    model.clk = 0;
    model.arst = 0;
    model.eval();
    model.arst = 1;
    model.eval();
    assert(model.y == 0x0b07);
)CPP");
    auto invalidReset = unannotatedText("state-invalid-wire-reset", R"FIR(    input clk : Clock
    input arst : AsyncReset
    output y : {valid : UInt<1>, data : UInt<8>}[2]
    wire value : {valid : UInt<1>, data : UInt<8>}[2]
    connect value[0].valid, UInt<1>(0)
    invalidate value[0].data
    connect value[1].valid, UInt<1>(0)
    invalidate value[1].data
    regreset r : {valid : UInt<1>, data : UInt<8>}[2], clk, arst, value
    connect r[0].valid, UInt<1>(1)
    connect r[0].data, UInt<8>(7)
    connect r[1].valid, UInt<1>(1)
    connect r[1].data, UInt<8>(11)
    connect y, r
)FIR", ingest::FirrtlInvalidPolicy::Unknown);
    require(invalidReset.success(), diagnostics(invalidReset));
    checkUnknownAsyncReset(*invalidReset.design->findGraph("top"));
    checkState(*invalidReset.design, "invalid-wire-reset", R"CPP(
    model.clk = 0;
    model.arst = 0;
    model.eval();
    model.clk = 1;
    model.eval();
    assert(model.y__DOT__data == 0x0b07 && model.y__DOT__valid == 3);
    model.arst = 1;
    model.eval();
    assert(model.y__DOT__data == 0 && model.y__DOT__valid == 0);
)CPP");
    auto fieldReset = unannotatedText("state-constant-field-reset", R"FIR(    input clk : Clock
    input arst : AsyncReset
    input d : UInt<8>
    output y : UInt<8>
    wire value : {c : UInt<8>, variable : UInt<8>}[2]
    connect value[0].c, UInt<8>(7)
    connect value[0].variable, d
    connect value[1].c, d
    connect value[1].variable, d
    wire copied : {c : UInt<8>, variable : UInt<8>}
    connect copied, value[0]
    regreset r : UInt<8>, clk, arst, copied.c
    connect r, d
    connect y, r
)FIR");
    require(fieldReset.success(), diagnostics(fieldReset));
    checkState(*fieldReset.design, "constant-field-reset", R"CPP(
    model.clk = 0;
    model.arst = 0;
    model.d = 99;
    model.eval();
    model.clk = 1;
    model.eval();
    assert(model.y == 99);
    model.arst = 1;
    model.d = 42;
    model.eval();
    assert(model.y == 7);
)CPP");
    error("state-variable-element-reset", "    input clk : Clock\n    input arst : AsyncReset\n    input d : UInt<8>\n    wire value : UInt<8>[2]\n    connect value[0], UInt<8>(7)\n    connect value[1], d\n    regreset r : UInt<8>, clk, arst, value[1]\n", "const type");
    error("state-variable-field-reset", "    input clk : Clock\n    input arst : AsyncReset\n    input d : UInt<8>\n    wire value : {c : UInt<8>, variable : UInt<8>}\n    connect value.c, UInt<8>(7)\n    connect value.variable, d\n    regreset r : UInt<8>, clk, arst, value.variable\n", "const type");
    error("state-variable-wire-reset", "    input clk : Clock\n    input arst : AsyncReset\n    input d : UInt<8>\n    wire value : UInt<8>\n    connect value, d\n    regreset r : UInt<8>, clk, arst, value\n", "const type");
}
void test() {
    typesAndPolicies();
    constantStateIndexBounds();
    const auto output = artifact("firrtl-state");
    for (const std::string name : {"rename", "priority"}) {
        auto result = source(name); require(result.success(), diagnostics(result));
        auto& graph = *result.design->findGraph("top");
        run(*result.design, std::make_unique<tx::GrhVerifyPass>()); valid(*result.design);
        for (const auto op : graph.operations()) if (graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::registerDecl)
            require(::wolvrix::lib::dialect::grh::stateInitSpec(graph, op).at(0).value.ends_with("'b0"), "explicit zero init ignored");
        if (name == "rename") {
            require(count(graph, ::wolvrix::lib::dialect::grh::op::registerDecl) == 1 && count(graph, ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort) == 2 && count(graph, ::wolvrix::lib::dialect::grh::op::registerWritePort) == 1, "RenameTable writers expanded into full-array commits");
            require(count(graph, ::wolvrix::lib::dialect::grh::op::shl) == 0 && count(graph, ::wolvrix::lib::dialect::grh::op::mul) == 0, "indexed state writes converted to flat bit offsets");
        }
        for (const auto op : graph.operations())
            if (graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::registerDecl || graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::registerReadPort || graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort || ::wolvrix::lib::dialect::grh::isRegisterWritePortKind(graph.opKind(op)))
                require(!graph.getOperation(op).attr("firrtl.node.members"), "state/event operation entered node scope");
        ingest::IngestRequest request; request.sources.push_back({ingest::SourceLanguage::SystemVerilog, fixtures / (name + ".sv"), "reference"}); request.tops = {"top"};
        auto reference = ingest::readSources(request); require(reference.success(), diagnostics(reference));
        for (const auto& port : reference.design->findGraph("top")->outputPorts())
            require(bool(reference.design->findGraph("top")->valueDef(port.value)), "SV reference has an undriven output");
        wolvrix::lib::core::StoreJson store;
        std::ofstream(output / (name + "-firrtl.json")) << *store.storeToString(*result.design);
        std::ofstream(output / (name + "-sv.json")) << *store.storeToString(*reference.design);
        const auto driver = traceDriver(name == "rename");
        const auto workload = fixtures / "workload.hpp";
        simulate(*result.design, simOutput / (name + "-firrtl"), driver, "top", workload);
        simulate(*reference.design, simOutput / (name + "-sv"), driver, "top", workload);
        auto stored = roundTrip(*result.design);
        simulate(stored, simOutput / (name + "-firrtl-json"), driver, "top", workload);
        run(stored, std::make_unique<tx::SimplifyPass>()); valid(stored);
        simulate(stored, simOutput / (name + "-firrtl-optimized"), driver, "top", workload);
    }
}
}
int main() {
    try { test(); return 0; }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
