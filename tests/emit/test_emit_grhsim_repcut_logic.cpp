#include "../../lib/emit/grhsim_repcut_unit.hpp"

#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace wolvrix::lib::grh;
using wolvrix::lib::emit::detail::deduplicateRepCutLogic;

int main()
{
    Design design;
    auto &g = design.createGraph("logic");
    const auto make = [&](OperationKind kind, std::initializer_list<ValueId> inputs,
                          int width = 1, bool sign = false) {
        const auto op = g.createOperation(kind);
        const auto result = g.createValue(width, sign);
        for (auto id : inputs) g.addOperand(op, id);
        g.addResult(op, result);
        return result;
    };
    const auto slice = [&](ValueId input, int64_t low, int64_t high, int width) {
        const auto result = make(OperationKind::kSliceStatic, {input}, width);
        g.setAttr(g.valueDef(result), "sliceStart", low);
        g.setAttr(g.valueDef(result), "sliceEnd", high);
        return result;
    };
    // Keep each test observable and check its rewritten operand directly.
    struct Check { const char *name; OperationId sink; ValueId expected; };
    std::vector<Check> checks;
    const auto expect = [&](const char *name, ValueId actual, ValueId expected) {
        const auto sink = make(OperationKind::kAssign, {actual}, g.valueWidth(actual));
        checks.push_back({name, g.valueDef(sink), expected});
    };
    const auto preserve = [&](const char *name, ValueId id) { expect(name, id, id); };

    using K = OperationKind;
    const auto a = g.createValue(1, false);
    const auto b = g.createValue(1, false);
    const auto wide = g.createValue(129, false);
    const auto signedBit = g.createValue(1, true);
    g.bindInputPort("a", a);
    g.bindInputPort("b", b);
    g.bindInputPort("wide", wide);
    g.bindInputPort("signed", signedBit);
    const auto first = make(K::kAnd, {a, b});
    const auto reversed = make(K::kLogicAnd, {b, a});
    expect("one-bit commutative logic", reversed, first);
    expect("rewritten operands", make(K::kOr, {first, reversed}), first);
    expect("same mux arms", make(K::kMux, {a, wide, wide}, 129), wide);
    expect("single concatenand", make(K::kConcat, {wide}, 129), wide);
    expect("one-bit reduction", make(K::kReduceXor, {a}), a);
    const auto inv = make(K::kNot, {wide}, 129);
    expect("double inversion", make(K::kNot, {inv}, 129), wide);
    const auto field = slice(wide, 62, 66, 5);
    expect("same crossing slice", slice(wide, 62, 66, 5), field);
    expect("whole slice", slice(wide, 0, 128, 129), wide);
    preserve("different slice", slice(wide, 61, 65, 5));
    preserve("wrong slice width", slice(wide, 62, 67, 5));
    preserve("out of bounds", slice(wide, 0, 129, 129));
    const auto annotated = slice(wide, 62, 66, 5);
    g.setAttr(g.valueDef(annotated), "keep", true);
    preserve("annotated slice", annotated);
    preserve("different result sign", make(K::kAnd, {a, b}, 1, true));
    preserve("different result width", make(K::kAnd, {a, b}, 2));
    preserve("signed identity conversion", make(K::kAnd, {a, a}, 1, true));
    preserve("truncated mux", make(K::kMux, {a, wide, wide}, 8));
    preserve("wide truth conversion", make(K::kLogicAnd, {wide, wide}));
    preserve("reduction of bus", make(K::kReduceOr, {wide}));
    preserve("first mixed-sign operand", make(K::kEq, {a, signedBit}));
    preserve("reverse mixed signs", make(K::kEq, {signedBit, a}));
    preserve("first comparison", make(K::kLt, {a, b}));
    preserve("reverse comparison", make(K::kLt, {b, a}));
    preserve("first concatenation", make(K::kConcat, {a, b}, 2));
    preserve("reverse concatenation", make(K::kConcat, {b, a}, 2));
    const auto port = make(K::kAnd, {a, b});
    g.bindOutputPort("port", port);
    const auto opaque = make(K::kAnd, {a, b});
    g.setAttr(g.valueDef(opaque), "keep", true);
    preserve("annotated result", opaque);
    const auto storage = make(K::kConcat, {wide}, 129);
    g.setAttr(g.valueDef(storage), "regToMem.intent.group", std::string("group"));
    preserve("storage producer", storage);
    preserve("storage consumer", make(K::kAnd, {storage, storage}, 129));
    const auto unknown = make(K::kConstant, {}, 2);
    g.setAttr(g.valueDef(unknown), "constValue", std::string("2'bxz"));
    preserve("no constant inference", make(K::kXor, {unknown, unknown}, 2));
    preserve("first side effect", make(K::kDpicCall, {a, b}));
    preserve("second side effect", make(K::kDpicCall, {a, b}));

    const auto stats = deduplicateRepCutLogic(g);
    if (stats.identities != 6 || stats.duplicates != 2 || g.outputPortValue("port") != port)
        throw std::runtime_error("unexpected logic rewrite count or output binding");
    for (const auto &check : checks)
        if (g.opOperands(check.sink).front() != check.expected)
            throw std::runtime_error(check.name);
    const auto again = deduplicateRepCutLogic(g);
    if (again.identities || again.duplicates) throw std::runtime_error("unstable logic rewrites");
    std::cout << "PASS GrhSIM RepCut logic\n";
}
