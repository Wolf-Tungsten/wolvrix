#include "firrtl_test_fixture.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"

namespace {
using namespace firrtl_test;

const auto fixtures = std::filesystem::path(WOLVRIX_FIRRTL_TEST_DATA_DIR) / "state";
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
    roundTrip(*result.design);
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
    auto self = unannotatedText("state-self-reset", "    input clk : Clock\n    input rst : UInt<1>\n    output y : UInt<4>\n    regreset r : UInt<4>, clk, rst, r\n    connect r, UInt<4>(5)\n    connect y, r\n");
    require(self.success(), diagnostics(self));
    run(*self.design, std::make_unique<tx::GrhVerifyPass>());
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
        auto stored = roundTrip(*result.design);
        run(stored, std::make_unique<tx::SimplifyPass>()); valid(stored);
    }
}
}
int main() {
    try { test(); return 0; }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
