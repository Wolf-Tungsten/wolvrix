// originModules JSON round-trip (M2): the generic attribute mechanism must
// carry vector<string> op attrs through store -> load unchanged.
#include "core/wolvrix.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "dialect/grh/ops.hpp"
#include "core/load.hpp"
#include "core/store.hpp"
#include "core/transform.hpp"

#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace
{

int fail(const std::string &message)
{
    std::cerr << "[store-load-origin-attrs] " << message << '\n';
    return 1;
}

} // namespace

int main()
{
    using namespace wolvrix::lib;

    ::wolvrix::lib::core::Design design;
    ::wolvrix::lib::core::Graph &graph = design.createGraph("demo");
    design.markAsTop("demo");

    const ::wolvrix::lib::core::ValueId in = graph.createValue(graph.internSymbol("in"), 8, false);
    const ::wolvrix::lib::core::ValueId out = graph.createValue(graph.internSymbol("out"), 8, false);
    graph.bindInputPort("in", in);
    graph.bindOutputPort("out", out);

    const ::wolvrix::lib::core::OperationId add = graph.createOperation(::wolvrix::lib::dialect::grh::op::add,
                                                       graph.internSymbol("add0"));
    graph.addOperand(add, in);
    graph.addOperand(add, in);
    graph.addResult(add, out);
    graph.setAttr(add, std::string(::wolvrix::lib::core::detail::kOriginModulesKey),
                  std::vector<std::string>{"u_core$u_exu$u_alu", "u_core$u_biu"});
    graph.setAttr(add, "weights", ::wolvrix::lib::core::AttributeValue(std::vector<int64_t>{1, 2}));

    // An op with a single origin and an op with no origin at all.
    const ::wolvrix::lib::core::OperationId invert = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot,
                                                          graph.internSymbol("inv0"));
    const ::wolvrix::lib::core::ValueId invVal = graph.createValue(graph.internSymbol("inv_val"), 8, false);
    graph.addOperand(invert, in);
    graph.addResult(invert, invVal);
    graph.setAttr(invert, std::string(::wolvrix::lib::core::detail::kOriginModulesKey),
                  std::vector<std::string>{"top"});

    ::wolvrix::lib::core::StoreDiagnostics storeDiags;
    ::wolvrix::lib::core::StoreJson store(&storeDiags);
    const std::optional<std::string> json = store.storeToString(design);
    if (!json)
    {
        return fail("storeToString failed");
    }

    ::wolvrix::lib::core::LoadJson loader;
    ::wolvrix::lib::core::Design loaded = loader.load(*json);
    ::wolvrix::lib::core::Graph *loadedGraph = loaded.findGraph("demo");
    if (!loadedGraph)
    {
        return fail("loaded design missing graph 'demo'");
    }

    const ::wolvrix::lib::core::OperationId loadedAdd = loadedGraph->findOperation("add0");
    if (!loadedAdd.valid())
    {
        return fail("loaded graph missing op 'add0'");
    }
    const auto addOrigins = ::wolvrix::lib::core::detail::getOriginModules(*loadedGraph, loadedAdd);
    if (!addOrigins || addOrigins->size() != 2 ||
        (*addOrigins)[0] != "u_core$u_exu$u_alu" || (*addOrigins)[1] != "u_core$u_biu")
    {
        return fail("originModules did not round-trip on 'add0'");
    }
    const auto weights = loadedGraph->getOperation(loadedAdd).attr("weights");
    if (!weights || *weights != ::wolvrix::lib::core::AttributeValue(std::vector<int64_t>{1, 2}))
    {
        return fail("neighboring attrs must survive the round-trip unchanged");
    }

    const ::wolvrix::lib::core::OperationId loadedInv = loadedGraph->findOperation("inv0");
    if (!loadedInv.valid())
    {
        return fail("loaded graph missing op 'inv0'");
    }
    const auto invOrigins = ::wolvrix::lib::core::detail::getOriginModules(*loadedGraph, loadedInv);
    if (!invOrigins || invOrigins->size() != 1 || (*invOrigins)[0] != "top")
    {
        return fail("single-entry originModules did not round-trip on 'inv0'");
    }

    // Round-trip stability: storing the loaded design must reproduce the
    // same attributes byte-identically.
    ::wolvrix::lib::core::StoreJson store2(&storeDiags);
    const std::optional<std::string> json2 = store2.storeToString(loaded);
    if (!json2 || *json2 != *json)
    {
        return fail("store -> load -> store is not byte-stable");
    }
    return 0;
}
