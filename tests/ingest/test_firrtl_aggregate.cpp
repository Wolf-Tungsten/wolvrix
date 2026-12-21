#include "firrtl_test_fixture.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/comb_loop_elim.hpp"
#include "transform/const_fold.hpp"
#include "transform/hier_flatten.hpp"
#include "slang/numeric/SVInt.h"

#include <unordered_set>

namespace {
using namespace firrtl_test;
void shape(const ::wolvrix::lib::core::Graph& graph, std::string_view name, int width, std::vector<int64_t> expected) {
    const auto value = graph.findValue(name); require(bool(value), "missing flattened leaf: "+std::string(name));
    require(graph.valueWidth(value)==width && std::vector<int64_t>(graph.valueShape(value).begin(),graph.valueShape(value).end())==expected, "wrong aggregate geometry: "+std::string(name));
}
void requireCycleRejectedAfterFlatten(ingest::IngestResult& result, std::string_view message) {
    require(result.success(), diagnostics(result));
    ::wolvrix::lib::core::PassManager manager;
    manager.addPass(std::make_unique<tx::HierFlattenPass>());
    tx::CombLoopElimOptions options;
    options.failOnTrueLoop = true;
    manager.addPass(std::make_unique<tx::CombLoopElimPass>(options));
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    const auto outcome = manager.run(*result.design, diagnostics);
    require(!outcome.success, std::string(message));
}
::wolvrix::lib::core::Design oracleCopy(const ::wolvrix::lib::core::Design& source) {
    // Deferred array false loops require the same post-flatten repair as the
    // simulation pipeline. Keep the ingested graph available for raw checks.
    auto design = source.clone();
    ::wolvrix::lib::core::PassManager manager;
    manager.addPass(std::make_unique<tx::HierFlattenPass>());
    tx::CombLoopElimOptions options;
    options.failOnTrueLoop = true;
    options.numThreads = 1;
    manager.addPass(std::make_unique<tx::CombLoopElimPass>(options));
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    const auto outcome = manager.run(design, diagnostics);
    std::string messages;
    for (const auto& diagnostic : diagnostics.messages()) messages += diagnostic.message + '\n';
    require(outcome.success, "oracle graph preparation failed: " + messages);
    return design;
}
void rectangularMixedIndexBounds() {
    // FIRRTL's final suffix is the outer dimension: this is two rows of three.
    const std::string body = R"FIR(    input a : UInt<4>[3][2]
    input i : UInt<2>
    input data : UInt<4>
    output rowOut : UInt<4>[3]
    output selectedOut : UInt<4>
    output typedOut : UInt<4>
    output missingOut : UInt<4>
    output matrixOut : UInt<4>[3][2]
    output noOpOut : UInt<4>[3][2]
    node row = a[i]
    node selected = a[i][2]
    node typed = a[i][UInt<2>(2)]
    node missing = a[i][UInt<2>(3)]
    wire w : UInt<4>[3][2]
    connect w, a
    connect w[i][UInt<2>(2)], data
    connect w[i][UInt<2>(3)], UInt<4>(15)
    wire noOp : UInt<4>[3][2]
    connect noOp, a
    connect noOp[i][UInt<2>(3)], UInt<4>(15)
    connect rowOut, row
    connect selectedOut, selected
    connect typedOut, typed
    connect missingOut, missing
    connect matrixOut, w
    connect noOpOut, noOp
)FIR";
    for (const auto policy : {ingest::FirrtlInvalidPolicy::Unknown, ingest::FirrtlInvalidPolicy::Zero}) {
        auto result = unannotatedText("rectangular-mixed-index-bounds", body, policy);
        require(result.success(), diagnostics(result));
        run(*result.design, std::make_unique<tx::GrhVerifyPass>());
        auto restored = roundTrip(*result.design);
        for (const auto* candidate : {result.design->findGraph("top"), restored.findGraph("top")}) {
            shape(*candidate, "a", 24, {2, 3});
            shape(*candidate, "row", 12, {3}); shape(*candidate, "rowOut", 12, {3});
            shape(*candidate, "selected", 4, {}); shape(*candidate, "typed", 4, {});
            shape(*candidate, "missing", 4, {});
            shape(*candidate, "matrixOut", 24, {2, 3}); shape(*candidate, "noOpOut", 24, {2, 3});
            Oracle oracle(*candidate);
            for (const uint64_t value : {UINT64_C(0x654321), UINT64_C(0xabcdef)})
                for (unsigned i = 0; i < 4; ++i) for (unsigned data : {0u, 9u, 15u}) {
                    const std::map<std::string, uint64_t> inputs{{"a", value}, {"i", i}, {"data", data}};
                    const auto offset = 12*i + 8;
                    const auto expectedSelected = i < 2 ? (value >> offset) & 15 : 0;
                    const auto expectedMatrix = i < 2 ?
                        (value & ~(UINT64_C(15) << offset)) | (uint64_t(data) << offset) : value;
                    require(oracle.output("rowOut", inputs) == (i < 2 ? (value >> (12*i)) & 4095 : 0),
                        "dynamic first index changed the rectangular suffix shape or row stride");
                    require(oracle.output("selectedOut", inputs) == expectedSelected &&
                        oracle.output("typedOut", inputs) == expectedSelected &&
                        oracle.output("missingOut", inputs) == 0,
                        "static second index used the wrong extent or changed invalid read behavior");
                    require(oracle.output("matrixOut", inputs) == expectedMatrix &&
                        oracle.output("noOpOut", inputs) == value,
                        "UInt second-index out-of-bounds write changed a rectangular array");
                }
        }
    }
}
void geometry() {
    rectangularMixedIndexBounds();
    auto source = design(std::filesystem::path(WOLVRIX_FIRRTL_TEST_DATA_DIR)/"comb/aggregate.fir");
    auto& graph = *source.findGraph("top");
    shape(graph,"packet__DOT__valid",2,{2}); shape(graph,"packet__DOT__data",16,{2,2});
    shape(graph,"packet__DOT__meta__DOT__flag",2,{2}); shape(graph,"result__DOT__data",20,{2,2});
    shape(graph,"one",1,{1,1}); shape(graph,"single",1,{1,1}); shape(graph,"sub",8,{2});
    const auto* tree = graph.semanticTree(); require(tree, "aggregate nodes lost SemanticTree");
    std::unordered_set<::wolvrix::lib::core::SemanticId> nodeFields;
    for (const std::string_view name : {"selected", "aliasPacket"}) {
        for (const auto& fields : {std::vector<std::string>{"valid"}, std::vector<std::string>{"data"},
                                  std::vector<std::string>{"meta", "flag"}}) {
            auto symbol = std::string(name);
            std::vector<std::string> path{"top", std::string(name)};
            for (const auto& field : fields) { symbol += "__DOT__" + field; path.push_back(field); }
            const auto value = graph.findValue(symbol); require(bool(value), "missing aggregate node field root");
            const auto ids = graph.valueSemanticIds(value);
            require(ids.size() == 1 && tree->path(ids[0]) == path,
                    "node identity field geometry is wrong");
            require(nodeFields.insert(ids[0]).second, "aggregate node fields share an identity");
            const auto root = graph.valueDef(value);
            require(root && graph.opSemanticIds(root).size() == 1 && graph.opSemanticIds(root)[0] == ids[0],
                    "aggregate node field root lost its direct source association");
            if (name != "aliasPacket") continue;
            const auto operands = graph.opOperands(root);
            require(operands.size() == 1, "aggregate alias changed its source");
            const auto sourceIds = graph.valueSemanticIds(operands[0]);
            path[1] = "packet";
            require(sourceIds.size() == 1 && tree->path(sourceIds[0]) == path,
                    "aggregate alias relabeled its source value");
            const auto members = std::count_if(graph.operations().begin(), graph.operations().end(), [&](const auto op) {
                const auto sources = graph.opSemanticIds(op);
                return std::find(sources.begin(), sources.end(), ids[0]) != sources.end();
            });
            require(members == 1, "aggregate alias relabeled its producer");
        }
    }
    require(nodeFields.size() == 6, "Vector node identity was expanded per element or Bundle field omitted");
    for (const auto id : tree->nodeIds()) {
        const auto path = tree->path(id);
        if (path.size() < 2 || (path[1] != "selected" && path[1] != "aliasPacket")) continue;
        require(nodeFields.contains(id), "Vector node identity was expanded per element");
    }
    require(count(graph,::wolvrix::lib::dialect::grh::op::arrayCreate)>0,"per-element width adaptation lost array construction");
    bool multiIndex = false;
    for (const auto op : graph.operations()) if (graph.opKind(op)==::wolvrix::lib::dialect::grh::op::sliceArray && graph.opOperands(op).size()==3) multiIndex=true;
    require(multiIndex,"nested Vector access was not emitted with multiple indices");
    run(source,std::make_unique<tx::GrhVerifyPass>());
    auto stored=roundTrip(source); valid(stored);
    const auto check = [&](const ::wolvrix::lib::core::Graph& candidate) {
        Oracle oracle(candidate);
        for (unsigned n=0;n<64;++n) for (unsigned i=0;i<4;++i) for (unsigned j=0;j<4;++j) {
            const uint64_t data=(n*149+0x3579)&65535, small=(n*17+0x53)&255;
            const unsigned sel=n&1, sel2=(n>>1)&1;
            const std::map<std::string,uint64_t> inputs{{"packet__DOT__valid",n&3},{"packet__DOT__data",data},{"packet__DOT__meta__DOT__flag",(n>>2)&3},
                {"other__DOT__valid",(n>>1)&3},{"other__DOT__data",small},{"other__DOT__meta__DOT__flag",(n>>3)&3},
                {"one",n&1},{"sel",sel},{"sel2",sel2},{"i",i},{"j",j},{"data",n&15}};
            uint64_t selected=0, table=data;
            for(unsigned cell=0;cell<4;++cell) selected |= ((sel ? (data>>(cell*4))&15 : (small>>(cell*2))&3) << (cell*5));
            const auto write=[&](unsigned row,unsigned col,unsigned value) { const auto offset=(row*2+col)*4; table=(table&~(UINT64_C(15)<<offset))|(uint64_t(value)<<offset); };
            if(i<2 && j<2) { if(sel) write(i,j,n&15); if(sel2) write(j,i,15); }
            require(oracle.output("result__DOT__data",inputs)==selected,"aggregate mux/connect did not extend each element");
            require(oracle.output("result__DOT__valid",inputs)==(sel?(n&3):((n>>1)&3)),"Bundle mux selection differs");
            require(oracle.output("tableOut",inputs)==table && oracle.output("packed",inputs)==table,"static/dynamic writes, priority or packed layout differs");
            require(oracle.output("readOut",inputs)==(i<2 && j<2 ? (table>>((i*2+j)*4))&15 : 0),"dynamic multi-index access differs");
            require(oracle.output("sub",inputs)==(i<2 ? (table>>(i*8))&255 : 0),"partial indexing dropped suffix geometry");
            require(oracle.output("equal",inputs)==1 && oracle.output("single",inputs)==(n&1),"aggregate equality or singleton layout differs");
            require(oracle.output("lastOut",inputs)==(data&255),"whole connect did not override earlier partial write");
        }
    };
    check(graph); check(*stored.findGraph("top"));
    auto executable = design(std::filesystem::path(WOLVRIX_FIRRTL_TEST_DATA_DIR)/"comb/aggregate.fir", false);
    // F30 deliberately ends at split-static-array. The legacy simplify
    // workflow must reject the new operation before changing the graph.
    require(count(*executable.findGraph("top"), ::wolvrix::lib::dialect::grh::op::combArrayUpdate) > 0,
            "aggregate fixture no longer covers the unsupported downstream boundary");
    run(executable,std::make_unique<tx::SimplifyPass>(),false);
    valid(executable); check(*executable.findGraph("top"));
}
void flowsAndCoverage() {
    auto result=unannotatedText("flips",R"FIR(    input in : {d : UInt<4>, flip ready : UInt<1>}
    output out : {d : UInt<4>, flip ready : UInt<1>}
    connect out,in
)FIR");
    require(result.success(),diagnostics(result)); auto& graph=*result.design->findGraph("top");
    require(graph.inputPortValue("in__DOT__d") && graph.outputPortValue("in__DOT__ready") && graph.outputPortValue("out__DOT__d") && graph.inputPortValue("out__DOT__ready"),"Bundle flip did not reverse port directions");
    Oracle oracle(graph);
    const std::map<std::string,uint64_t> inputs{{"in__DOT__d",13},{"out__DOT__ready",1}};
    require(oracle.output("out__DOT__d",inputs)==13 && oracle.output("in__DOT__ready",inputs)==1,"flipped whole connect reversed the wrong driver");
    auto coverage=unannotatedText("coverage",R"FIR(    input sel : UInt<1>
    output y : UInt<4>[2]
    when sel :
      connect y[0],UInt<4>(1)
      connect y[1],UInt<4>(2)
    else :
      connect y[0],UInt<4>(3)
      connect y[1],UInt<4>(4)
)FIR");
    require(coverage.success(),diagnostics(coverage)); Oracle paths(*coverage.design->findGraph("top"));
    require(paths.output("y",{{"sel",1}})==0x21 && paths.output("y",{{"sel",0}})==0x43,"when/else coverage or array element order differs");
    auto local=unannotatedText("local-wire",R"FIR(    input sel : UInt<1>
    output y : UInt<4>
    when sel :
      wire w : UInt<4>
      connect w,UInt<4>(7)
      connect y,w
    else : connect y,UInt<4>(9)
)FIR");
    require(local.success(),diagnostics(local)); Oracle localOracle(*local.design->findGraph("top"));
    require(localOracle.output("y",{{"sel",1}})==7 && localOracle.output("y",{{"sel",0}})==9,"conditional declaration was required outside its scope");
    auto boolean=unannotatedText("boolean-coverage",R"FIR(    input sel : UInt<1>
    output y : UInt<4>
    output typed : UInt<4>
    when sel : connect y,UInt<4>(3)
    when not(sel) : connect y,UInt<4>(7)
    when head(UInt<2>(2),1) : connect typed,UInt<4>(1)
    else : connect typed,UInt<4>(2)
    when head(UInt<3>(2),1) : connect typed,UInt<4>(3)
    else : connect typed,UInt<4>(4)
)FIR");
    require(boolean.success(),diagnostics(boolean)); Oracle booleanOracle(*boolean.design->findGraph("top"));
    require(booleanOracle.output("y",{{"sel",1}})==3 && booleanOracle.output("y",{{"sel",0}})==7,"complementary predicates did not cover a complete driver");
    require(booleanOracle.output("typed",{{"sel",0}})==4,"guard identity ignored FIRRTL literal width");
    error("shape-mismatch","    input a : UInt<2>[2]\n    output b : UInt<2>[3]\n    connect b,a\n","lengths do not match",6);
    error("dynamic-sign","    input a : UInt<2>[2]\n    input i : SInt<1>\n    node n = a[i]\n","index must have UInt",6);
    error("static-oob","    input a : UInt<2>[2]\n    node n = a[2]\n","static Vector index",5);
    error("nonpassive-node","    input a : {flip x : UInt<2>}\n    node n = a\n","passive type",5);
    error("name-collision","    input a : {x : UInt<2>}\n    wire a__DOT__x : UInt<2>\n    connect a__DOT__x,UInt<2>(0)\n","name collision",5);
    error("missing-element","    output a : UInt<2>[2]\n    connect a[0],UInt<2>(0)\n","not fully initialized",4);
    error("unknown-field","    input a : {x : UInt<2>}\n    node n = a.z\n","unknown Bundle field",5);
    error("bundle-order","    input a : {x : UInt<2>, y : UInt<2>}\n    output b : {y : UInt<2>, x : UInt<2>}\n    connect b,a\n","field order",6);
    error("aggregate-ground-op","    input a : UInt<2>[2]\n    node n = eq(a,a)\n","ground operands",5);
}
void accessSize() {
    std::size_t previous=0;
    for(const auto extent : {32,4096}) {
        auto result=unannotatedText("access-"+std::to_string(extent),"    input a : UInt<1>["+std::to_string(extent)+"]\n    input i : UInt<13>\n    output y : UInt<1>\n    node n = a[i]\n    connect y,n\n");
        require(result.success(),diagnostics(result)); auto& graph=*result.design->findGraph("top");
        require(count(graph,::wolvrix::lib::dialect::grh::op::sliceArray)==1 && count(graph,::wolvrix::lib::dialect::grh::op::eq)==0,"dynamic read expanded into per-slot decoding");
        if(previous) require(graph.operations().size()==previous,"dynamic read operation count scales with array extent");
        previous=graph.operations().size(); run(*result.design,std::make_unique<tx::GrhVerifyPass>());
    }
}
void firtoolVectorSelection() {
    const auto body = R"FIR(    input lanes : UInt<4>[3]
    input addr : UInt<3>
    input write : UInt<1>
    input data : UInt<4>
    output result : UInt<4>
    output rows : UInt<4>[3][3]
    connect result, lanes[addr]
    invalidate rows
    connect rows[2][1], UInt<4>(9)
    when write :
      connect rows[0][addr], data
      connect rows[0][bits(addr, 1, 0)], data
      connect rows[1][addr], data
      connect rows[2][addr], data
)FIR";
    auto result = unannotatedText("firtool-vector", body, ingest::FirrtlInvalidPolicy::Firtool);
    require(result.success(), diagnostics(result));
    valid(*result.design);
    const auto& graph = *result.design->findGraph("top");
    require(std::get<std::string>(*graph.metadata("firrtl.invalidPolicy")) == "firtool", "lost invalid policy");
    Oracle oracle(graph);
    for (unsigned addr = 0; addr < 8; ++addr) for (unsigned write = 0; write < 2; ++write) {
        const std::map<std::string, uint64_t> input{{"lanes", 0x321}, {"addr", addr}, {"write", write}, {"data", 7}};
        const auto lane = addr & 3;
        require(oracle.output("result", input) == (lane == 3 ? 1 : lane + 1), "wrong padded read");
        const auto rows = oracle.output("rows", input);
        require((rows & 0xffffff) == 0x777777, "invalid lanes retained a synthetic zero fallback");
        require(((rows >> 28) & 15) == (write && addr == 1 ? 7 : 9), "dynamic write clobbered a defined lane");
    }
}
void constantIndexBounds() {
    const std::string body = R"FIR(    input a : UInt<4>[2][2]
    input i : UInt<2>
    input data : UInt<4>
    output exactOut : UInt<4>
    output rowOut : UInt<4>[2]
    output selectedOut : UInt<4>
    output missingOut : UInt<4>
    output matrixOut : UInt<4>[2][2]
    node exact = a[1][0]
    node row = a[1]
    node selected = a[UInt<2>(1)][i]
    node missing = a[UInt<2>(2)][i]
    wire w : UInt<4>[2][2]
    connect w, a
    connect w[UInt<2>(2)][i], UInt<4>(15)
    connect w[UInt<2>(1)][i], data
    connect exactOut, exact
    connect rowOut, row
    connect selectedOut, selected
    connect missingOut, missing
    connect matrixOut, w
)FIR";
    for (const auto policy : {ingest::FirrtlInvalidPolicy::Unknown, ingest::FirrtlInvalidPolicy::Zero}) {
        auto result = unannotatedText("constant-index-bounds", body, policy);
        require(result.success(), diagnostics(result));
        auto& graph = *result.design->findGraph("top");
        // The selected dynamic read needs one explicit bounds check. F30 keeps
        // write bounds semantics inside CombArrayUpdate, with no extra comparison.
        require(count(graph, ::wolvrix::lib::dialect::grh::op::lt) == 1, "constant indices or array writes created runtime bounds checks");
        const auto comparison = std::find_if(graph.operations().begin(), graph.operations().end(),
            [&](const auto operation) { return graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::lt; });
        require(graph.opOperands(*comparison)[0] == graph.inputPortValue("i"),
                "constant index, rather than the remaining dynamic read, emitted a bounds check");
        require(count(graph, ::wolvrix::lib::dialect::grh::op::combArrayUpdate) == 1 && count(graph, ::wolvrix::lib::dialect::grh::op::shl) == 0 &&
                count(graph, ::wolvrix::lib::dialect::grh::op::mul) == 0, "mixed-index write regressed to packed bounds/offset arithmetic");
        const auto update = std::find_if(graph.operations().begin(), graph.operations().end(),
            [&](const auto operation) { return graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate; });
        require(std::get<std::vector<int64_t>>(*graph.getOperation(*update).attr("indexCounts")) ==
                std::vector<int64_t>{2}, "constant OOB group was retained or mixed-rank write lost its coordinates");
        const auto missingRoot = graph.valueDef(graph.findValue("missing"));
        const auto missingValue = graph.opOperands(missingRoot)[0];
        require(graph.opKind(graph.valueDef(missingValue)) == ::wolvrix::lib::dialect::grh::op::constant &&
            std::get<std::string>(*graph.getOperation(graph.valueDef(missingValue)).attr("constValue")) ==
                (policy == ingest::FirrtlInvalidPolicy::Unknown ? "4'bx" : "4'b0"),
            "constant out-of-bounds read did not use the selected invalid policy");
        run(*result.design, std::make_unique<tx::GrhVerifyPass>()); node::requireValid(graph);
        auto restored = roundTrip(*result.design);
        for (const auto* candidate : {&graph, restored.findGraph("top")}) {
            Oracle oracle(*candidate);
            for (unsigned value : {0x1234u, 0xabcdu}) for (unsigned i = 0; i < 4; ++i) {
                const auto outputs = std::map<std::string, uint64_t>{{"a", value}, {"i", i}, {"data", 9}};
                const auto expected = i < 2 ? (value & ~(15u << (8 + 4*i))) | (9u << (8 + 4*i)) : value;
                require(oracle.output("exactOut", outputs) == ((value >> 8) & 15) &&
                    oracle.output("rowOut", outputs) == (value >> 8) &&
                    oracle.output("selectedOut", outputs) == (i < 2 ? (value >> (8 + 4*i)) & 15 : 0) &&
                    oracle.output("missingOut", outputs) == 0 && oracle.output("matrixOut", outputs) == expected,
                    "constant/mixed indices changed partial shape, invalid reads or no-op writes");
            }
        }
    }
    auto assignment = unannotatedText("unmasked-wire", "    input a : UInt<4>\n    output y : UInt<4>\n    connect y, a\n");
    require(assignment.success(), diagnostics(assignment));
    const auto& graph = *assignment.design->findGraph("top");
    for (const auto op : graph.operations()) if (graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::constant)
        require(std::get<std::string>(*graph.getOperation(op).attr("constValue")) != "4'b1111",
            "ordinary wire assignment created an unused memory write mask");
}
void inferredAlias() {
    const auto path=artifact("firrtl-fixtures")/"inferred-alias.fir";
    std::ofstream(path)<<R"FIR(FIRRTL version 6.0.0
circuit top :
  type Word = UInt
  public module top :
    input a : UInt<3>
    input b : UInt<7>
    output y : UInt[2]
    wire w : Word[2]
    connect w[0],a
    connect w[1],b
    connect y,w
)FIR";
    auto result=read(path, false); require(result.success(),diagnostics(result)); auto& graph=*result.design->findGraph("top");
    shape(graph,"w",14,{2}); shape(graph,"y",14,{2});
    require(result.modules[0].ports[2].elementWidth==7 && !result.modules[0].ports[2].requiresTypeResolution,"inferred array signature used total width as element width");
    Oracle oracle(graph); require(oracle.output("y",{{"a",7},{"b",79}})==((79<<7)|7),"alias/vector element widths were not shared and inferred");
}
void elementDependencies() {
    auto result = unannotatedText("array-element-dependencies", R"FIR(    input a : UInt<4>
    input b : UInt<4>
    output y : UInt<1>[2][2]
    wire matrix : UInt<1>[2][2]
    connect matrix[0][0], UInt<1>(0)
    connect matrix[0][1], lt(a,b)
    connect matrix[1][0], not(matrix[0][1])
    connect matrix[1][1], UInt<1>(0)
    connect y, matrix
)FIR");
    require(result.success(), diagnostics(result));
    auto restored = roundTrip(*result.design);
    for (const auto* source : {&*result.design, &restored}) {
        const auto& graph = *source->findGraph("top");
        shape(graph, "y", 4, {2, 2});
        require(graph.metadata("firrtl.pendingCombLoopCheck").has_value(),
                "post-flatten cycle-analysis deferral was lost before publication");
        valid(*source);
        auto evaluated = oracleCopy(*source);
        Oracle oracle(*evaluated.findGraph("top"));
        for (unsigned a = 0; a < 16; ++a) for (unsigned b = 0; b < 16; ++b)
            require(oracle.output("y", {{"a", a}, {"b", b}}) == (a < b ? 2 : 4),
                "acyclic element dependencies changed while preserving arrays");
    }
    auto cycle = unannotatedText("real-array-cycle", R"FIR(    output y : UInt<1>[2]
    connect y[0], not(y[1])
    connect y[1], not(y[0])
)FIR");
    requireCycleRejectedAfterFlatten(cycle,
        "range analysis accepted a real array element cycle");
}
void conditionalElementDependencies() {
    auto result = unannotatedText("conditional-array-element-dependencies", R"FIR(    input initial : UInt<1>[24]
    input outer : UInt<1>
    input a : UInt<1>
    input b : UInt<1>
    input c : UInt<1>
    output y : UInt<1>[24]
    wire flags : UInt<1>[24]
    connect flags, initial
    when outer :
      connect flags[13], a
      connect flags[21], b
      connect flags[5], c
      node selected = or(or(flags[13],flags[21]),flags[5])
      when selected : connect flags[4], UInt<1>(0)
    else :
      connect flags[13], UInt<1>(0)
      connect flags[21], UInt<1>(0)
      connect flags[4], UInt<1>(0)
      connect flags[5], UInt<1>(0)
      connect flags[19], a
    connect flags[3], b
    connect y, flags
)FIR");
    require(result.success(), diagnostics(result));
    auto restored = roundTrip(*result.design);
    require(restored.findGraph("top")->metadata("firrtl.pendingCombLoopCheck") ==
            result.design->findGraph("top")->metadata("firrtl.pendingCombLoopCheck"),
            "JSON roundtrip changed conditional-array cycle-analysis deferral");
    const auto check = [&](const ::wolvrix::lib::core::Design& design) {
        const auto& graph = *design.findGraph("top");
        shape(graph, "y", 24, {24});
        Oracle oracle(graph);
        for (unsigned initial : {0u, 0xffffffu, 0xa5c39fu, 0x1b72e4u})
            for (unsigned bits = 0; bits < 16; ++bits) {
                const unsigned outer = bits & 1, a = (bits >> 1) & 1;
                const unsigned b = (bits >> 2) & 1, c = (bits >> 3) & 1;
                unsigned expected = initial;
                const auto set = [&](unsigned index, unsigned value) {
                    expected = (expected & ~(1u << index)) | (value << index);
                };
                if (outer) {
                    set(13, a); set(21, b); set(5, c);
                    if (a || b || c) set(4, 0);
                } else {
                    set(13, 0); set(21, 0); set(4, 0); set(5, 0); set(19, a);
                }
                set(3, b);
                require(oracle.output("y", {{"initial", initial}, {"outer", outer}, {"a", a}, {"b", b}, {"c", c}}) == expected,
                    "conditional partial connect introduced dependencies on untouched array elements");
            }
    };
    for (const auto* source : {&*result.design, &restored}) {
        shape(*source->findGraph("top"), "y", 24, {24});
        valid(*source);
        auto evaluated = oracleCopy(*source);
        check(evaluated);
        if (source == &restored) {
            run(evaluated, std::make_unique<tx::SimplifyPass>()); valid(evaluated); check(evaluated);
        }
    }
    for (unsigned high : {5u, 10u}) {
        auto unknown = unannotatedText("unknown-conditional-element", std::string(R"FIR(    output y : UInt<4>[2]
    wire condition : UInt<1>
    invalidate condition
    connect y[0], UInt<4>(5)
    connect y[1], UInt<4>()FIR") + std::to_string(high) + R"FIR()
    when condition : connect y[1], UInt<4>(5)
)FIR", ingest::FirrtlInvalidPolicy::Unknown);
        require(unknown.success(), diagnostics(unknown));
        tx::ConstantFoldOptions options;
        options.xFold = tx::ConstantFoldOptions::XFoldMode::Propagate;
        run(*unknown.design, std::make_unique<tx::ConstantFoldPass>(options));
        const auto& graph = *unknown.design->findGraph("top");
        const auto output = graph.outputPortValue("y");
        const auto operation = graph.valueDef(output);
        require(graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::constant, "four-state conditional fixture did not fold");
        const auto merged = slang::SVInt::fromString(std::get<std::string>(*graph.getOperation(operation).attr("constValue")));
        require(merged.slice(3, 0).as<uint64_t>() == 5 &&
            (high == 5 ? merged.as<uint64_t>() == 0x55 : merged.slice(7, 4).hasUnknown()),
            "unknown partial-write guard changed untouched bits or lost the written slice's merge");
    }
    auto cycle = unannotatedText("real-conditional-array-cycle", R"FIR(    output y : UInt<1>[2]
    connect y[0], UInt<1>(1)
    connect y[1], UInt<1>(0)
    when y[0] : connect y[0], UInt<1>(0)
)FIR");
    requireCycleRejectedAfterFlatten(cycle,
        "conditional partial connect hid a real dependency on its own destination");
}

void conditionalInvalidate() {
    constexpr auto body = R"FIR(    input select : UInt<1>
    input ready : UInt<1>
    input req : {vaddr : UInt<8>, data : SInt<8>}
    output payload : {valid : UInt<1>, vaddr : UInt<8>, data : SInt<8>, lateVaddr : UInt<8>, lateZero : UInt<8>}
    output fire : UInt<1>
    output zeroDefault : UInt<8>
    output invalidDefault : UInt<8>
    output overwritten : UInt<8>
    output allInvalid : UInt<8>
    connect payload.valid, UInt<1>(0)
    invalidate payload.vaddr
    invalidate payload.data
    when select :
      connect payload.valid, UInt<1>(1)
      invalidate payload.vaddr
      connect payload.vaddr, req.vaddr
      connect payload.data, req.data
      connect payload.lateVaddr, req.vaddr
      connect payload.lateZero, req.vaddr
    else :
      invalidate payload.lateVaddr
      invalidate payload.lateZero
      connect payload.lateZero, UInt<8>(0)
    connect fire, and(payload.valid, ready)
    connect zeroDefault, UInt<8>(0)
    when select : connect zeroDefault, req.vaddr
    connect invalidDefault, req.vaddr
    when select : invalidate invalidDefault
    invalidate overwritten
    when select :
      connect overwritten, req.vaddr
    else :
      connect overwritten, UInt<8>(7)
    invalidate allInvalid
    when select : invalidate allInvalid
)FIR";
    for (const auto policy : {ingest::FirrtlInvalidPolicy::Unknown, ingest::FirrtlInvalidPolicy::Zero}) {
        auto result = text("conditional-invalidate", body, policy);
        require(result.success(), diagnostics(result));
        auto& graph = *result.design->findGraph("top");
        node::requireValid(graph);
        const auto vaddr = graph.inputPortValue("req__DOT__vaddr");
        for (const auto name : {"payload__DOT__vaddr", "payload__DOT__lateVaddr"}) {
            const auto assignment = graph.valueDef(graph.outputPortValue(name));
            require(graph.opKind(assignment) == ::wolvrix::lib::dialect::grh::op::assign && graph.opOperands(assignment)[0] == vaddr,
                    std::string(name) + " did not directly connect across an explicit invalid branch");
            const auto references = graph.semanticBoundaryUsesForOperation(assignment);
            require(references.size() == 1 && references.front().value == vaddr &&
                    references.front().operandIndex == 0, "direct connection lost its named source");
        }
        const auto fallback = graph.valueDef(graph.opOperands(graph.valueDef(graph.outputPortValue("allInvalid")))[0]);
        require(graph.opKind(fallback) == ::wolvrix::lib::dialect::grh::op::constant &&
                std::get<std::string>(*graph.getOperation(fallback).attr("constValue")) ==
                    (policy == ingest::FirrtlInvalidPolicy::Unknown ? "8'bx" : "8'b0"),
                "fully invalid output lost its selected fallback");
        Oracle oracle(graph);
        for (unsigned select : {0u, 1u}) for (unsigned ready : {0u, 1u}) {
            const std::map<std::string, uint64_t> inputs{
                {"select", select}, {"ready", ready}, {"req__DOT__vaddr", 0x35}, {"req__DOT__data", 0xf1}};
            require(oracle.output("payload__DOT__vaddr", inputs) == 0x35 &&
                    oracle.output("payload__DOT__data", inputs) == 0xf1 &&
                    oracle.output("invalidDefault", inputs) == 0x35,
                    "conditional invalidate selected the wrong data");
            require(oracle.output("fire", inputs) == (select && ready) &&
                    oracle.output("zeroDefault", inputs) == (select ? 0x35u : 0u) &&
                    oracle.output("payload__DOT__lateZero", inputs) == (select ? 0x35u : 0u) &&
                    oracle.output("overwritten", inputs) == (select ? 0x35u : 7u),
                    "invalidate affected a handshake or a defined branch");
        }
    }
}
void conditionalArrayInvalidate() {
    constexpr auto body = R"FIR(    input refill : UInt<1>
    input overwrite : UInt<1>
    input index : UInt<2>
    input value : UInt<2>
    input other : UInt<2>
    input row : UInt<2>[2]
    output values : UInt<2>[2][4]
    output mixed : UInt<2>[2][4]
    output invalidOnly : UInt<2>[2]
    output late : {last : UInt<2>, denied : UInt<2>}[2]
    when refill :
      connect late[0].last, value
      connect late[0].denied, value
    else :
      invalidate late[0].last
      connect late[0].denied, UInt<2>(0)
    when overwrite :
      connect late[1].last, other
      connect late[1].denied, other
    else :
      invalidate late[1].last
      connect late[1].denied, UInt<2>(0)
    invalidate values
    connect values[3][0], UInt<2>(0)
    invalidate values[3][1]
    when refill : connect values[3][1], value
    when overwrite : connect values[3], row
    invalidate mixed
    when refill : connect mixed[3][1], value
    when overwrite : connect mixed[index], row
    when refill : connect mixed[3][0], value
    invalidate invalidOnly
    when refill : invalidate invalidOnly[1]
)FIR";
    for (const auto policy : {ingest::FirrtlInvalidPolicy::Unknown, ingest::FirrtlInvalidPolicy::Zero}) {
        auto result = unannotatedText("conditional-array-invalidate", body, policy);
        require(result.success(), diagnostics(result));
        valid(*result.design);
        const auto& graph = *result.design->findGraph("top");
        const auto fallback = graph.valueDef(graph.opOperands(graph.valueDef(graph.outputPortValue("invalidOnly")))[0]);
        require(graph.opKind(fallback) == ::wolvrix::lib::dialect::grh::op::assign, "invalid array lost its packed type view");
        const auto packed = graph.valueDef(graph.opOperands(fallback)[0]);
        require(graph.opKind(packed) == ::wolvrix::lib::dialect::grh::op::concat, "array invalidate lost its separate fallback pieces");
        const auto high = graph.valueDef(graph.opOperands(packed)[0]);
        require(graph.opKind(high) == ::wolvrix::lib::dialect::grh::op::constant &&
                std::get<std::string>(*graph.getOperation(high).attr("constValue")) ==
                    (policy == ingest::FirrtlInvalidPolicy::Unknown ? "2'bx" : "2'b0"),
                "fully invalid array element lost its selected fallback");
        Oracle oracle(graph);
        const unsigned value = 3, row = 9;
        for (unsigned flags = 0; flags < 4; ++flags) for (unsigned index = 0; index < 4; ++index) {
            const bool refill = flags & 1, overwrite = flags & 2;
            const std::map<std::string, uint64_t> inputs{
                {"refill", refill}, {"overwrite", overwrite}, {"index", index},
                {"value", value}, {"other", 2}, {"row", row}};
            unsigned expectedMixed = value << 14;
            if (overwrite) {
                const auto shift = index * 4;
                expectedMixed = (expectedMixed & ~(15u << shift)) | (row << shift);
            }
            if (refill) expectedMixed = (expectedMixed & ~(3u << 12)) | (value << 12);
            require(oracle.output("values", inputs) == ((overwrite ? row : value << 2) << 12) &&
                    oracle.output("mixed", inputs) == expectedMixed,
                    "array invalidate changed an adjacent zero, a defined overwrite, or dynamic write priority");
            require(oracle.output("late__DOT__last", inputs) == (2u << 2 | value) &&
                    oracle.output("late__DOT__denied", inputs) == ((overwrite ? 2u : 0u) << 2 | (refill ? value : 0u)),
                    "late array invalidation retained a fallback or changed an explicit zero branch");
        }
    }
}
void denseStaticWrites() {
    constexpr int lanes = 256;
    std::string body = "    input a : UInt<1>\n    output y : UInt<1>[256]\n";
    for (int i = 0; i < lanes; ++i)
        body += "    connect y[" + std::to_string(i) + "], a\n";
    auto result = unannotatedText("dense-static-writes", body);
    require(result.success(), diagnostics(result));
    valid(*result.design);
    const auto* graph = result.design->findGraph("top");
    std::size_t operands = 0;
    for (const auto op : graph->operations())
        if (graph->opKind(op) == ::wolvrix::lib::dialect::grh::op::concat)
            operands += graph->opOperands(op).size();
    require(operands <= 2 * lanes, "dense writes retained intermediate whole-array concatenations");

    // Like ToAXI4, replace successive elements but keep the last original lane.
    body = "    input base : UInt<7>[1024]\n    input a : UInt<7>\n"
           "    output y : UInt<7>[1024]\n    connect y, base\n";
    for (int i = 0; i < 1023; ++i)
        body += "    connect y[" + std::to_string(i) + "], a\n";
    auto dense = unannotatedText("dense-static-tail", body);
    require(dense.success(), diagnostics(dense));
    valid(*dense.design);
    const auto& tail = *dense.design->findGraph("top");
    namespace grh = ::wolvrix::lib::dialect::grh;
    require(count(tail, grh::op::sliceStatic) == 1 && count(tail, grh::op::arrayCreate) == 1 &&
            count(tail, grh::op::concat) == 0, "dense vector retained a shift chain or pack/unpack");
    for (const auto op : tail.operations()) {
        if (tail.opKind(op) != grh::op::arrayCreate) continue;
        const auto args = tail.opOperands(op);
        require(args.size() == 1024 && args.front() == args[1022] &&
                tail.opKind(tail.valueDef(args.back())) == grh::op::sliceStatic,
                "dense vector changed lane order");
    }
    body = "    input base : UInt<7>[1024]\n    input a : UInt<7>\n"
           "    output y : UInt<7>[1024]\n    connect y, base\n"
           "    connect y[1023], a\n";
    for (int i = 0; i < 768; ++i)
        body += "    connect y[" + std::to_string(i) + "], a\n";
    auto gap = unannotatedText("dense-static-gap", body);
    require(gap.success(), diagnostics(gap));
    valid(*gap.design);
    const auto& middle = *gap.design->findGraph("top");
    require(count(middle, grh::op::sliceArray) == 255 && count(middle, grh::op::arrayCreate) == 1 &&
            count(middle, grh::op::concat) == 0 && count(middle, grh::op::sliceStatic) == 0,
            "dense vector repacked the surviving range");
}
void pendingStaticWrites() {
    auto result = unannotatedText("pending-static-writes", R"FIR(    input i : UInt<1>
    input en : UInt<1>
    input replacement : UInt<4>[2]
    output y : UInt<4>[2]
    connect y[0], UInt<4>(1)
    connect y[1], UInt<4>(2)
    when en : connect y, replacement
    connect y[0], UInt<4>(3)
    connect y[i], UInt<4>(4)
)FIR");
    require(result.success(), diagnostics(result));
    valid(*result.design);
    Oracle oracle(*result.design->findGraph("top"));
    for (unsigned en : {0u, 1u})
        for (unsigned index : {0u, 1u})
            require(oracle.output("y", {{"en", en}, {"i", index}, {"replacement", 0x65}}) ==
                    (index ? 0x43 : en ? 0x64 : 0x24),
                    "conditional or dynamic update lost earlier static writes");
}
void guardedPieceRanges() {
    auto result = unannotatedText("guarded-piece-ranges", R"FIR(    input initial : SInt<4>[2][3]
    input row : SInt<4>[2]
    input first : SInt<4>
    input last : SInt<4>
    input rowEnable : UInt<1>
    input lastEnable : UInt<1>
    input otherEnable : UInt<1>
    output y : SInt<4>[2][3]
    wire values : SInt<4>[2][3]
    connect values, initial
    connect values[1][0], first
    when rowEnable : connect values[1], row
    when lastEnable : connect values[1][1], last
    when otherEnable : connect values[0], row
    connect y, values
)FIR");
    require(result.success(), diagnostics(result));
    valid(*result.design);
    auto restored = roundTrip(*result.design);
    for (const auto* graph : {result.design->findGraph("top"), restored.findGraph("top")}) {
        shape(*graph, "y", 24, {3, 2});
        bool multiPiecePrior = false;
        for (const auto op : graph->operations()) {
            if (graph->opKind(op) != ::wolvrix::lib::dialect::grh::op::mux || graph->opResults(op).size() != 1) continue;
            const auto width = graph->valueWidth(graph->opResults(op)[0]);
            if (width != 4 && width != 8) continue;
            const auto prior = graph->opOperands(op)[2];
            const auto producer = graph->valueDef(prior);
            if (width == 8 && producer && graph->opKind(producer) == ::wolvrix::lib::dialect::grh::op::concat &&
                graph->opOperands(producer).size() > 1) multiPiecePrior = true;
            std::vector<::wolvrix::lib::core::ValueId> pending{prior};
            std::unordered_set<::wolvrix::lib::core::ValueId, ::wolvrix::lib::core::ValueIdHash> visited;
            while (!pending.empty()) {
                const auto value = pending.back(); pending.pop_back();
                if (!visited.insert(value).second) continue;
                const auto definition = graph->valueDef(value);
                if (!definition) continue;
                require(graph->opKind(definition) != ::wolvrix::lib::dialect::grh::op::concat || graph->valueWidth(value) < 24,
                        "guarded partial write kept a historical whole-array concat in its prior value");
                for (const auto operand : graph->opOperands(definition)) pending.push_back(operand);
            }
        }
        require(multiPiecePrior, "guarded whole-row overwrite did not exercise a prior range spanning pieces");
        Oracle oracle(*graph);
        for (const uint64_t initial : {UINT64_C(0), UINT64_C(0x654321), UINT64_C(0xabcdef), UINT64_C(0xffffff)})
            for (const unsigned row : {0u, 0x81u, 0xf7u, 0xffu})
                for (const unsigned first : {0u, 7u, 8u, 15u}) for (unsigned flags = 0; flags < 8; ++flags) {
                    const unsigned last = first ^ 9;
                    uint64_t expected = (initial & ~UINT64_C(0xf00)) | (uint64_t(first) << 8);
                    if (flags & 1) expected = (expected & ~UINT64_C(0xff00)) | (uint64_t(row) << 8);
                    if (flags & 2) expected = (expected & ~UINT64_C(0xf000)) | (uint64_t(last) << 12);
                    if (flags & 4) expected = (expected & ~UINT64_C(0xff)) | row;
                    const std::map<std::string, uint64_t> inputs{{"initial", initial}, {"row", row},
                        {"first", first}, {"last", last}, {"rowEnable", flags & 1},
                        {"lastEnable", (flags >> 1) & 1}, {"otherEnable", (flags >> 2) & 1}};
                    require(oracle.output("y", inputs) == expected,
                            "guarded overlapping signed writes changed a multi-piece prior range or priority");
                }
    }
}
void mixedStaticDynamicPieceRanges() {
    auto result = unannotatedText("mixed-static-dynamic-piece-ranges", R"FIR(    input initial : UInt<4>[2][3]
    input row : UInt<4>[2]
    input cell : UInt<4>
    input index : UInt<2>
    input dynamicEnable : UInt<1>
    input staticEnable : UInt<1>
    output dynamicFirst : UInt<4>[2][3]
    output staticFirst : UInt<4>[2][3]
    wire beforeStatic : UInt<4>[2][3]
    wire beforeDynamic : UInt<4>[2][3]
    connect beforeStatic, initial
    when dynamicEnable : connect beforeStatic[index], row
    when staticEnable : connect beforeStatic[1][0], cell
    connect dynamicFirst, beforeStatic
    connect beforeDynamic, initial
    when staticEnable : connect beforeDynamic[1][0], cell
    when dynamicEnable : connect beforeDynamic[index], row
    connect staticFirst, beforeDynamic
)FIR");
    require(result.success(), diagnostics(result));
    valid(*result.design);
    auto restored = roundTrip(*result.design);
    for (const auto* graph : {result.design->findGraph("top"), restored.findGraph("top")}) {
        Oracle oracle(*graph);
        for (const uint64_t initial : {UINT64_C(0), UINT64_C(0x654321), UINT64_C(0xabcdef), UINT64_C(0xffffff)})
            for (const unsigned row : {0u, 0x81u, 0xf7u, 0xffu}) for (unsigned index = 0; index < 4; ++index)
                for (unsigned flags = 0; flags < 4; ++flags) {
                    const unsigned cell = row ^ (row >> 4) ^ 9;
                    const auto dynamicWrite = [&](uint64_t value) {
                        return (flags & 1) && index < 3 ?
                            (value & ~(UINT64_C(0xff) << (8 * index))) | (uint64_t(row) << (8 * index)) : value;
                    };
                    const auto staticWrite = [&](uint64_t value) {
                        return flags & 2 ? (value & ~UINT64_C(0xf00)) | (uint64_t(cell & 15) << 8) : value;
                    };
                    const std::map<std::string, uint64_t> inputs{{"initial", initial}, {"row", row},
                        {"cell", cell}, {"index", index}, {"dynamicEnable", flags & 1},
                        {"staticEnable", (flags >> 1) & 1}};
                    require(oracle.output("dynamicFirst", inputs) == staticWrite(dynamicWrite(initial)) &&
                            oracle.output("staticFirst", inputs) == dynamicWrite(staticWrite(initial)),
                            "static/dynamic piece transitions changed write priority or out-of-range behavior");
                }
    }
}
}
int main() {
    const auto stage = [](const char* name, auto function) {
        std::cerr << "[firrtl-aggregate] " << name << '\n';
        function();
    };
    try {
        stage("geometry", geometry);
        stage("denseStaticWrites", denseStaticWrites);
        stage("pendingStaticWrites", pendingStaticWrites);
        stage("flowsAndCoverage", flowsAndCoverage);
        stage("accessSize", accessSize);
        stage("constantIndexBounds", constantIndexBounds);
        stage("firtoolVectorSelection", firtoolVectorSelection);
        stage("inferredAlias", inferredAlias);
        stage("elementDependencies", elementDependencies);
        stage("conditionalElementDependencies", conditionalElementDependencies);
        stage("conditionalInvalidate", conditionalInvalidate);
        stage("conditionalArrayInvalidate", conditionalArrayInvalidate);
        stage("guardedPieceRanges", guardedPieceRanges);
        stage("mixedStaticDynamicPieceRanges", mixedStaticDynamicPieceRanges);
        return 0;
    }
    catch(const std::exception& error) { std::cerr<<error.what()<<'\n'; return 1; }
}
