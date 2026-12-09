#include "core/transform.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "emit/system_verilog.hpp"
#include "slang/numeric/SVInt.h"
#include "transform/pass_factory.hpp"

#include <algorithm>
#include <functional>
#include <iostream>
#include <numeric>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

using namespace wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace ops = grh::op;
using namespace wolvrix::lib::transform;
using slang::SVInt;

namespace {
    template <typename T> T attr(const Operation &op, std::string_view name) { return std::get<T>(*op.attr(name)); }

    ValueId valueOp(Graph &g, OperationKind kind, int width, std::vector<ValueId> inputs)
    {
        auto v = g.createTemporaryValue(width, false);
        auto op = g.createTemporaryOperation(kind);
        for (auto input : inputs) {
            g.addOperand(op, input);
        }
        g.addResult(op, v);
        return v;
    }

    ValueId constant(Graph &g, int width, const std::string &literal)
    {
        auto v = valueOp(g, ops::constant, width, {});
        g.setAttr(g.valueDef(v), "constValue", literal);
        return v;
    }

    ValueId slice(Graph &g, ValueId source, int low, int high)
    {
        auto v = valueOp(g, ops::sliceStatic, high - low + 1, {source});
        g.setAttr(g.valueDef(v), "sliceStart", int64_t{low});
        g.setAttr(g.valueDef(v), "sliceEnd", int64_t{high});
        return v;
    }

    ValueId input(Graph &g, const std::string &name, int width)
    {
        auto v = g.createValue(g.internSymbol(name), width, false);
        g.bindInputPort(name, v);
        return v;
    }

    struct Fixture {
        Design design;
        Graph &g;
        int width;
        ValueId enable, select, address, bank, data, clock, alternateClock;
        std::vector<OperationId> writes;

        Fixture(int bits, const std::string &name, std::vector<int64_t> shape = {4}, bool prefix = false)
            : g(design.createGraph(name)), width(bits)
        {
            design.markAsTop(name);
            enable = input(g, "enable", 1);
            select = input(g, "select", 1);
            address = input(g, "address", 2);
            bank = input(g, "bank", 1);
            data = input(g, "data", bits);
            clock = input(g, "clock", 1);
            alternateClock = input(g, "alternate_clock", 1);
            std::vector<ValueId> indices = shape.size() == 1 ? std::vector<ValueId>{address}
                                           : prefix          ? std::vector<ValueId>{bank}
                                                             : std::vector<ValueId>{bank, address};
            const auto count =
                std::accumulate(shape.begin(), shape.begin() + indices.size(), int64_t{1}, std::multiplies<>{});
            const auto mem = g.createOperation(ops::registerDecl, g.internSymbol("storage"));
            grh::setStateLogicalType(
                g, mem, {ValueType::Logic, static_cast<int32_t>(bits * count), false, LogicDomain::FourState, shape});
            grh::setStateInitSpec(g, mem, {{grh::InitKind::Constant, "'0"}});
            const auto read = valueOp(g, ops::registerReadArrayPort, bits, indices);
            g.setAttr(g.valueDef(read), "regSymbol", std::string("storage"));
            g.bindOutputPort("read_data", read);
            auto repeat = valueOp(g, ops::replicate, bits, {select});
            g.setAttr(g.valueDef(repeat), "rep", int64_t{bits});
            for (int bit = 0; bit < bits; ++bit) {
                auto guard = valueOp(g, ops::bitAnd, 1, {enable, slice(g, repeat, bit, bit)});
                auto payload = valueOp(g, ops::shl, bits,
                                       {slice(g, data, bit, bit), constant(g, 32, "32'd" + std::to_string(bit))});
                std::string mask(bits, '0');
                mask[bits - bit - 1] = '1';
                const auto op =
                    g.createOperation(ops::registerWriteArrayMaskPort, g.internSymbol("writer_" + std::to_string(bit)));
                g.addOperand(op, guard);
                for (const auto index : indices) {
                    g.addOperand(op, index);
                }
                g.addOperand(op, payload);
                g.addOperand(op, constant(g, bits, std::to_string(bits) + "'b" + mask));
                g.addOperand(op, clock);
                g.setAttr(op, "regSymbol", std::string("storage"));
                g.setAttr(op, "eventEdge", std::vector<std::string>{"posedge"});
                g.setAttr(op, "writerOrder", static_cast<int64_t>(bit));
                writes.push_back(op);
            }
        }
    };

    using Values = std::unordered_map<ValueId, SVInt, ValueIdHash>;

    SVInt eval(const Graph &g, ValueId v, Values &values)
    {
        if (auto it = values.find(v); it != values.end()) {
            return it->second;
        }
        auto op = g.getOperation(g.valueDef(v));
        auto ins = op.operands();
        auto operand = [&](size_t n) { return eval(g, ins[n], values); };
        SVInt result;
        switch (op.kind()) {
        case ops::constant:
            result = SVInt::fromString(attr<std::string>(op, "constValue"));
            break;
        case ops::assign:
            result = operand(0);
            break;
        case ops::sliceStatic:
            result = operand(0).slice(attr<int64_t>(op, "sliceEnd"), attr<int64_t>(op, "sliceStart"));
            break;
        case ops::concat: {
            std::vector<SVInt> parts;
            for (size_t i = 0; i < ins.size(); ++i) {
                parts.push_back(operand(i));
            }
            result = SVInt::concat(parts);
            break;
        }
        case ops::replicate: {
            std::vector<SVInt> parts(attr<int64_t>(op, "rep"), operand(0));
            result = SVInt::concat(parts);
            break;
        }
        case ops::bitAnd:
            result = operand(0) & operand(1);
            break;
        case ops::bitOr:
            result = operand(0) | operand(1);
            break;
        case ops::bitXor:
            result = operand(0) ^ operand(1);
            break;
        case ops::bitNot:
            result = ~operand(0);
            break;
        case ops::shl:
            result = operand(0).resize(g.valueWidth(v)).shl(operand(1));
            break;
        case ops::lShr:
            result = operand(0).resize(g.valueWidth(v)).lshr(operand(1));
            break;
        default:
            throw std::runtime_error("unsupported test evaluator operation " + std::string(toString(op.kind())));
        }
        result = result.resize(g.valueWidth(v));
        values.emplace(v, result);
        return result;
    }

    // Interpret a commit from one input transition, including the writer
    // priority rule and the state shape's outer-to-inner address calculation.
    std::vector<SVInt> execute(const Fixture &f, char en, char sel, const std::string &bits, const SVInt &initial,
                               bool rising = true, bool alternateRising = false)
    {
        auto logic = [](char ch) { return SVInt::fromString(std::string("1'b") + ch); };
        Values values{{f.enable, logic(en)},
                      {f.select, logic(sel)},
                      {f.address, SVInt(2, 2, false)},
                      {f.bank, SVInt(1, 1, false)},
                      {f.data, SVInt::fromString(std::to_string(f.width) + "'b" + bits)}};
        const auto state = grh::stateLogicalType(f.g, f.g.findOperation("storage"));
        std::vector<SVInt> rows(state.width / state.leafWidth(), initial);
        std::vector<OperationId> writers;
        for (const auto op : f.g.operations()) {
            if (f.g.opKind(op) == ops::registerWriteArrayMaskPort) {
                writers.push_back(op);
            }
        }
        std::ranges::sort(writers, {},
                          [&](OperationId id) { return attr<int64_t>(f.g.getOperation(id), "writerOrder"); });
        for (const auto id : writers) {
            const auto op = f.g.getOperation(id);
            const auto operands = op.operands();
            const auto eventStart = *grh::firstEventOperandIndex(op);
            const auto edges = attr<std::vector<std::string>>(op, "eventEdge");
            bool triggered = false;
            for (std::size_t event = 0; event < edges.size(); ++event) {
                const auto clock = operands[eventStart + event];
                if ((clock == f.clock && edges[event] == (rising ? "posedge" : "negedge")) ||
                    (clock == f.alternateClock && alternateRising && edges[event] == "posedge")) {
                    triggered = true;
                }
            }
            if (!triggered || !exactlyEqual(eval(f.g, operands.front(), values), SVInt(1, 1, false))) {
                continue;
            }
            const auto count = *grh::arrayPortIndexCount(op);
            std::size_t row = 0;
            bool inBounds = true;
            for (std::size_t axis = 0; axis < count; ++axis) {
                const auto index = eval(f.g, operands[axis + 1], values).as<std::size_t>();
                if (!index || *index >= static_cast<std::size_t>(state.shape[axis])) {
                    inBounds = false;
                    break;
                }
                row = row * state.shape[axis] + *index;
            }
            if (!inBounds) {
                continue;
            }
            const auto data = eval(f.g, operands[eventStart - 2], values);
            const auto mask = eval(f.g, operands[eventStart - 1], values);
            const std::size_t rowsPerWrite = data.getBitWidth() / state.leafWidth();
            for (std::size_t lane = 0; lane < rowsPerWrite; ++lane) {
                auto &target = rows.at(row * rowsPerWrite + lane);
                for (int bit = 0; bit < state.leafWidth(); ++bit) {
                    const auto offset = lane * state.leafWidth() + bit;
                    if (exactlyEqual(SVInt(mask[offset]), SVInt(1, 1, false))) {
                        target.set(bit, bit, SVInt(data[offset]));
                    }
                }
            }
        }
        return rows;
    }

    bool equalRows(const std::vector<SVInt> &left, const std::vector<SVInt> &right)
    {
        return std::ranges::equal(left, right, [](const auto &a, const auto &b) { return exactlyEqual(a, b); });
    }

    size_t writeCount(const Fixture &f)
    {
        return std::count_if(f.g.operations().begin(), f.g.operations().end(),
                             [&](auto op) { return f.g.opKind(op) == ops::registerWriteArrayMaskPort; });
    }

    bool run(Fixture &f)
    {
        std::string error;
        auto pass = makePass("memory-write-coalesce", {}, error);
        if (!pass) {
            throw std::runtime_error(error);
        }
        PassManager manager;
        manager.addPass(std::move(pass));
        PassDiagnostics diags;
        auto result = manager.run(f.design, diags);
        if (!result.success || diags.hasError()) {
            for (const auto &diagnostic : diags.messages()) {
                std::cerr << diagnostic.message << '\n';
            }
            throw std::runtime_error("pass failed");
        }
        PassManager verifier;
        verifier.addPass(makePass("grh.verify", {}, error));
        const auto checked = verifier.run(f.design, diags);
        if (!checked.success || diags.hasError()) {
            for (const auto &diagnostic : diags.messages()) {
                std::cerr << diagnostic.message << '\n';
            }
            throw std::runtime_error("coalesced graph failed grh.verify");
        }
        return result.changed;
    }

    void check(bool condition, const std::string &message)
    {
        if (!condition) {
            throw std::runtime_error(message);
        }
    }

    void emitFixture(const Fixture &f, const std::string &filename)
    {
        EmitOptions options;
        options.outputDir = WOLF_MEMORY_COALESCE_ARTIFACT_DIR;
        options.outputFilename = filename;
        EmitDiagnostics diags;
        wolvrix::lib::emit::EmitSystemVerilog emitter(&diags);
        check(emitter.emit(f.design, options).success && !diags.hasError(), "emission failed");
    }
} // namespace

int main()
{
    try {
        for (int width : {8, 33, 70, 257}) {
            Fixture f(width, "generic_case_" + std::to_string(width));
            std::vector<std::vector<SVInt>> expected;
            std::string bits;
            for (int bit = 0; bit < width; ++bit) {
                bits += "10xz"[bit % 4];
            }
            auto initial = SVInt::fromString(std::to_string(width) + "'b" + std::string(width, 'z'));
            if (width == 70) {
                emitFixture(f, "original.sv");
            }
            for (char en : std::string("01xz")) {
                for (char sel : std::string("01xz")) {
                    expected.push_back(execute(f, en, sel, bits, initial));
                }
            }
            run(f);
            check(writeCount(f) == 1,
                  "equivalent replicated-bit guards should merge at width " + std::to_string(width));
            size_t i = 0;
            for (char en : std::string("01xz")) {
                for (char sel : std::string("01xz")) {
                    check(equalRows(expected[i++], execute(f, en, sel, bits, initial)), "four-state memory mismatch");
                }
            }
            check(!run(f) && writeCount(f) == 1, "pass must be idempotent");
            if (width == 70) {
                emitFixture(f, "coalesced.sv");
            }
        }
        for (const std::string mode : {"overlap", "dynamic_mask", "unknown_mask", "event", "address", "declared",
                                       "fill", "dpi", "different_edge"}) {
            Fixture f(8, "negative_" + mode);
            if (mode == "overlap") {
                f.g.replaceOperand(f.writes[1], 3, f.g.opOperands(f.writes[0])[3]);
            }
            if (mode == "dynamic_mask") {
                f.g.replaceOperand(f.writes[0], 3, input(f.g, "unknown_mask", 8));
            }
            if (mode == "unknown_mask") {
                f.g.replaceOperand(f.writes[0], 3, constant(f.g, 8, "8'b0000000x"));
            }
            if (mode == "declared") {
                for (auto op : f.writes) {
                    f.g.addDeclaredSymbol(f.g.operationSymbol(op));
                }
            }
            if (mode == "fill") {
                auto fill = f.g.createOperation(ops::registerFillPort);
                for (const auto operand : {f.enable, f.data, f.clock}) {
                    f.g.addOperand(fill, operand);
                }
                f.g.setAttr(fill, "regSymbol", std::string("storage"));
                f.g.setAttr(fill, "eventEdge", std::vector<std::string>{"posedge"});
                f.g.setAttr(fill, "writerOrder", int64_t{20});
            }
            if (mode == "dpi") {
                const auto importOp = f.g.createOperation(ops::dpicImport, f.g.internSymbol("external_enable"));
                f.g.setAttr(importOp, "argsDirection", std::vector<std::string>{});
                f.g.setAttr(importOp, "argsWidth", std::vector<int64_t>{});
                f.g.setAttr(importOp, "argsName", std::vector<std::string>{});
                f.g.setAttr(importOp, "argsSigned", std::vector<bool>{});
                f.g.setAttr(importOp, "argsType", std::vector<std::string>{});
                f.g.setAttr(importOp, "hasReturn", true);
                f.g.setAttr(importOp, "returnWidth", int64_t{1});
                f.g.setAttr(importOp, "returnSigned", false);
                f.g.setAttr(importOp, "returnType", std::string("logic"));
                const auto external = valueOp(f.g, ops::dpicCall, 1, {f.enable, f.clock});
                const auto call = f.g.valueDef(external);
                f.g.setAttr(call, "targetImportSymbol", std::string("external_enable"));
                f.g.setAttr(call, "inArgName", std::vector<std::string>{});
                f.g.setAttr(call, "outArgName", std::vector<std::string>{});
                f.g.setAttr(call, "eventEdge", std::vector<std::string>{"posedge"});
                f.g.setAttr(call, "hasReturn", true);
                f.g.replaceOperand(f.writes[0], 0, external);
            }
            if (mode == "different_edge") {
                for (size_t i = 0; i < f.writes.size(); ++i) {
                    f.g.setAttr(f.writes[i], "eventEdge", std::vector<std::string>{i % 2 ? "negedge" : "posedge"});
                }
            }
            if (mode == "event") {
                for (size_t i = 0; i < f.writes.size(); ++i) {
                    f.g.replaceOperand(f.writes[i], 4, input(f.g, "clk" + std::to_string(i), 1));
                }
            }
            if (mode == "address") {
                for (size_t i = 0; i < f.writes.size(); ++i) {
                    f.g.replaceOperand(f.writes[i], 1, input(f.g, "addr" + std::to_string(i), 2));
                }
            }
            run(f);
            check(writeCount(f) == (mode == "different_edge" ? 2 : 8), "unsafe case modified: " + mode);
        }
        {
            Fixture f(8, "ordered_events", {2, 4});
            const auto wrappedAddress = valueOp(f.g, ops::assign, 2, {f.address});
            for (std::size_t i = 0; i < f.writes.size(); ++i) {
                const auto write = f.writes[i];
                f.g.setAttr(write, "writerOrder", static_cast<int64_t>(3 * (f.writes.size() - i)));
                if (i < 2) {
                    f.g.replaceOperand(write, 2, wrappedAddress);
                }
                f.g.addOperand(write, f.alternateClock);
                const auto edge = i % 2 ? "negedge" : "posedge";
                f.g.setAttr(write, "eventEdge", std::vector<std::string>{edge, "posedge"});
            }
            const auto initial = SVInt::fromString("8'bzzzzzzzz");
            const std::string bits = "10xz10xz";
            const auto rising = execute(f, '1', '1', bits, initial);
            const auto falling = execute(f, '1', '1', bits, initial, false);
            const auto simultaneous = execute(f, '1', '1', bits, initial, true, true);
            check(!equalRows(rising, falling), "fixture must distinguish the two event edges");
            run(f);
            check(writeCount(f) == 2, "event signatures must retain distinct writes");
            check(equalRows(rising, execute(f, '1', '1', bits, initial)) &&
                      equalRows(falling, execute(f, '1', '1', bits, initial, false)) &&
                      equalRows(simultaneous, execute(f, '1', '1', bits, initial, true, true)),
                  "event or addressed state changed");
            for (std::size_t i = 0; i < 2; ++i) {
                const auto op = f.g.getOperation(f.writes[i]);
                check(attr<int64_t>(op, "writerOrder") == static_cast<int64_t>(3 * (f.writes.size() - i)),
                      "surviving writer lost its original order");
                check(op.operands()[1] == f.bank && op.operands()[2] == wrappedAddress && op.operands()[5] == f.clock &&
                          op.operands()[6] == f.alternateClock &&
                          attr<std::vector<std::string>>(op, "eventEdge") ==
                              std::vector<std::string>{i ? "negedge" : "posedge", "posedge"},
                      "surviving writer lost its indices or its ordered event signature");
            }
        }
        {
            Fixture f(8, "conflicting_order");
            f.g.replaceOperand(f.writes[1], 3, f.g.opOperands(f.writes[0])[3]);
            f.g.setAttr(f.writes[0], "writerOrder", int64_t{15});
            const auto initial = SVInt::fromString("8'bzzzzzzzz");
            const std::string bits = "00000001";
            const auto expected = execute(f, '1', '1', bits, initial);
            check(expected[2][0].toChar() == '1', "higher writerOrder must win overlap");
            check(!run(f) && writeCount(f) == 8, "overlapping writes must retain their priorities");
            check(equalRows(expected, execute(f, '1', '1', bits, initial)), "write conflict behavior changed");
        }
        {
            Fixture f(24, "subarray_prefix", {2, 3}, true);
            const auto initial = SVInt::fromString("8'bzzzzzzzz");
            const std::string bits = "10xz10xzzx01zx011x0z1x0z";
            const auto expected = execute(f, '1', '1', bits, initial);
            check(exactlyEqual(expected[2], initial) && !exactlyEqual(expected[3], initial),
                  "fixture must update just the selected subarray");
            check(run(f) && writeCount(f) == 1, "equal subarray-prefix writes should coalesce");
            check(equalRows(expected, execute(f, '1', '1', bits, initial)),
                  "subarray coalescing changed addressed write data");
        }
        // Disjoint masks with holes must preserve unselected memory bits.
        {
            Fixture f(33, "sparse_lanes");
            for (size_t i = 1; i < f.writes.size(); i += 2) {
                f.g.eraseOp(f.writes[i]);
            }
            std::string bits;
            for (int i = 0; i < f.width; ++i) {
                bits += "zx10"[i % 4];
            }
            auto initial = SVInt::fromString("33'b" + std::string(33, '1'));
            auto expected = execute(f, '1', '1', bits, initial);
            run(f);
            check(writeCount(f) == 1, "sparse group not coalesced");
            check(equalRows(expected, execute(f, '1', '1', bits, initial)), "sparse mask lost data");
        }
        // Packed-array metadata is advisory. A concat on the enable cone must
        // remain pure even when its annotations no longer describe its shape.
        for (bool unknownAttribute : {false, true}) {
            Fixture f(8, "annotated_concat");
            auto concat = valueOp(f.g, ops::concat, 2, {f.enable, f.enable});
            auto op = f.g.valueDef(concat);
            f.g.setAttr(op, "svPackedArray.version", int64_t{1});
            f.g.setAttr(op, "svPackedArray.elementWidth", int64_t{1});
            f.g.setAttr(op, "svPackedArray.elementCount", int64_t{9});
            if (unknownAttribute) {
                f.g.setAttr(op, "unrecognized.effect", true);
            }
            auto enable = slice(f.g, concat, 0, 0);
            for (auto write : f.writes) {
                auto guard = f.g.valueDef(f.g.opOperands(write)[0]);
                f.g.replaceOperand(guard, 0, enable);
            }
            run(f);
            check(writeCount(f) == (unknownAttribute ? 8 : 1), "concat metadata purity mismatch");
        }
        // Right shifts, oversized shifts and large shift-amount constants must
        // preserve four-state data projection, including zero-filled lanes.
        for (const std::string mode : {"right", "oversized", "large_amount"}) {
            Fixture f(70, "shift_" + mode);
            for (int bit = 0; bit < f.width; ++bit) {
                ValueId payload;
                if (mode == "right") {
                    auto padded = valueOp(f.g, ops::concat, 140, {f.data, constant(f.g, 70, "70'b0")});
                    payload = valueOp(f.g, ops::lShr, 140, {padded, constant(f.g, 32, "32'd70")});
                    payload = slice(f.g, payload, 0, 69);
                } else {
                    auto amount = mode == "large_amount" ? constant(f.g, 80, "80'h10000000000000000")
                                                         : constant(f.g, 32, "32'd70");
                    payload = valueOp(f.g, ops::shl, 70, {f.data, amount});
                }
                f.g.replaceOperand(f.writes[bit], 2, payload);
            }
            std::string bits;
            for (int bit = 0; bit < f.width; ++bit) {
                bits += "xz01"[bit % 4];
            }
            auto initial = SVInt::fromString("70'b0");
            auto expected = execute(f, '1', '1', bits, initial);
            run(f);
            check(writeCount(f) == 1, "shift routing group not coalesced");
            check(equalRows(expected, execute(f, '1', '1', bits, initial)), "shift routing changed data");
        }
        std::cout << "memory-write-coalesce: structural and four-state checks passed\n";
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
