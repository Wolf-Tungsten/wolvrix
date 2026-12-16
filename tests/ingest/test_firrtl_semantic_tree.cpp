#include "firrtl_test_fixture.hpp"
#include "dialect/grh/ops.hpp"
#include "core/load.hpp"
#include "core/store.hpp"
#include "transform/comb_loop_elim.hpp"
#include "transform/hier_flatten.hpp"
#include "transform/pass_factory.hpp"
#include "transform/semantic_exchange.hpp"

#include <fstream>
#include <unordered_set>

namespace {
using namespace firrtl_test;

::wolvrix::lib::core::SemanticId nodeAt(const ::wolvrix::lib::core::Graph& graph, const std::vector<std::string>& path) {
    const auto* tree = graph.semanticTree();
    require(tree, "missing SemanticTree");
    ::wolvrix::lib::core::SemanticId found = 0;
    for (const auto id : tree->nodeIds()) {
        if (tree->path(id) != path) continue;
        require(!found, "duplicate semantic Node path");
        found = id;
    }
    require(found, "missing semantic Node: " + ::wolvrix::lib::core::SemanticTree::qualifiedName(path));
    return found;
}

::wolvrix::lib::core::SemanticId flatNode(const ::wolvrix::lib::core::Graph& graph, const std::vector<std::string>& path) {
    const auto* tree = graph.semanticTree();
    const auto qualified = ::wolvrix::lib::core::SemanticTree::qualifiedName(path);
    for (const auto id : tree->nodeIds())
        if (tree->node(id).parent == tree->root() && tree->name(id) == qualified) return id;
    throw std::runtime_error("missing flattened semantic Node: " + qualified);
}

bool owns(const ::wolvrix::lib::core::Graph& graph, ::wolvrix::lib::core::OperationId operation, ::wolvrix::lib::core::SemanticId node) {
    const auto ids = graph.opSemanticIds(operation);
    return std::find(ids.begin(), ids.end(), node) != ids.end();
}

std::size_t membersOfKind(const ::wolvrix::lib::core::Graph& graph, ::wolvrix::lib::core::SemanticId node, ::wolvrix::lib::core::OperationKind kind) {
    const auto members = graph.semanticNodeOperations(node);
    return std::count_if(members.begin(), members.end(), [&](const auto op) { return graph.opKind(op) == kind; });
}

void requireCovered(const ::wolvrix::lib::core::Graph& graph) {
    const auto* tree = graph.semanticTree();
    require(tree, "semantic coverage requires a SemanticTree");
    const auto errors = graph.validateSemanticTree();
    require(errors.empty(), errors.empty() ? "" : errors.front());
    require(graph.semanticBindings().empty(), "FIRRTL still creates the retired binding schema");
    std::unordered_set<::wolvrix::lib::core::OperationId, ::wolvrix::lib::core::OperationIdHash> covered;
    for (const auto id : tree->nodeIds()) {
        require(tree->pathContains(tree->node(id).parent), "Node parent is not a Path");
        for (const auto op : graph.semanticNodeOperations(id)) {
            require(owns(graph, op, id), "Node membership and op reverse index disagree");
            covered.insert(op);
        }
        for (const auto value : graph.semanticNodeAnchors(id)) {
            const auto ids = graph.valueSemanticIds(value);
            require(std::find(ids.begin(), ids.end(), id) != ids.end(), "anchor reverse index disagrees");
        }
    }
    for (const auto op : graph.operations())
        require(covered.contains(op), "unowned FIRRTL op: " + std::string(::wolvrix::lib::core::toString(graph.opKind(op))));
}

::wolvrix::lib::core::Design roundtrip(const ::wolvrix::lib::core::Design& design) {
    wolvrix::lib::core::StoreOptions options;
    options.jsonMode = wolvrix::lib::core::JsonPrintMode::PrettyCompact;
    const auto json = wolvrix::lib::core::StoreJson().storeToString(design, options);
    require(json.has_value(), "failed to store SemanticTree checkpoint");
    auto restored = wolvrix::lib::core::LoadJson().load(*json);
    const auto second = wolvrix::lib::core::StoreJson().storeToString(restored, options);
    require(second && *second == *json, "SemanticTree checkpoint is not byte-stable");
    for (const auto& [name, graph] : restored.graphs()) requireCovered(*graph);
    return restored;
}

::wolvrix::lib::core::Design fixture(std::string_view name, std::string_view source) {
    const auto path = artifact("firrtl-semantic-tree") / (std::string(name) + ".fir");
    std::ofstream(path) << source;
    auto result = firrtl_test::design(path);
    for (const auto& [module, graph] : result.graphs()) requireCovered(*graph);
    return result;
}

void checkNamedNodesAndPaths() {
    auto design = fixture("nodes-and-paths", R"FIR(FIRRTL version 6.0.0
circuit top :
  public module top :
    input a : {payload : SInt<8>[2], zero : UInt<0>}[2]
    output y : {payload : SInt<8>[2], zero : UInt<0>}[2]
    output q : UInt<9>
    wire empty : UInt<8>[0]
    node n = add(UInt<8>(1), UInt<8>(2))
    node alias = n
    connect y, a
    connect q, alias
)FIR");
    const auto& top = *design.findGraph("top");
    const auto* tree = top.semanticTree();
    require(tree->size() == 8, "Bundle paths or vector elements became semantic Nodes");
    require(tree->pathCount() == 3, "Bundle paths were not interned independently of Nodes");
    const auto input = nodeAt(top, {"top", "a", "payload"});
    require(top.semanticNodeOperations(input).empty(), "an input Node acquired fabricated circuitry");
    const auto anchors = top.semanticNodeAnchors(input);
    require(anchors.size() == 1 && top.valueShape(anchors.front()).size() == 2 &&
            top.valueShape(anchors.front())[0] == 2 && top.valueShape(anchors.front())[1] == 2,
            "array input is not one Node with its actual shaped value anchor");
    for (const auto& path : {std::vector<std::string>{"top", "a", "zero"},
                             std::vector<std::string>{"top", "y", "zero"},
                             std::vector<std::string>{"top", "empty"}}) {
        const auto id = nodeAt(top, path);
        require(top.semanticNodeOperations(id).empty() && top.semanticNodeAnchors(id).empty(),
                "zero-width or empty-array Node acquired a fabricated op/value");
    }
    const auto n = nodeAt(top, {"top", "n"});
    const auto alias = nodeAt(top, {"top", "alias"});
    require(membersOfKind(top, n, ::wolvrix::lib::dialect::grh::op::add) == 1 &&
            membersOfKind(top, n, ::wolvrix::lib::dialect::grh::op::constant) >= 2,
            "named expression Node does not own its actual expression implementation");
    require(top.semanticNodeOperations(alias).size() == 1 &&
            membersOfKind(top, alias, ::wolvrix::lib::dialect::grh::op::assign) == 1,
            "alias Node swallowed its named input's operations");
    roundtrip(design);
}

void checkGuardsStateAndEffects() {
    auto design = fixture("guards-state-effects", R"FIR(FIRRTL version 6.0.0
circuit top :
  public module top :
    input clock : Clock
    input reset : AsyncReset
    input syncReset : UInt<1>
    input c : UInt<1>
    input d : UInt<1>
    input a : UInt<8>
    output y : UInt<8>
    output z : UInt<8>
    regreset r : UInt<8>, clock, reset, UInt<8>(7)
    reg rv : UInt<8>[2], clock
    reg idle : UInt<8>, clock
    reg idleArray : UInt<8>[2], clock
    regreset resetOnly : UInt<8>, clock, syncReset, a
    regreset resetGuard : UInt<8>, clock, syncReset, a
    node guard_2 = and(c, d)
    connect y, a
    connect z, a
    connect rv[1], UInt<8>(3)
    when c :
      when guard_2 :
        connect y, r
        connect z, r
        connect r, UInt<8>(1)
    when d :
      connect r, UInt<8>(2)
    when not(syncReset) :
      connect resetGuard, a
    when UInt<1>(0) :
      skip
    printf(clock, c, "r=%x", r)
    assert(clock, d, c, "unexpected r")
)FIR");
    const auto& top = *design.findGraph("top");
    const auto* tree = top.semanticTree();
    const auto current = nodeAt(top, {"top", "r"});
    const auto next = nodeAt(top, {"top", "r$NEXT"});
    const auto arrayNext = nodeAt(top, {"top", "rv$NEXT"});
    const auto y = nodeAt(top, {"top", "y"}), z = nodeAt(top, {"top", "z"});
    require(current != next && tree->node(current).parent == tree->node(next).parent,
            "state current/next are not distinct leaf Nodes");
    require(membersOfKind(top, current, ::wolvrix::lib::dialect::grh::op::registerDecl) == 1 &&
            membersOfKind(top, current, ::wolvrix::lib::dialect::grh::op::registerReadPort) == 1 &&
            membersOfKind(top, current, ::wolvrix::lib::dialect::grh::op::registerWritePort) == 1,
            "current-state Node must own the declaration, read and reset write");
    require(membersOfKind(top, next, ::wolvrix::lib::dialect::grh::op::registerWritePort) == 2,
            "next-state Node must own both ordinary writers");
    require(membersOfKind(top, arrayNext, ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort) == 1,
            "array next-state Node omits the indexed writer");
    for (const auto& name : {"idle", "idleArray", "resetOnly"}) {
        const auto heldCurrent = nodeAt(top, {"top", name});
        const auto heldNext = nodeAt(top, {"top", std::string(name) + "$NEXT"});
        const auto currentAnchors = top.semanticNodeAnchors(heldCurrent);
        const auto nextAnchors = top.semanticNodeAnchors(heldNext);
        require(top.semanticNodeOperations(heldNext).empty() && currentAnchors.size() == 1 &&
                nextAnchors == currentAnchors,
                "writer-free next Node does not anchor the actual current value hold boundary");
    }
    for (const auto op : top.semanticNodeOperations(current)) {
        if (top.opKind(op) != ::wolvrix::lib::dialect::grh::op::registerWritePort) continue;
        const auto resetKind = top.getOperation(op).attr("firrtl.resetWriter");
        require(!owns(top, op, next) && resetKind && std::get<std::string>(*resetKind) == "async",
                "reset write lost its type or acquired next-state membership");
    }
    for (const auto op : top.semanticNodeOperations(next)) {
        if (top.opKind(op) != ::wolvrix::lib::dialect::grh::op::registerWritePort) continue;
        require(!owns(top, op, current) && top.opOperands(op).size() == 4 &&
                top.getOperation(op).attr("writerOrder") && top.getOperation(op).attr("eventEdge"),
                "next-state membership lost actual enable/data/clock/reset/order context");
    }
    const auto connections = wolvrix::lib::transform::semanticConnections(top);
    const auto hasDependency = [&](auto source, auto target) {
        return std::any_of(connections.connections.begin(), connections.connections.end(), [&](const auto& edge) {
            return edge.source == source && edge.target == target && edge.kind == "dependency";
        });
    };
    const auto reset = nodeAt(top, {"top", "reset"});
    const auto syncReset = nodeAt(top, {"top", "syncReset"});
    const auto resetOnly = nodeAt(top, {"top", "resetOnly"});
    const auto resetGuard = nodeAt(top, {"top", "resetGuard$NEXT"});
    require(hasDependency(reset, current) && !hasDependency(reset, next),
            "synthesized reset inputs must resolve to the current state");
    require(hasDependency(syncReset, resetOnly) && hasDependency(nodeAt(top, {"top", "a"}), resetOnly),
            "runtime reset condition and value must resolve to the current state");
    require(hasDependency(syncReset, resetGuard), "explicit next-state read of reset was lost");
    std::size_t shared = 0, effects = 0;
    for (const auto op : top.operations()) {
        if (top.opKind(op) == ::wolvrix::lib::dialect::grh::op::mux && owns(top, op, y) && owns(top, op, z)) {
            ++shared;
            require(owns(top, op, next), "cached nested guard lost a later next-state consumer");
        }
        if (top.opKind(op) != ::wolvrix::lib::dialect::grh::op::systemTask) continue;
        ++effects;
        const auto ids = top.opSemanticIds(op);
        require(ids.size() == 1 && tree->name(ids.front()).starts_with("effect@"),
                "effect task is not a member of its ordinary named leaf");
    }
    require(shared >= 2 && effects == 2, "guard sharing or effect Nodes are missing");
    require(membersOfKind(top, nodeAt(top, {"top", "guard_2"}), ::wolvrix::lib::dialect::grh::op::bitAnd) == 1,
            "generated guards replaced a legal named computation");
    for (const auto id : tree->nodeIds())
        require(!tree->name(id).starts_with("when@"), "pure control occurrence became a redundant Node");
    roundtrip(design);
}

void checkMemoryNodes() {
    auto design = fixture("memory", R"FIR(FIRRTL version 6.0.0
circuit top :
  module child :
    input clock : Clock
    input addr : UInt<2>
    output y : UInt<8>
    smem mem : UInt<8>[4]
    read mport r = mem[addr], clock
    connect y, r
  public module top :
    input clock : Clock
    input addr : UInt<2>
    output y : UInt<8>
    output z : UInt<8>
    smem mem : UInt<8>[4]
    read mport r = mem[addr], clock
    cmem emptyMemory : UInt<0>[2]
    connect y, r
    inst sub of child
    connect sub.clock, clock
    connect sub.addr, addr
    connect z, sub.y
)FIR");
    const auto& top = *design.findGraph("top");
    const auto storage = nodeAt(top, {"top", "mem", "$storage"});
    require(membersOfKind(top, storage, ::wolvrix::lib::dialect::grh::op::registerDecl) == 1 &&
            top.semanticNodeAnchors(storage).empty(), "memory storage does not directly own its actual state op");
    const auto empty = nodeAt(top, {"top", "emptyMemory", "$storage"});
    require(top.semanticNodeOperations(empty).empty(), "empty memory acquired fabricated storage");
    const auto address = nodeAt(top, {"top", "r$ADDR0"});
    const auto addressNext = nodeAt(top, {"top", "r$ADDR0$NEXT"});
    require(membersOfKind(top, address, ::wolvrix::lib::dialect::grh::op::registerDecl) == 1 &&
            membersOfKind(top, address, ::wolvrix::lib::dialect::grh::op::registerReadPort) == 1 &&
            top.semanticNodeAnchors(address).size() == 1 &&
            membersOfKind(top, addressNext, ::wolvrix::lib::dialect::grh::op::registerWritePort) == 1,
            "read-address pipeline current/next do not own their actual state implementation");
    const auto restored = roundtrip(design);
    for (const bool globalPlan : {false, true}) {
        auto flattened = restored.clone();
        tx::HierFlattenOptions options;
        options.useGlobalPlan = globalPlan;
        require(node_test::run(flattened, std::make_unique<tx::HierFlattenPass>(options)),
                "flatten failed for read-address Node naming");
        const auto& flat = *flattened.findGraph("top");
        const auto checkAddress = [&](std::vector<std::string> portPath) {
            flatNode(flat, portPath);
            portPath.push_back("$address");
            const auto current = flatNode(flat, portPath);
            portPath.back() += "$NEXT";
            const auto next = flatNode(flat, portPath);
            require(membersOfKind(flat, current, ::wolvrix::lib::dialect::grh::op::registerDecl) == 1 &&
                    membersOfKind(flat, current, ::wolvrix::lib::dialect::grh::op::registerReadPort) == 1 &&
                    membersOfKind(flat, next, ::wolvrix::lib::dialect::grh::op::registerWritePort) == 1,
                    "flattened read address current/next names lost state members");
            const auto boundary = flat.semanticBoundaryUsesForNode(current);
            require(std::any_of(boundary.begin(), boundary.end(), [next](const auto& use) {
                return use.source == next && use.kind == "state_update";
            }), "flattened delayed address lost its state update boundary");
        };
        checkAddress({"r"});
        checkAddress({"sub", "r"});
        require(!flat.metadata("firrtl.semanticReadAddressNodes"), "flatten kept source read-address metadata");
        roundtrip(flattened);
    }

    auto aggregate = fixture("memory-aggregate", R"FIR(FIRRTL version 6.0.0
circuit top :
  public module top :
    input clock : Clock
    input addr : UInt<2>
    input wa : UInt<1>
    input wb : UInt<1>
    input a : UInt<8>
    input b : UInt<8>
    output y : UInt<8>
    cmem m : {a : UInt<8>, b : UInt<8>}[3]
    rdwr mport p = m[addr], clock
    when wa :
      connect p.a, a
    when wb :
      connect p.b, b
    connect y, p.a
)FIR");
    const auto& graph = *aggregate.findGraph("top");
    require(membersOfKind(graph, nodeAt(graph, {"top", "m", "$storage", "a"}), ::wolvrix::lib::dialect::grh::op::registerDecl) == 1 &&
            membersOfKind(graph, nodeAt(graph, {"top", "m", "$storage", "b"}), ::wolvrix::lib::dialect::grh::op::registerDecl) == 1,
            "aggregate storage field Nodes are missing");
    const auto a = nodeAt(graph, {"top", "p", "a"}), b = nodeAt(graph, {"top", "p", "b"});
    require(std::any_of(graph.operations().begin(), graph.operations().end(), [&](const auto op) {
        return owns(graph, op, a) && owns(graph, op, b);
    }), "shared read/write mode implementation is not shared by its actual port Nodes");
    roundtrip(aggregate);

    auto scalar = fixture("memory-scalar-writer", R"FIR(FIRRTL version 6.0.0
circuit top :
  public module top :
    input clock : Clock
    input en : UInt<1>
    input data : UInt<8>
    output y : UInt<8>
    cmem queue : {data : UInt<8>, empty : UInt<0>}[1]
    when en :
      infer mport w = queue[UInt<1>(0)], clock
      connect w.data, data
    infer mport r = queue[UInt<1>(0)], clock
    connect y, r.data
)FIR");
    const auto& scalarGraph = *scalar.findGraph("top");
    const auto scalarStorage = nodeAt(scalarGraph, {"top", "queue", "data"});
    const auto scalarNext = nodeAt(scalarGraph, {"top", "queue", "data$NEXT"});
    nodeAt(scalarGraph, {"top", "w", "empty"});
    require(membersOfKind(scalarGraph, scalarStorage, ::wolvrix::lib::dialect::grh::op::registerDecl) == 1 &&
            membersOfKind(scalarGraph, scalarNext, ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort) == 1,
            "scalar memory current and next names do not own the actual state members");
    const auto boundary = scalarGraph.semanticBoundaryUsesForNode(scalarStorage);
    require(std::any_of(boundary.begin(), boundary.end(), [&](const auto& use) {
        return use.source == scalarNext && use.kind == "storage_write";
    }), "scalar memory writer lost its storage boundary");
    roundtrip(scalar);

    auto standard = fixture("memory-standard", R"FIR(FIRRTL version 6.0.0
circuit top :
  public module top :
    input clock : Clock
    input addr : UInt<2>
    input en : UInt<1>
    input data : UInt<8>
    output y : UInt<8>
    mem m :
      data-type => UInt<8>
      depth => 4
      reader => r
      writer => w
      read-latency => 1
      write-latency => 2
      read-under-write => old
    connect m.r.addr, addr
    connect m.r.en, en
    connect m.r.clk, clock
    connect m.w.addr, addr
    connect m.w.en, en
    connect m.w.clk, clock
    connect m.w.data, data
    connect m.w.mask, en
    connect y, m.r.data
)FIR");
    const auto& standardGraph = *standard.findGraph("top");
    require(membersOfKind(standardGraph, nodeAt(standardGraph, {"top", "m", "$storage"}),
                          ::wolvrix::lib::dialect::grh::op::registerDecl) == 1 &&
            membersOfKind(standardGraph, nodeAt(standardGraph, {"top", "m", "w", "data"}),
                          ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort) == 1,
            "standard memory ports/storage lost their actual members");
    nodeAt(standardGraph, {"top", "m", "w", "data$PIPE0$NEXT"});
    roundtrip(standard);
}

void checkMixedArrayReadsAfterDce() {
    auto design = fixture("mixed-array-reads", R"FIR(FIRRTL version 6.0.0
circuit top :
  public module top :
    input clock : Clock
    input reset : UInt<1>
    input first : UInt<1>
    input flip : UInt<1>
    input index : UInt<2>
    output selected : UInt<1>
    output direct : UInt<1>
    wire boundary : UInt<1>[2]
    connect boundary[0], first
    node inverted = xor(boundary[0], flip)
    node nextBoundary = or(inverted, reset)
    connect boundary[1], nextBoundary
    connect selected, boundary[index]
    connect direct, boundary[1]
)FIR");

    const auto runPass = [&](std::string_view name, std::initializer_list<std::string_view> options = {}) {
        std::string error;
        auto pass = tx::makePass(name, {options.begin(), options.size()}, error);
        require(bool(pass), error);
        node_test::run(design, std::move(pass));
    };
    runPass("xmr-resolve");
    runPass("hier-flatten");
    runPass("event-exemption", {"-top=top", "-clock=clock", "-reset=reset"});
    runPass("remove-singleton-state-axis");
    runPass("comb-loop-elim", {"-fail-on-true-loop"});
    runPass("split-static-array");
    runPass("dead-code-elim");
    runPass("expr-opt", {"-semantics=2state"});
    runPass("used-bits", {"-semantics=2state"});
    runPass("split-nodes", {"-semantics=2state"});
    runPass("dead-code-elim");
    runPass("constant-analysis", {"-semantics=2state"});
    runPass("dead-code-elim", {"-drop-disabled-firrtl-assertions"});
    runPass("alias-analysis");
    runPass("pattern-detect", {"-semantics=2state"});
    runPass("common-expr");
    runPass("dead-code-elim");

    namespace core = wolvrix::lib::core;
    auto& graph = *design.findGraph("top");
    core::SessionStore session;
    core::PassManagerOptions managerOptions;
    managerOptions.session = &session;
    core::PassManager manager(managerOptions);
    tx::CombLoopElimOptions loopOptions;
    loopOptions.fixFalseLoops = false;
    loopOptions.outputKey = "remaining-loops";
    manager.addPass(std::make_unique<tx::CombLoopElimPass>(loopOptions));
    core::PassDiagnostics diagnostics;
    require(manager.run(design, diagnostics).success && !diagnostics.hasError(), "Value cycle audit failed");
    const auto& reports = core::requireSessionValue<std::vector<tx::CombLoopReport>>(&session, loopOptions.outputKey);
    require(reports.empty(), "mixed array reads retained a Value cycle after fourth DCE");

    const auto connections = tx::semanticConnections(graph);
    require(connections.kindComplete.at("dependency"), "unresolved dependencies in mixed-array fixture");
    std::map<core::SemanticId, std::vector<core::SemanticId>> consumers;
    std::map<core::SemanticId, std::size_t> pending;
    for (const auto node : graph.semanticTree()->nodeIds()) pending.emplace(node, 0);
    for (const auto& edge : connections.connections) {
        if (edge.kind != "dependency") continue;
        require(edge.resolved(), "unresolved dependencies in mixed-array fixture");
        consumers[*edge.source].push_back(edge.target);
        ++pending.at(edge.target);
    }
    std::vector<core::SemanticId> ready;
    for (const auto& [node, count] : pending)
        if (!count) ready.push_back(node);
    for (std::size_t i = 0; i < ready.size(); ++i)
        for (const auto consumer : consumers[ready[i]])
            if (--pending.at(consumer) == 0) ready.push_back(consumer);
    require(ready.size() == pending.size(), "mixed array reads retained a SemanticNode cycle after fourth DCE");

    Oracle oracle(graph);
    for (uint64_t bits = 0; bits < 8; ++bits) {
        const auto first = bits & 1;
        const auto flip = (bits >> 1) & 1;
        const auto reset = bits >> 2;
        const auto next = (first ^ flip) | reset;
        for (uint64_t index = 0; index < 4; ++index) {
            const std::map<std::string, uint64_t> inputs{
                {"clock", 0}, {"first", first}, {"flip", flip}, {"reset", reset}, {"index", index}};
            const auto expected = index == 0 ? first : index == 1 ? next : 0;
            require(oracle.output("selected", inputs) == expected, "dynamic array read result changed");
            require(oracle.output("direct", inputs) == next, "static array read result changed");
        }
    }
}

void checkHierarchy() {
    auto base = fixture("hierarchy", R"FIR(FIRRTL version 6.0.0
circuit top :
  module leaf :
    input a : UInt<8>
    output y : UInt<8>
    node inner = add(a, UInt<8>(2))
    connect y, inner
  module child :
    input a : UInt<8>
    input zero : UInt<0>
    input empty : UInt<8>[0]
    output y : UInt<8>
    node n = add(a, UInt<8>(1))
    inst l0 of leaf
    connect l0.a, n
    connect y, l0.y
  public module top :
    input a0 : UInt<8>
    input a1 : UInt<8>
    output y0 : UInt<8>
    output y1 : UInt<8>
    output wy : UInt<8>
    wire w : {bits : {data : UInt<8>}}
    connect w.bits.data, a0
    connect wy, w.bits.data
    inst c0 of child
    inst c1 of child
    connect c0.a, a0
    connect c1.a, a1
    connect y0, c0.y
    connect y1, c1.y
)FIR");
    const auto& top = *base.findGraph("top");
    const auto c0a = nodeAt(top, {"top", "c0", "a"});
    const auto c0y = nodeAt(top, {"top", "c0", "y"});
    const auto& child = *base.findGraph("child");
    const auto formals = child.metadata("firrtl.semanticPortNames");
    const auto formalNodes = child.metadata("firrtl.semanticPortNodes");
    require(formals && formalNodes && std::get<std::vector<std::string>>(*formals).size() == 4 &&
            std::get<std::vector<int64_t>>(*formalNodes).size() == 4,
            "formal semantic port map omitted elided endpoints");
    for (const auto op : top.operations()) {
        if (top.opKind(op) != ::wolvrix::lib::dialect::grh::op::instance || !owns(top, op, c0a)) continue;
        require(owns(top, op, c0y) && top.opSemanticIds(op).size() == 4 &&
                std::get<std::vector<std::string>>(*top.getOperation(op).attr("semanticPortNames")).size() == 4 &&
                std::get<std::vector<int64_t>>(*top.getOperation(op).attr("semanticPortNodes")).size() == 4,
                "instance membership is not its concrete port leaves");
    }
    auto restored = roundtrip(base);
    for (const bool globalPlan : {false, true}) {
        auto design = restored.clone();
        tx::HierFlattenOptions options;
        options.useGlobalPlan = globalPlan;
        require(node_test::run(design, std::make_unique<tx::HierFlattenPass>(options)), "flatten failed");
        require(design.graphs().size() == 1, "flatten retained internal module graphs");
        const auto& flat = *design.findGraph("top");
        requireCovered(flat);
        const auto* tree = flat.semanticTree();
        require(tree->pathCount() == 1 && tree->size() == 22,
                "flatten retained paths or duplicated instance port placeholders");
        for (const auto id : tree->nodeIds())
            require(tree->node(id).parent == tree->root(), "flatten did not attach every Node directly to root");
        for (const auto& instance : {"c0", "c1"}) {
            require(membersOfKind(flat, flatNode(flat, {instance, "n"}), ::wolvrix::lib::dialect::grh::op::add) == 1 &&
                    membersOfKind(flat, flatNode(flat, {instance, "l0", "inner"}), ::wolvrix::lib::dialect::grh::op::add) == 1,
                    "instance op members were not independently relocated");
            require(flat.semanticNodeAnchors(flatNode(flat, {instance, "a"})).size() == 1,
                    "flatten lost an empty-op input/alias Node anchor");
            for (const auto& name : {"zero", "empty"}) {
                const auto node = flatNode(flat, {instance, name});
                require(flat.semanticNodeOperations(node).empty() && flat.semanticNodeAnchors(node).empty(),
                        "flatten duplicated or fabricated elided instance-port members");
            }
        }
        flatNode(flat, {"w", "bits", "data"});
        roundtrip(design);
    }
}
} // namespace

int main() {
    try {
        checkNamedNodesAndPaths();
        checkGuardsStateAndEffects();
        checkMemoryNodes();
        checkMixedArrayReadsAfterDce();
        checkHierarchy();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "[firrtl-semantic-tree] " << error.what() << '\n';
        return 1;
    }
}
