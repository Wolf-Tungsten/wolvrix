#include "core/wolvrix.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/semantic_exchange.hpp"
#include "transform/dead_code_elim.hpp"
#include "core/transform.hpp"
#include "transform/verify.hpp"

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <array>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

using namespace wolvrix::lib::transform;
using namespace wolvrix::lib::core;

namespace
{

    int fail(const std::string &message)
    {
        std::cerr << "[dead-code-elim-tests] " << message << '\n';
        return 1;
    }

    template <typename T>
    const T *getSessionValue(const SessionStore &session, std::string_view key)
    {
        auto it = session.find(std::string(key));
        if (it == session.end())
        {
            return nullptr;
        }
        auto *typed = dynamic_cast<const SessionSlotValue<T> *>(it->second.get());
        if (typed == nullptr)
        {
            return nullptr;
        }
        return &typed->value;
    }

    wolvrix::lib::core::ValueId makeConst(wolvrix::lib::core::Graph &graph,
                               const std::string &valueName,
                               const std::string &opName,
                               int64_t width,
                               bool isSigned,
                               const std::string &literal)
    {
        const wolvrix::lib::core::SymbolId valueSym = graph.internSymbol(valueName);
        const wolvrix::lib::core::SymbolId opSym = graph.internSymbol(opName);
        const wolvrix::lib::core::ValueId val = graph.createValue(valueSym, static_cast<int32_t>(width), isSigned);
        const wolvrix::lib::core::OperationId op = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant, opSym);
        graph.addResult(op, val);
        graph.setAttr(op, "constValue", literal);
        return val;
    }

    wolvrix::lib::core::OperationId makeRegisterDecl(wolvrix::lib::core::Graph &graph,
                                                    const std::string &sym)
    {
        return graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol(sym));
    }

    wolvrix::lib::core::ValueId makeRegisterRead(wolvrix::lib::core::Graph &graph,
                                                const std::string &regSym,
                                                const std::string &valueName,
                                                const std::string &opName,
                                                int32_t width,
                                                bool isSigned)
    {
        const auto valueSym = graph.internSymbol(valueName);
        const auto opSym = graph.internSymbol(opName);
        const auto val = graph.createValue(valueSym, width, isSigned);
        const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerReadPort, opSym);
        graph.addResult(op, val);
        graph.setAttr(op, "regSymbol", regSym);
        return val;
    }

    wolvrix::lib::core::OperationId makeRegisterWrite(wolvrix::lib::core::Graph &graph,
                                                     const std::string &regSym,
                                                     const std::string &opName,
                                                     const std::vector<wolvrix::lib::core::ValueId> &operands)
    {
        const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort,
                                              graph.internSymbol(opName));
        for (const auto operand : operands)
        {
            graph.addOperand(op, operand);
        }
        graph.setAttr(op, "regSymbol", regSym);
        return op;
    }

    wolvrix::lib::core::ValueId makeArray(wolvrix::lib::core::Graph &graph,
                                        const std::string &name,
                                        const std::vector<wolvrix::lib::core::ValueId> &elements)
    {
        const std::vector<int64_t> shape{static_cast<int64_t>(elements.size())};
        const auto value = graph.createValue(graph.internSymbol(name),
            static_cast<int32_t>(elements.size() * graph.valueWidth(elements.front())), false,
            ::wolvrix::lib::core::ValueType::Logic, shape);
        const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::arrayCreate,
                                              graph.internSymbol(name + "_op"));
        for (const auto element : elements) graph.addOperand(op, element);
        graph.addResult(op, value);
        return value;
    }

    wolvrix::lib::core::ValueId makeSlice(wolvrix::lib::core::Graph &graph,
                                        const std::string &name,
                                        wolvrix::lib::core::ValueId source,
                                        int64_t start, int32_t width)
    {
        const auto value = graph.createValue(graph.internSymbol(name), width, false);
        const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceStatic,
                                              graph.internSymbol(name + "_op"));
        graph.addOperand(op, source);
        graph.addResult(op, value);
        graph.setAttr(op, "sliceStart", start);
        graph.setAttr(op, "sliceEnd", start + width - 1);
        return value;
    }

} // namespace

int main()
{
    for (const bool sourceSigned : {false, true})
    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("array_index_signedness_alias");
        std::vector<::wolvrix::lib::core::ValueId> elements;
        for (int64_t i = 0; i < 16; ++i)
            elements.push_back(makeConst(graph, "element" + std::to_string(i),
                "element" + std::to_string(i) + "_op", 8, false, "8'd" + std::to_string(i + 1)));
        const auto array = makeArray(graph, "array", elements);
        const auto source = makeConst(graph, "index_source", "index_source_op", 8,
            sourceSigned, sourceSigned ? "4'hf" : "4'shf");
        const auto index = graph.createValue(graph.internSymbol("index"), 8, !sourceSigned);
        const auto assign = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                  graph.internSymbol("index_op"));
        graph.addOperand(assign, source);
        graph.addResult(assign, index);
        const auto output = graph.createValue(graph.internSymbol("output"), 8, false);
        const auto slice = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceArray,
                                                 graph.internSymbol("output_op"));
        graph.addOperand(slice, array);
        graph.addOperand(slice, index);
        graph.addResult(slice, output);
        graph.bindOutputPort("output", output);

        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError())
            return fail("DCE failed on a signedness-changing array index assign");
        // Producer projection creates 8'hff for a signed source, then the
        // unsigned assign sees index 255 (out of range). An unsigned source
        // becomes 8'h0f, so the signed assign still selects element 15.
        for (int64_t i = 0; i < 16; ++i) {
            const bool expected = sourceSigned || i == 15;
            if (graph.findOperation("element" + std::to_string(i) + "_op").valid() != expected)
                return fail("DCE sized an index literal using its assign destination's signedness");
        }
    }

    struct IndexCase {
        const char *literal;
        int32_t width;
        bool isSigned;
        int64_t selected;
    };
    for (const auto indexCase : {
             IndexCase{"4'b1_0", 4, false, 2},
             IndexCase{"8'h12", 2, false, 2},
             IndexCase{"4'sh2", 4, true, 2},
             IndexCase{"2", 4, false, 2},
             IndexCase{"'1", 1, false, 1},
             IndexCase{"4'bx0_10", 4, false, -1},
             IndexCase{"4'shf", 4, true, -1},
             IndexCase{"4'd7", 4, false, -1}})
    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("array_index_literal");
        std::vector<::wolvrix::lib::core::ValueId> elements;
        for (int64_t i = 0; i < 3; ++i)
            elements.push_back(makeConst(graph, "element" + std::to_string(i),
                "element" + std::to_string(i) + "_op", 8, false, "8'd" + std::to_string(i + 1)));
        const auto array = makeArray(graph, "array", elements);
        const auto index = makeConst(graph, "index", "index_op", indexCase.width,
                                      indexCase.isSigned, indexCase.literal);
        const auto output = graph.createValue(graph.internSymbol("output"), 8, false);
        const auto slice = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceArray,
                                                 graph.internSymbol("output_op"));
        graph.addOperand(slice, array);
        graph.addOperand(slice, index);
        graph.addResult(slice, output);
        graph.bindOutputPort("output", output);

        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError())
            return fail("DCE failed on array index literal " + std::string(indexCase.literal));
        for (int64_t i = 0; i < 3; ++i) {
            const bool expected = indexCase.selected < 0 || i == indexCase.selected;
            if (graph.findOperation("element" + std::to_string(i) + "_op").valid() != expected)
                return fail("DCE projected array index literal incorrectly: " + std::string(indexCase.literal));
        }
    }

    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("fill_partial_storage");
        const auto data = makeConst(graph, "data", "data_op", 8, false, "8'd83");
        const auto enable = makeConst(graph, "enable", "enable_op", 1, false, "1'b1");
        const auto clock = makeConst(graph, "clock", "clock_op", 1, false, "1'b0");
        const auto state = makeRegisterDecl(graph, "state");
        graph.setAttr(state, "width", int64_t{24});
        graph.setAttr(state, "isSigned", false);
        graph.setAttr(state, "shape", std::vector<int64_t>{3});
        const auto fill = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerFillPort,
                                                 graph.internSymbol("fill"));
        for (const auto operand : {enable, data, clock}) graph.addOperand(fill, operand);
        graph.setAttr(fill, "regSymbol", std::string("state"));
        graph.setAttr(fill, "eventEdge", std::vector<std::string>{"posedge"});
        const auto read = makeRegisterRead(graph, "state", "read", "read_op", 24, false);
        const auto output = makeSlice(graph, "output", read, 20, 4);
        graph.bindOutputPort("output", output);

        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || !graph.findOperation("data_op"))
            return fail("whole-storage demand was mistaken for broadcast-fill local coordinates");
    }

    for (const bool dynamicIndex : {false, true})
    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("indexed_read_partial_result");
        std::vector<::wolvrix::lib::core::ValueId> elements;
        for (int64_t i = 0; i < 3; ++i)
            elements.push_back(makeConst(graph, "element" + std::to_string(i),
                "element" + std::to_string(i) + "_op", 8, false, "8'd" + std::to_string(i + 1)));
        const auto data = makeArray(graph, "array", elements);
        const auto enable = makeConst(graph, "enable", "enable_op", 1, false, "1'b1");
        const auto clock = makeConst(graph, "clock", "clock_op", 1, false, "1'b0");
        const auto state = makeRegisterDecl(graph, "state");
        graph.setAttr(state, "width", int64_t{24});
        graph.setAttr(state, "isSigned", false);
        graph.setAttr(state, "shape", std::vector<int64_t>{3});
        (void)makeRegisterWrite(graph, "state", "write", {enable, data, clock});
        const auto index = dynamicIndex ? graph.createValue(graph.internSymbol("index"), 2, false) :
            makeConst(graph, "index", "index_op", 2, false, "2'd2");
        if (dynamicIndex) graph.bindInputPort("index", index);
        const auto read = graph.createValue(graph.internSymbol("read"), 8, false);
        const auto readOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerReadArrayPort,
                                                  graph.internSymbol("read_op"));
        graph.addOperand(readOp, index);
        graph.addResult(readOp, read);
        graph.setAttr(readOp, "regSymbol", std::string("state"));
        const auto output = makeSlice(graph, "output", read, 4, 4);
        graph.bindOutputPort("output", output);

        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError())
            return fail("DCE failed on a partial indexed-read result");
        for (int64_t i = 0; i < 3; ++i)
            if (!graph.findOperation("element" + std::to_string(i) + "_op"))
                return fail("indexed-read local demand was mistaken for whole-storage coordinates");
    }

    for (const bool dynamicIndex : {false, true})
    for (const bool masked : {false, true})
    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("indexed_write_partial_storage");
        const auto data = makeConst(graph, "data", "data_op", 8, false, "8'd83");
        const auto enable = makeConst(graph, "enable", "enable_op", 1, false, "1'b1");
        const auto clock = makeConst(graph, "clock", "clock_op", 1, false, "1'b0");
        const auto state = makeRegisterDecl(graph, "state");
        graph.setAttr(state, "width", int64_t{24});
        graph.setAttr(state, "isSigned", false);
        graph.setAttr(state, "shape", std::vector<int64_t>{3});
        const auto index = dynamicIndex ? graph.createValue(graph.internSymbol("index"), 2, false) :
            makeConst(graph, "index", "index_op", 2, false, "2'd2");
        if (dynamicIndex) graph.bindInputPort("index", index);
        const auto write = graph.createOperation(masked ? ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort :
            ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort, graph.internSymbol("write"));
        for (const auto operand : {enable, index, data}) graph.addOperand(write, operand);
        if (masked) {
            const auto mask = makeConst(graph, "mask", "mask_op", 8, false, "8'hff");
            graph.addOperand(write, mask);
        }
        graph.addOperand(write, clock);
        graph.setAttr(write, "regSymbol", std::string("state"));
        graph.setAttr(write, "eventEdge", std::vector<std::string>{"posedge"});
        const auto read = makeRegisterRead(graph, "state", "read", "read_op", 24, false);
        const auto output = makeSlice(graph, "output", read, 20, 4);
        graph.bindOutputPort("output", output);

        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || !graph.findOperation("data_op") ||
            (masked && !graph.findOperation("mask_op")))
            return fail("whole-storage demand was mistaken for indexed-write local coordinates");
    }

    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("asymmetric_concat_demand");
        const auto high = makeConst(graph, "high", "high_op", 7, false, "7'd85");
        const auto middle = makeConst(graph, "middle", "middle_op", 5, false, "5'd19");
        const auto low = makeConst(graph, "low", "low_op", 3, false, "3'd5");
        const auto packed = graph.createValue(graph.internSymbol("packed"), 15, false);
        const auto concat = graph.createOperation(::wolvrix::lib::dialect::grh::op::concat,
                                                  graph.internSymbol("packed_op"));
        for (const auto element : {high, middle, low}) graph.addOperand(concat, element);
        graph.addResult(concat, packed);
        const auto output = makeSlice(graph, "output", packed, 3, 5);
        graph.bindOutputPort("output", output);

        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || !graph.findOperation("middle_op") ||
            graph.findOperation("high_op") || graph.findOperation("low_op"))
            return fail("DCE mapped an asymmetric concat demand to the wrong operand");
    }

    // ArrayCreate stores e0 in the low bits. Each partial demand must keep
    // exactly the producer of that element, including nonzero offsets.
    for (int64_t selected = 0; selected < 3; ++selected)
    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("array_element_demand");
        std::vector<::wolvrix::lib::core::ValueId> elements;
        for (int64_t i = 0; i < 3; ++i)
            elements.push_back(makeConst(graph, "element" + std::to_string(i),
                "element" + std::to_string(i) + "_op", 8, false, "8'd" + std::to_string(i + 1)));
        const auto array = makeArray(graph, "array", elements);
        const auto output = makeSlice(graph, "output", array, selected * 8, 8);
        graph.bindOutputPort("output", output);

        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError())
            return fail("DCE failed on a partial ArrayCreate demand");
        for (int64_t i = 0; i < 3; ++i) {
            const auto producer = graph.findOperation("element" + std::to_string(i) + "_op");
            if (producer.valid() != (i == selected))
                return fail("ArrayCreate retained the wrong element producer for index " + std::to_string(selected));
        }
        if (!graph.findOperation("array_op") || !graph.findOperation("output_op"))
            return fail("partial ArrayCreate demand removed a live view");
    }

    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("array_full_demand");
        std::vector<::wolvrix::lib::core::ValueId> elements;
        for (int64_t i = 0; i < 3; ++i)
            elements.push_back(makeConst(graph, "element" + std::to_string(i),
                "element" + std::to_string(i) + "_op", 8, false, "8'd" + std::to_string(i + 1)));
        const auto array = makeArray(graph, "array", elements);
        graph.bindOutputPort("array", array);

        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError())
            return fail("DCE failed on a full ArrayCreate demand");
        for (int64_t i = 0; i < 3; ++i)
            if (!graph.findOperation("element" + std::to_string(i) + "_op"))
                return fail("full ArrayCreate demand removed an element producer");
    }

    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("later_disjoint_array_demand");
        std::vector<::wolvrix::lib::core::ValueId> elements;
        for (int64_t i = 0; i < 3; ++i)
            elements.push_back(makeConst(graph, "element" + std::to_string(i),
                "element" + std::to_string(i) + "_op", 8, false, "8'd" + std::to_string(i + 1)));
        const auto array = makeArray(graph, "array", elements);
        const auto low = makeSlice(graph, "low", array, 0, 8);
        graph.bindOutputPort("low", low);
        const auto high = makeSlice(graph, "high", array, 16, 8);
        const auto delayed = graph.createValue(graph.internSymbol("delayed"), 8, false);
        const auto assign = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                  graph.internSymbol("delayed_op"));
        graph.addOperand(assign, high);
        graph.addResult(assign, delayed);
        graph.bindOutputPort("delayed", delayed);

        // The extra assign makes [16,24) arrive after [0,8) has already
        // propagated. Both outputs use the same port root-mask bit.
        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError())
            return fail("DCE failed on a later disjoint ArrayCreate demand");
        if (!graph.findOperation("element0_op") || !graph.findOperation("element2_op") ||
            graph.findOperation("element1_op"))
            return fail("later disjoint demand lost its root reason or retained an undemanded producer");
        if (!graph.valueDef(elements[2]))
            return fail("later disjoint demand left the required high element undriven");
    }

    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("later_disjoint_storage_demand");
        std::vector<::wolvrix::lib::core::ValueId> elements;
        for (int64_t i = 0; i < 3; ++i)
            elements.push_back(makeConst(graph, "element" + std::to_string(i),
                "element" + std::to_string(i) + "_op", 8, false, "8'd" + std::to_string(i + 1)));
        const auto array = makeArray(graph, "array", elements);
        const auto data = graph.createValue(graph.internSymbol("data"), 24, false);
        const auto pack = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign, graph.internSymbol("pack"));
        graph.addOperand(pack, array);
        graph.addResult(pack, data);
        const auto enable = makeConst(graph, "enable", "enable_op", 1, false, "1'b1");
        const auto clock = makeConst(graph, "clock", "clock_op", 1, false, "1'b0");
        const auto state = makeRegisterDecl(graph, "state");
        graph.setAttr(state, "width", int64_t{24});
        graph.setAttr(state, "isSigned", false);
        const auto read = makeRegisterRead(graph, "state", "read", "read_op", 24, false);
        (void)makeRegisterWrite(graph, "state", "write", {enable, data, clock});
        const auto low = makeSlice(graph, "low", read, 0, 8);
        graph.bindOutputPort("low", low);
        const auto high = makeSlice(graph, "high", read, 16, 8);
        const auto delayed = graph.createValue(graph.internSymbol("delayed"), 8, false);
        const auto assign = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                  graph.internSymbol("delayed_op"));
        graph.addOperand(assign, high);
        graph.addResult(assign, delayed);
        graph.bindOutputPort("delayed", delayed);

        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError())
            return fail("DCE failed on a later disjoint storage demand");
        if (!graph.findOperation("state") || !graph.findOperation("read_op") ||
            !graph.findOperation("write") || !graph.findOperation("element0_op") ||
            !graph.findOperation("element2_op") || graph.findOperation("element1_op"))
            return fail("storage region growth lost a root reason or retained an undemanded producer");
    }

    {
        ::wolvrix::lib::core::Design design;
        auto& graph = design.createGraph("frozen_inout_roots");
        const auto in = graph.createValue(graph.internSymbol("io_in"), 8, false);
        const auto out = makeConst(graph, "io_out", "io_out_op", 8, false, "8'h22");
        const auto oe = makeConst(graph, "io_oe", "io_oe_op", 1, false, "1'b1");
        graph.bindInoutPort("io", in, out, oe);
        const auto dead = makeConst(graph, "dead", "dead_op", 8, false, "8'h33");
        const auto orphan = graph.createValue(graph.internSymbol("orphan"), 8, false);
        (void)dead; (void)orphan;
        graph.freeze();
        PassManager manager; manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || !result.changed)
            return fail("DCE on a frozen graph with inout roots failed");
        if (graph.findOperation("dead_op") || graph.findValue("dead") || graph.findValue("orphan"))
            return fail("frozen DCE retained a dead operation or isolated value");
        const auto inValue = graph.findValue("io_in");
        if (!inValue || !graph.valueIsInout(inValue) || graph.valueDef(inValue))
            return fail("frozen DCE must retain the inout input boundary without inventing a producer");
        for (const auto name : {"io_out", "io_oe"}) {
            const auto value = graph.findValue(name);
            if (!value || !graph.valueIsInout(value) || !graph.valueDef(value) ||
                graph.opKind(graph.valueDef(value)) != ::wolvrix::lib::dialect::grh::op::constant || !graph.valueUsers(value).empty())
                return fail("frozen DCE lost an inout output/enable root or damaged its users");
        }
    }

    for (const bool tracing : {false, true})
    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("native_input_boundary_identity");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto native = tree.addNode(tree.root(), "source_identity_from_formal_map");
        const auto unusedNative = tree.addNode(tree.root(), "unused_source_identity");
        const auto bindingNative = tree.addNode(tree.root(), "binding_source_identity");
        const auto inoutNative = tree.addNode(tree.root(), "inout_source_identity");
        const auto deadAlias = tree.addNode(tree.root(), "flattened_input_alias");
        const auto invalidMapped = tree.addNode(tree.root(), "unrelated_source_identity");
        const auto deadLogic = tree.addNode(tree.root(), "dead_logic");
        const auto target = tree.addNode(tree.root(), "consumer");
        const auto input = graph.createValue(graph.internSymbol("physical_input"), 8, false);
        const auto unusedInput = graph.createValue(graph.internSymbol("unused_input"), 8, false);
        const auto bindingInput = graph.createValue(graph.internSymbol("binding_input"), 8, false);
        const auto wrongInput = graph.createValue(graph.internSymbol("unbound_input"), 8, false);
        graph.bindInputPort("io_signal__DOT__leaf", input);
        graph.bindInputPort("unused_port", unusedInput);
        graph.bindInputPort("bound_port", bindingInput);
        graph.bindInputPort("wrong_port", wrongInput);
        const std::array aliases{native, deadAlias};
        graph.setValueSemanticIds(input, aliases);
        graph.setValueSemanticIds(unusedInput, {&unusedNative, 1});
        ::wolvrix::lib::core::SemanticBinding binding;
        binding.semantic = bindingNative;
        binding.value = bindingInput;
        binding.sourceWidth = 8;
        graph.addSemanticBinding(binding);
        const auto inoutInput = graph.createValue(graph.internSymbol("inout_input"), 1, false);
        const auto inoutOutput = makeConst(graph, "inout_output", "inout_output_op", 1, false, "1'b0");
        const auto inoutEnable = makeConst(graph, "inout_enable", "inout_enable_op", 1, false, "1'b1");
        graph.bindInoutPort("bidirectional_port", inoutInput, inoutOutput, inoutEnable);
        graph.setValueSemanticIds(inoutInput, {&inoutNative, 1});

        const auto wrongAnchor = makeConst(graph, "wrong_anchor", "wrong_anchor_op", 8, false, "8'h11");
        graph.setValueSemanticIds(wrongAnchor, {&invalidMapped, 1});
        graph.setOpSemanticIds(graph.valueDef(wrongAnchor), {&invalidMapped, 1});
        const auto unused = graph.createValue(graph.internSymbol("unused_logic"), 8, false);
        const auto unusedAssign = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                        graph.internSymbol("unused_input_logic"));
        graph.addOperand(unusedAssign, unusedInput);
        graph.addResult(unusedAssign, unused);
        graph.setValueSemanticIds(unused, {&deadLogic, 1});
        graph.setOpSemanticIds(unusedAssign, {&deadLogic, 1});
        const auto output = graph.createValue(graph.internSymbol("output"), 8, false);
        const auto assign = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                  graph.internSymbol("consumer_assign"));
        graph.addOperand(assign, input);
        graph.addResult(assign, output);
        graph.bindOutputPort("out", output);
        graph.setValueSemanticIds(output, {&target, 1});
        graph.setOpSemanticIds(assign, {&target, 1});
        graph.addSemanticBoundaryUse({native, target, input, {},
            std::numeric_limits<uint32_t>::max(), "data"});
        graph.setMetadata("firrtl.semanticPortNames", std::vector<std::string>{
            "io_signal__DOT__leaf", "unused_port", "bound_port", "wrong_port", "bidirectional_port", "out"});
        graph.setMetadata("firrtl.semanticPortNodes", std::vector<int64_t>{
            native, unusedNative, bindingNative, invalidMapped, inoutNative, target});
        graph.freeze();
        const auto before = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
        const ::wolvrix::lib::transform::SemanticConnection expected{native, target, "dependency", {}, {}};
        if (!before.complete || before.connections != std::vector{expected})
            return fail("native input fixture must begin with its exact named source boundary");
        ::wolvrix::lib::transform::SemanticExchangeOptions exchangeOptions;
        std::unique_ptr<::wolvrix::lib::transform::SemanticNodeExchange> exchange;
        if (tracing)
        {
            exchangeOptions.directory = "artifacts/f31-native-input-boundary";
            exchangeOptions.pass = "dead-code-elim";
            exchange = std::make_unique<::wolvrix::lib::transform::SemanticNodeExchange>(graph, exchangeOptions);
        }
        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        const auto after = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
        if (!result.success || diagnostics.hasError() || !result.changed ||
            !tree.contains(native) || !tree.contains(unusedNative) || !tree.contains(bindingNative) ||
            !tree.contains(inoutNative) || !tree.contains(target) || tree.contains(deadAlias) ||
            tree.contains(invalidMapped) || tree.contains(deadLogic) || graph.findOperation("unused_input_logic") ||
            graph.findOperation("wrong_anchor_op") || !after.complete || after.connections != before.connections ||
            !graph.validateSemanticTree().empty())
            return fail("DCE must retain exact input boundaries without rooting aliases or unused input logic");
        if (exchange)
        {
            exchange->finish("post-dead-code-elim");
            std::ifstream stream(exchangeOptions.directory / "evolution.tsv");
            std::string line;
            std::vector<::wolvrix::lib::core::SemanticId> proven;
            while (std::getline(stream, line))
            {
                if (!line.starts_with("provenance\t")) continue;
                if (line.find("\"relation\":\"root\"") != std::string::npos)
                    for (const auto value : {input, unusedInput, bindingInput, inoutInput})
                        if (line.find("\"entity_id\":" + std::to_string(value.index) + ",") != std::string::npos)
                            return fail("structural input retention must not create a data-demand root");
                if (line.find("\"start_kind\":\"input_port\"") == std::string::npos) continue;
                for (const auto &[node, name, kind] : std::array{
                    std::tuple{native, "io_signal__DOT__leaf", "input"},
                    std::tuple{unusedNative, "unused_port", "input"},
                    std::tuple{bindingNative, "bound_port", "input"},
                    std::tuple{inoutNative, "bidirectional_port", "inout"}})
                    if (line.find("\"node_id\":" + std::to_string(node) + ",") != std::string::npos &&
                        line.find("\"port_name\":\"" + std::string(name) + "\"") != std::string::npos &&
                        line.find("\"port_kind\":\"" + std::string(kind) + "\"") != std::string::npos)
                        proven.push_back(node);
            }
            if (proven.size() != 4)
                return fail("native input retention must export each exact structural port identity");
        }
        PassManager again;
        again.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics againDiagnostics;
        const auto repeated = again.run(design, againDiagnostics);
        if (!repeated.success || repeated.changed || againDiagnostics.hasError())
            return fail("native input identity retention must be idempotent");
    }

    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("unused_input_does_not_root_logic");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto deadInputAlias = tree.addNode(tree.root(), "dead_input_alias");
        const auto liveInputAlias = tree.addNode(tree.root(), "live_input_alias");
        const auto unusedNode = tree.addNode(tree.root(), "unused_logic");
        const auto outputNode = tree.addNode(tree.root(), "used_logic");
        const auto input = graph.createValue(graph.internSymbol("input"), 8, false);
        graph.bindInputPort("input", input);

        const auto unused = graph.createValue(graph.internSymbol("unused"), 8, false);
        const auto unusedAssign = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                        graph.internSymbol("unused_assign"));
        graph.addOperand(unusedAssign, input);
        graph.addResult(unusedAssign, unused);
        const std::array inputAliases{deadInputAlias, liveInputAlias};
        graph.setValueSemanticIds(input, inputAliases);
        graph.setValueSemanticIds(unused, {&unusedNode, 1});
        graph.setOpSemanticIds(unusedAssign, {&unusedNode, 1});
        graph.addSemanticBoundaryUse({deadInputAlias, unusedNode, input, unusedAssign, 0, "data"});

        const auto used = graph.createValue(graph.internSymbol("used"), 8, false);
        const auto usedAssign = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                      graph.internSymbol("used_assign"));
        graph.addOperand(usedAssign, input);
        graph.addResult(usedAssign, used);
        graph.bindOutputPort("out", used);
        graph.setValueSemanticIds(used, {&outputNode, 1});
        graph.setOpSemanticIds(usedAssign, {&outputNode, 1});
        graph.addSemanticBoundaryUse({liveInputAlias, outputNode, input, usedAssign, 0, "data"});
        graph.addSemanticBoundaryUse({deadInputAlias, unusedNode, input, usedAssign, 0, "data"});

        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || !result.changed ||
            !graph.findValue("input") || !graph.findOperation("used_assign") ||
            graph.findOperation("unused_assign") || tree.contains(deadInputAlias) ||
            !tree.contains(liveInputAlias) || tree.contains(unusedNode) || !tree.contains(outputNode))
            return fail("input aliases must follow their own live users, not a shared live ValueId");
    }

    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("semantic_input_alias_operand_slots");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto highAlias = tree.addNode(tree.root(), "high_input_alias");
        const auto lowAlias = tree.addNode(tree.root(), "low_input_alias");
        const auto consumer = tree.addNode(tree.root(), "consumer");
        const auto input = graph.createValue(graph.internSymbol("input"), 8, false);
        graph.bindInputPort("input", input);
        const std::array aliases{highAlias, lowAlias};
        graph.setValueSemanticIds(input, aliases);

        const auto joined = graph.createValue(graph.internSymbol("joined"), 16, false);
        const auto concat = graph.createOperation(::wolvrix::lib::dialect::grh::op::concat,
                                                  graph.internSymbol("join_inputs"));
        graph.addOperand(concat, input);
        graph.addOperand(concat, input);
        graph.addResult(concat, joined);
        graph.setOpSemanticIds(concat, {&consumer, 1});

        const auto output = graph.createValue(graph.internSymbol("output"), 8, false);
        const auto slice = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceStatic,
                                                 graph.internSymbol("select_low_bits"));
        graph.addOperand(slice, joined);
        graph.addResult(slice, output);
        graph.setAttr(slice, "sliceStart", int64_t{0});
        graph.bindOutputPort("out", output);
        graph.setValueSemanticIds(output, {&consumer, 1});
        graph.setOpSemanticIds(slice, {&consumer, 1});
        graph.addSemanticBoundaryUse({highAlias, consumer, input, concat, 0, "data"});
        graph.addSemanticBoundaryUse({lowAlias, consumer, input, concat, 1, "data"});

        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || !result.changed ||
            tree.contains(highAlias) || !tree.contains(lowAlias) || !tree.contains(consumer))
            return fail("input alias liveness must match the demanded operand slot, not just value and user");
    }

    {
        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("g");

        wolvrix::lib::core::ValueId liveConst = makeConst(graph, "c_live", "c_live_op", 1, false, "1'b1");
        wolvrix::lib::core::ValueId deadConst = makeConst(graph, "c_dead", "c_dead_op", 1, false, "1'b0");
        wolvrix::lib::core::ValueId keptConst = makeConst(graph, "c_keep", "c_keep_op", 1, false, "1'b0");
        graph.addDeclaredSymbol(graph.lookupSymbol("c_keep"));
        (void)keptConst;

        wolvrix::lib::core::ValueId deadTmp = graph.createValue(graph.internSymbol("dead_tmp"), 1, false);
        wolvrix::lib::core::OperationId deadNot = graph.createOperation(
            ::wolvrix::lib::dialect::grh::op::bitNot, graph.internSymbol("dead_not"));
        graph.addOperand(deadNot, deadConst);
        graph.addResult(deadNot, deadTmp);

        wolvrix::lib::core::ValueId out = graph.createValue(graph.internSymbol("out"), 1, false);
        graph.bindOutputPort("out", out);
        wolvrix::lib::core::OperationId assign = graph.createOperation(
            ::wolvrix::lib::dialect::grh::op::assign, graph.internSymbol("assign_out"));
        graph.addOperand(assign, liveConst);
        graph.addResult(assign, out);

        PassManager manager;
        manager.options().keepDeclaredSymbols = true;
        manager.addPass(std::make_unique<DeadCodeElimPass>());

        PassDiagnostics diags;
        PassManagerResult res{};
        try
        {
            res = manager.run(design, diags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during run: ") + ex.what());
        }
        if (!res.success || diags.hasError())
        {
            return fail("Expected DCE to succeed");
        }
        if (!res.changed)
        {
            return fail("Expected DCE to report changes");
        }

        if (graph.findOperation("dead_not").valid())
        {
            return fail("dead_not should be removed");
        }
        if (graph.findOperation("c_dead_op").valid())
        {
            return fail("c_dead_op should be removed");
        }
        if (graph.findValue("c_dead").valid())
        {
            return fail("c_dead value should be removed");
        }
        if (!graph.findOperation("c_live_op").valid())
        {
            return fail("c_live_op should remain");
        }
        if (!graph.findValue("c_live").valid())
        {
            return fail("c_live value should remain");
        }
        if (!graph.findOperation("assign_out").valid())
        {
            return fail("assign_out should remain");
        }
        if (!graph.findOperation("c_keep_op").valid())
        {
            return fail("c_keep_op should remain because it is declared");
        }
        if (!graph.findValue("c_keep").valid())
        {
            return fail("c_keep value should remain because it is declared");
        }
    }

    {
        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("dead_reg_family");

        const auto liveConst = makeConst(graph, "c_live", "c_live_op", 1, false, "1'b1");
        const auto deadCond = makeConst(graph, "dead_cond", "dead_cond_op", 1, false, "1'b1");
        const auto deadData = makeConst(graph, "dead_data", "dead_data_op", 8, false, "8'h12");
        const auto deadClk = makeConst(graph, "dead_clk", "dead_clk_op", 1, false, "1'b1");
        (void)makeRegisterDecl(graph, "reg_dead");
        const auto regDeadRead = makeRegisterRead(graph, "reg_dead", "reg_dead_q", "reg_dead_read", 8, false);
        (void)makeRegisterWrite(graph, "reg_dead", "reg_dead_write", {deadCond, deadData, deadClk});

        const auto deadTmp = graph.createValue(graph.internSymbol("dead_tmp"), 8, false);
        const auto deadNot = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot,
                                                   graph.internSymbol("dead_not"));
        graph.addOperand(deadNot, regDeadRead);
        graph.addResult(deadNot, deadTmp);

        const auto out = graph.createValue(graph.internSymbol("out"), 1, false);
        graph.bindOutputPort("out", out);
        const auto assignOut = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                     graph.internSymbol("assign_out"));
        graph.addOperand(assignOut, liveConst);
        graph.addResult(assignOut, out);

        PassManager manager;
        manager.options().keepDeclaredSymbols = false;
        manager.addPass(std::make_unique<DeadCodeElimPass>());

        PassDiagnostics diags;
        PassManagerResult res{};
        try
        {
            res = manager.run(design, diags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during dead reg family run: ") + ex.what());
        }
        if (!res.success || diags.hasError())
        {
            return fail("Expected dead reg family DCE to succeed");
        }
        if (!res.changed)
        {
            return fail("Expected dead reg family DCE to report changes");
        }

        if (graph.findOperation("reg_dead").valid())
        {
            return fail("dead register declaration should be removed");
        }
        if (graph.findOperation("reg_dead_read").valid())
        {
            return fail("dead register read port should be removed");
        }
        if (graph.findOperation("reg_dead_write").valid())
        {
            return fail("dead register write port should be removed");
        }
        if (graph.findValue("reg_dead_q").valid())
        {
            return fail("dead register read result should be removed");
        }
        if (!graph.findOperation("assign_out").valid())
        {
            return fail("live output assign should remain after dead register pruning");
        }
    }

    {
        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("live_reg_family");

        const auto liveCond = makeConst(graph, "live_cond", "live_cond_op", 1, false, "1'b1");
        const auto liveData = makeConst(graph, "live_data", "live_data_op", 8, false, "8'h34");
        const auto liveClk = makeConst(graph, "live_clk", "live_clk_op", 1, false, "1'b1");
        (void)makeRegisterDecl(graph, "reg_live");
        const auto regLiveRead = makeRegisterRead(graph, "reg_live", "reg_live_q", "reg_live_read", 8, false);
        (void)makeRegisterWrite(graph, "reg_live", "reg_live_write", {liveCond, liveData, liveClk});

        const auto out = graph.createValue(graph.internSymbol("out"), 8, false);
        graph.bindOutputPort("out", out);
        const auto assignOut = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                     graph.internSymbol("assign_out"));
        graph.addOperand(assignOut, regLiveRead);
        graph.addResult(assignOut, out);

        PassManager manager;
        manager.options().keepDeclaredSymbols = false;
        manager.addPass(std::make_unique<DeadCodeElimPass>());

        PassDiagnostics diags;
        PassManagerResult res{};
        try
        {
            res = manager.run(design, diags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during live reg family run: ") + ex.what());
        }
        if (!res.success || diags.hasError())
        {
            return fail("Expected live reg family DCE to succeed");
        }

        if (!graph.findOperation("reg_live").valid())
        {
            return fail("live register declaration should remain");
        }
        if (!graph.findOperation("reg_live_read").valid())
        {
            return fail("live register read port should remain");
        }
        if (!graph.findOperation("reg_live_write").valid())
        {
            return fail("live register write port should remain");
        }
        if (!graph.findOperation("live_data_op").valid())
        {
            return fail("write cone feeding live register should remain");
        }
    }

    {
        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("declared_reg_family");

        const auto keepCond = makeConst(graph, "keep_cond", "keep_cond_op", 1, false, "1'b1");
        const auto keepData = makeConst(graph, "keep_data", "keep_data_op", 8, false, "8'h56");
        const auto keepClk = makeConst(graph, "keep_clk", "keep_clk_op", 1, false, "1'b1");
        (void)makeRegisterDecl(graph, "reg_keep");
        graph.addDeclaredSymbol(graph.lookupSymbol("reg_keep"));
        (void)makeRegisterWrite(graph, "reg_keep", "reg_keep_write", {keepCond, keepData, keepClk});

        const auto liveConst = makeConst(graph, "c_live", "c_live_op", 1, false, "1'b1");
        const auto out = graph.createValue(graph.internSymbol("out"), 1, false);
        graph.bindOutputPort("out", out);
        const auto assignOut = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                     graph.internSymbol("assign_out"));
        graph.addOperand(assignOut, liveConst);
        graph.addResult(assignOut, out);

        PassManager manager;
        manager.options().keepDeclaredSymbols = true;
        manager.addPass(std::make_unique<DeadCodeElimPass>());

        PassDiagnostics diags;
        PassManagerResult res{};
        try
        {
            res = manager.run(design, diags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during declared reg family run: ") + ex.what());
        }
        if (!res.success || diags.hasError())
        {
            return fail("Expected declared reg family DCE to succeed");
        }

        if (!graph.findOperation("reg_keep").valid())
        {
            return fail("declared register declaration should remain");
        }
        if (!graph.findOperation("reg_keep_write").valid())
        {
            return fail("declared register write port should remain");
        }
    }

    {
        wolvrix::lib::core::Design design;
        wolvrix::lib::core::Graph &graph = design.createGraph("report_reg_family");

        const auto liveCond = makeConst(graph, "live_cond", "live_cond_op", 1, false, "1'b1");
        const auto liveData = makeConst(graph, "live_data", "live_data_op", 8, false, "8'h78");
        const auto liveClk = makeConst(graph, "live_clk", "live_clk_op", 1, false, "1'b1");
        (void)makeRegisterDecl(graph, "reg_live_report");
        const auto regLiveRead = makeRegisterRead(graph, "reg_live_report", "reg_live_report_q", "reg_live_report_read", 8, false);
        (void)makeRegisterWrite(graph, "reg_live_report", "reg_live_report_write", {liveCond, liveData, liveClk});

        const auto deadCond = makeConst(graph, "dead_cond", "dead_cond_op", 1, false, "1'b1");
        const auto deadData = makeConst(graph, "dead_data", "dead_data_op", 8, false, "8'h9a");
        const auto deadClk = makeConst(graph, "dead_clk", "dead_clk_op", 1, false, "1'b1");
        (void)makeRegisterDecl(graph, "reg_dead_report");
        (void)makeRegisterRead(graph, "reg_dead_report", "reg_dead_report_q", "reg_dead_report_read", 8, false);
        (void)makeRegisterWrite(graph, "reg_dead_report", "reg_dead_report_write", {deadCond, deadData, deadClk});

        const auto out = graph.createValue(graph.internSymbol("out"), 8, false);
        graph.bindOutputPort("out", out);
        const auto assignOut = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                     graph.internSymbol("assign_out"));
        graph.addOperand(assignOut, regLiveRead);
        graph.addResult(assignOut, out);

        PassManager manager;
        SessionStore session;
        manager.options().keepDeclaredSymbols = false;
        manager.options().session = &session;
        DeadCodeElimOptions options;
        options.outputKey = "dce.report";
        options.sampleLimit = 4;
        manager.addPass(std::make_unique<DeadCodeElimPass>(options));

        PassDiagnostics diags;
        PassManagerResult res{};
        try
        {
            res = manager.run(design, diags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during report reg family run: ") + ex.what());
        }
        if (!res.success || diags.hasError())
        {
            return fail("Expected report reg family DCE to succeed");
        }
        const auto *report = getSessionValue<std::string>(session, "dce.report");
        if (report == nullptr)
        {
            return fail("Expected dead-code-elim report in session");
        }
        if (report->find("\"live\":1") == std::string::npos || report->find("\"dead\":1") == std::string::npos)
        {
            return fail("Expected report to contain live/dead register counts");
        }
        if (report->find("reg_dead_report") == std::string::npos || report->find("reg_live_report") == std::string::npos)
        {
            return fail("Expected report to include register samples");
        }
        if (report->find("\"port\":1") == std::string::npos)
        {
            return fail("Expected report to record live port reachability");
        }
    }

    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("semantic");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", "semantic");
        const auto node = tree.addNode(tree.root(), "dead");
        const auto value = makeConst(graph, "dead", "dead_op", 1, false, "1'b0");
        graph.setOpSemanticIds(graph.valueDef(value), std::span<const ::wolvrix::lib::core::SemanticId>(&node, 1));
        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || !result.changed || diagnostics.hasError() || tree.contains(node) ||
            !graph.operations().empty() || !graph.values().empty() || !graph.validateSemanticTree().empty())
            return fail("DCE must retire dead F28 leaves together with their unused implementation");
        if (tree.pathCount() != 1 || tree.size() != 0)
            return fail("DCE must retain the tree root even when its final leaf is retired");
    }

    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("semantic_boundary_alias");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto producer = tree.addNode(tree.root(), "producer");
        const auto alias = tree.addNode(tree.root(), "alias");
        const auto target = tree.addNode(tree.root(), "target");
        const auto sourceValue = makeConst(graph, "source", "source_op", 1, false, "1'b1");
        graph.setValueSemanticIds(sourceValue, {&producer, 1});
        graph.setOpSemanticIds(graph.valueDef(sourceValue), {&producer, 1});
        const auto aliasValue = graph.createValue(graph.internSymbol("alias_value"), 1, false);
        const auto aliasOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                   graph.internSymbol("alias_op"));
        graph.addOperand(aliasOp, sourceValue);
        graph.addResult(aliasOp, aliasValue);
        graph.setValueSemanticIds(aliasValue, {&alias, 1});
        graph.setOpSemanticIds(aliasOp, {&alias, 1});
        const auto output = graph.createValue(graph.internSymbol("output"), 1, false);
        const auto consumer = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                    graph.internSymbol("consumer"));
        graph.addOperand(consumer, sourceValue);
        graph.addResult(consumer, output);
        graph.bindOutputPort("out", output);
        graph.setValueSemanticIds(output, {&target, 1});
        graph.setOpSemanticIds(consumer, {&target, 1});
        graph.addSemanticBoundaryUse({alias, target, sourceValue, {},
            std::numeric_limits<uint32_t>::max(), "data"});

        const auto before = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
        if (!before.complete || std::find(before.connections.begin(), before.connections.end(),
            ::wolvrix::lib::transform::SemanticConnection{alias, target, "dependency", {}, {}}) == before.connections.end())
            return fail("semantic boundary fixture must begin with the named alias dependency");
        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || !result.changed || tree.contains(alias))
            return fail("DCE may retire a named alias Node whose physical value remains live elsewhere");
        const auto after = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
        if (!after.complete || std::find(after.connections.begin(), after.connections.end(),
            ::wolvrix::lib::transform::SemanticConnection{producer, target, "dependency", {}, {}}) == after.connections.end() ||
            std::find(after.connections.begin(), after.connections.end(),
                ::wolvrix::lib::transform::SemanticConnection{alias, target, "dependency", {}, {}}) != after.connections.end())
            return fail("DCE must expose the surviving physical owner after deleting an alias Node");
    }

    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("semantic_live_operation_without_demand");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto stale = tree.addNode(tree.root(), "stale");
        const auto deadAnchor = makeConst(graph, "dead_anchor", "dead_anchor_op", 8, false, "8'h39");
        graph.setValueSemanticIds(deadAnchor, {&stale, 1});
        graph.setOpSemanticIds(graph.valueDef(deadAnchor), {&stale, 1});
        const auto liveInput = makeConst(graph, "live_input", "live_input_op", 8, false, "8'hc7");
        const auto output = graph.createValue(graph.internSymbol("output"), 8, false);
        const auto liveOperation = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                         graph.internSymbol("live_operation"));
        graph.addOperand(liveOperation, liveInput);
        graph.addResult(liveOperation, output);
        graph.bindOutputPort("out", output);
        graph.setOpSemanticIds(liveOperation, {&stale, 1});

        ::wolvrix::lib::transform::SemanticExchangeOptions exchangeOptions;
        exchangeOptions.directory = "artifacts/f31-dce-residual-anchor";
        exchangeOptions.pass = "dead-code-elim";
        ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, exchangeOptions);
        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || !result.changed || !tree.contains(stale) ||
            graph.findOperation("dead_anchor_op").valid() || !graph.findOperation("live_operation").valid() ||
            graph.opSemanticIds(liveOperation).size() != 1 || graph.opSemanticIds(liveOperation).front() != stale ||
            !graph.semanticNodeAnchors(stale).empty() || !graph.validateSemanticTree().empty())
            return fail("DCE must retain the last owner of a live operation as residual after deleting its dead anchor");
        exchange.finish("post-dead-code-elim");
        std::ifstream stream(exchangeOptions.directory / "evolution.tsv");
        std::ostringstream content;
        content << stream.rdbuf();
        const auto events = content.str();
        if (events.find("residual:") == std::string::npos ||
            events.find("\"relation\":\"residual\",\"entity_kind\":\"operation\",\"entity_id\":" +
                std::to_string(liveOperation.index) + ",\"generation\":0,\"owner_ids\":[" +
                std::to_string(stale) + "]") == std::string::npos ||
            events.find("\"ordinary_retained_owner_count\":0,\"retention_rule\":\"preserve_original_owner_set\"") ==
                std::string::npos)
            return fail("residual retention must publish its exact original operation owner coverage");
    }

    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("semantic_unanchored_live_owner");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto stale = tree.addNode(tree.root(), "unanchored_stale");
        const auto input = makeConst(graph, "live_input", "live_input_op", 8, false, "8'hc7");
        const auto output = graph.createValue(graph.internSymbol("output"), 8, false);
        const auto liveOperation = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                         graph.internSymbol("live_operation"));
        graph.addOperand(liveOperation, input);
        graph.addResult(liveOperation, output);
        graph.bindOutputPort("out", output);
        graph.setOpSemanticIds(liveOperation, std::span<const ::wolvrix::lib::core::SemanticId>(&stale, 1));

        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || result.changed || !tree.contains(stale) ||
            !graph.findOperation("live_operation").valid() ||
            graph.opSemanticIds(liveOperation).size() != 1 || graph.opSemanticIds(liveOperation).front() != stale)
            return fail("DCE must retain an unanchored last owner of live implementation as residual");
    }

    for (const bool reverse : {false, true})
    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph(reverse ? "semantic_residual_reverse" : "semantic_residual_shared");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto first = tree.addNode(tree.root(), "first");
        const auto shared = tree.addNode(tree.root(), "shared");
        const auto last = tree.addNode(tree.root(), "last");
        const auto input = makeConst(graph, "live_input", "live_input_op", 8, false, "8'hc7");
        const auto inputOp = graph.valueDef(input);
        std::array<::wolvrix::lib::core::OperationId, 2> liveOperations;
        const std::array firstOwners{first, shared}, lastOwners{shared, last};
        for (const auto index : reverse ? std::array{1, 0} : std::array{0, 1})
        {
            const auto suffix = std::to_string(index);
            const auto output = graph.createValue(graph.internSymbol("output_" + suffix), 8, false);
            const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                graph.internSymbol("live_operation_" + suffix));
            graph.addOperand(operation, input);
            graph.addResult(operation, output);
            graph.bindOutputPort("out_" + suffix, output);
            graph.setOpSemanticIds(operation, index == 0 ? firstOwners : lastOwners);
            liveOperations[index] = operation;
        }
        ::wolvrix::lib::transform::SemanticExchangeOptions exchangeOptions;
        exchangeOptions.directory = reverse ? "artifacts/f31-dce-residual-reverse" : "artifacts/f31-dce-residual-shared";
        exchangeOptions.pass = "dead-code-elim";
        ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, exchangeOptions);
        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || result.changed || tree.size() != 3 ||
            !tree.contains(first) || !tree.contains(shared) || !tree.contains(last) ||
            !std::ranges::equal(graph.opSemanticIds(liveOperations[0]), firstOwners) ||
            !std::ranges::equal(graph.opSemanticIds(liveOperations[1]), lastOwners) ||
            !graph.opSemanticIds(inputOp).empty() || tree.nextNodeId() != last + 1)
            return fail("residual coverage must preserve original uncertain owner sets independently of operation order");
        exchange.finish("post-dead-code-elim");
        std::ifstream stream(exchangeOptions.directory / "evolution.tsv");
        std::ostringstream content;
        content << stream.rdbuf();
        const auto events = content.str();
        for (const auto &owners : {firstOwners, lastOwners})
            if (events.find("\"owner_ids\":[" + std::to_string(owners[0]) + "," +
                    std::to_string(owners[1]) + "]") == std::string::npos)
                return fail("shared residual evidence must retain the complete original owner set");
        if (events.find("\"owner_count\":2") == std::string::npos)
            return fail("residual provenance must preserve the original shared owner count");
        PassManager again;
        again.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics againDiagnostics;
        const auto repeated = again.run(design, againDiagnostics);
        if (!repeated.success || againDiagnostics.hasError() || repeated.changed || tree.size() != 3)
            return fail("residual owner retention must be idempotent");
    }

    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("semantic_residual_boundary");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto inputAlias = tree.addNode(tree.root(), "input_alias");
        const auto target = tree.addNode(tree.root(), "residual_consumer");
        const auto input = graph.createValue(graph.internSymbol("input"), 8, false);
        graph.bindInputPort("input", input);
        graph.setValueSemanticIds(input, {&inputAlias, 1});
        const auto output = graph.createValue(graph.internSymbol("output"), 8, false);
        const auto consumer = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
            graph.internSymbol("consumer"));
        graph.addOperand(consumer, input);
        graph.addResult(consumer, output);
        graph.bindOutputPort("out", output);
        graph.setOpSemanticIds(consumer, {&target, 1});
        graph.addSemanticBoundaryUse({inputAlias, target, input, consumer, 0, "data"});
        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || result.changed || !tree.contains(inputAlias) ||
            !tree.contains(target) || graph.semanticBoundaryUses().size() != 1)
            return fail("residual consumers must retain their exact live incoming boundary dependencies");
    }

    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("semantic_active_state_without_next_anchor");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto current = tree.addNode(tree.root(), "state_q");
        const auto next = tree.addNode(tree.root(), "state_q$NEXT");
        const auto declaration = makeRegisterDecl(graph, "state");
        const auto read = makeRegisterRead(graph, "state", "state_read", "state_read_op", 8, false);
        const auto enable = makeConst(graph, "write_enable", "write_enable_op", 1, false, "1'b1");
        const auto data = makeConst(graph, "write_data", "write_data_op", 8, false, "8'h5a");
        const auto clock = graph.createValue(graph.internSymbol("clock"), 1, false);
        graph.bindInputPort("clock", clock);
        graph.bindOutputPort("out", read);
        const auto writer = makeRegisterWrite(graph, "state", "state_write", {enable, data, clock});
        graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
        graph.setAttr(writer, "writerOrder", int64_t{0});
        graph.setOpSemanticIds(declaration, std::span<const ::wolvrix::lib::core::SemanticId>(&current, 1));
        graph.setOpSemanticIds(graph.valueDef(read), std::span<const ::wolvrix::lib::core::SemanticId>(&current, 1));
        graph.setOpSemanticIds(writer, std::span<const ::wolvrix::lib::core::SemanticId>(&next, 1));

        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || !tree.contains(current) ||
            !tree.contains(next) || !graph.findOperation("state_write").valid())
            return fail("a live state writer must retain its unanchored next-state SemanticNode");
    }

    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("semantic_shared");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", "semantic_shared");
        const auto live = tree.addNode(tree.root(), "r_3");
        const auto dead = tree.addNode(tree.root(), "r_3_0");
        const auto inputNode = tree.addNode(tree.root(), "input");
        const auto emptyNode = tree.addNode(tree.root(), "empty");
        const auto zeroNode = tree.addNode(tree.root(), "zero");
        const auto output = makeConst(graph, "out", "shared", 8, false, "8'd7");
        const auto deadValue = makeConst(graph, "dead", "dead_op", 8, false, "8'd3");
        const auto input = graph.createValue(1, false);
        graph.bindInputPort("input", input);
        graph.bindOutputPort("output", output);
        graph.setValueSemanticIds(output, std::span<const ::wolvrix::lib::core::SemanticId>(&live, 1));
        graph.setValueSemanticIds(deadValue, std::span<const ::wolvrix::lib::core::SemanticId>(&dead, 1));
        graph.setValueSemanticIds(input, std::span<const ::wolvrix::lib::core::SemanticId>(&inputNode, 1));
        const std::array owners{live, dead};
        graph.setOpSemanticIds(graph.valueDef(output), owners);
        graph.setOpSemanticIds(graph.valueDef(deadValue), std::span<const ::wolvrix::lib::core::SemanticId>(&dead, 1));
        ::wolvrix::lib::core::SemanticBinding zero;
        zero.semantic = zeroNode;
        zero.sourceWidth = 0;
        graph.addSemanticBinding(zero);
        const auto sharedOp = graph.valueDef(output);
        graph.freeze();
        ::wolvrix::lib::transform::SemanticExchangeOptions exchangeOptions;
        exchangeOptions.directory = "artifacts/f31-dce-shared";
        exchangeOptions.pass = "dead-code-elim";
        exchangeOptions.initialStage = "post-split-static-array";
        ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, exchangeOptions);
        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || !result.changed || diagnostics.hasError() ||
            tree.contains(dead) || tree.contains(emptyNode) || tree.contains(inputNode) ||
            !graph.valueIsInput(input) ||
            !tree.contains(zeroNode) || !tree.contains(live) || tree.name(live) != "r_3" ||
            graph.semanticNodeOperations(live) != std::vector<::wolvrix::lib::core::OperationId>{sharedOp} ||
            graph.opSemanticIds(sharedOp).size() != 1 || graph.opSemanticIds(sharedOp)[0] != live ||
            !graph.validateSemanticTree().empty())
            return fail("DCE must clean a dead shared owner, preserving live identities, input and zero-width boundaries");
        exchange.finish("post-dead-code-elim");
        std::ifstream stream(exchangeOptions.directory / "evolution.tsv");
        std::ostringstream content;
        content << stream.rdbuf();
        const auto events = content.str();
        if (!exchange.finished() || events.find("no_observable_node_demand") == std::string::npos ||
            events.find("\"outcome\":\"delete\"") == std::string::npos)
            return fail("DCE must record native reasoned deletion decisions");
        const auto deletionRowMarker = "\tnode\tbefore\t" + std::to_string(dead) + "\t";
        const auto deletionPosition = events.find(deletionRowMarker);
        if (deletionPosition == std::string::npos)
            return fail("DCE must record a delete decision for the retired shared owner");
        const auto rowStart = events.rfind('\n', deletionPosition);
        const auto rowEnd = events.find('\n', deletionPosition);
        const auto deletionRow = std::string_view(events).substr(
            rowStart == std::string::npos ? 0 : rowStart + 1,
            (rowEnd == std::string::npos ? events.size() : rowEnd) -
                (rowStart == std::string::npos ? 0 : rowStart + 1));
        if (deletionRow.find("\"dce_deletion\":{\"rule\":\"dead_owner_anchor\"") == std::string_view::npos ||
            deletionRow.find("\"anchor_count\":1,\"demanded_anchor_count\":0,\"owned_operation_count\":2,\"live_owned_operation_count\":1") == std::string_view::npos ||
            deletionRow.find("\"port_root\":false,\"protected_boundary_root\":false,\"state_family\":false") == std::string_view::npos ||
            deletionRow.find("demanded_by_operation") != std::string_view::npos)
            return fail("DCE deletion evidence must distinguish an undemanded anchor from a shared live operation");
        PassManager again;
        again.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics againDiagnostics;
        const auto repeated = again.run(design, againDiagnostics);
        if (!repeated.success || repeated.changed || againDiagnostics.hasError() ||
            tree.name(live) != "r_3" || tree.nextNodeId() != zeroNode + 1)
            return fail("DCE must be idempotent and must not reuse retired names or IDs");
    }

    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("semantic_shared_state");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto current = tree.addNode(tree.root(), "r_3");
        const auto next = tree.addNode(tree.root(), "r_3$NEXT");
        const auto dead = tree.addNode(tree.root(), "r_3_0");
        const auto declaration = makeRegisterDecl(graph, "state");
        graph.setAttr(declaration, "width", int64_t{8});
        graph.setAttr(declaration, "isSigned", false);
        const auto read = makeRegisterRead(graph, "state", "read", "read_op", 8, false);
        const auto data = makeConst(graph, "data", "data_op", 8, false, "8'h51");
        const auto old = makeConst(graph, "dead", "dead_op", 8, false, "8'h33");
        const auto yes = makeConst(graph, "yes", "yes_op", 1, false, "1'b1");
        const auto clock = graph.createValue(1, false);
        graph.bindInputPort("clock", clock);
        graph.bindOutputPort("result", read);
        const auto writer = makeRegisterWrite(graph, "state", "write", {yes, data, clock});
        graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
        graph.setAttr(writer, "writerOrder", int64_t{0});
        const std::array declarationOwners{current, dead}, writerOwners{next, dead};
        graph.setOpSemanticIds(declaration, declarationOwners);
        graph.setOpSemanticIds(writer, writerOwners);
        graph.setOpSemanticIds(graph.valueDef(read), std::span<const ::wolvrix::lib::core::SemanticId>(&current, 1));
        graph.setOpSemanticIds(graph.valueDef(data), std::span<const ::wolvrix::lib::core::SemanticId>(&next, 1));
        graph.setOpSemanticIds(graph.valueDef(old), std::span<const ::wolvrix::lib::core::SemanticId>(&dead, 1));
        graph.setValueSemanticIds(read, std::span<const ::wolvrix::lib::core::SemanticId>(&current, 1));
        graph.setValueSemanticIds(data, std::span<const ::wolvrix::lib::core::SemanticId>(&next, 1));
        graph.setValueSemanticIds(old, std::span<const ::wolvrix::lib::core::SemanticId>(&dead, 1));
        graph.freeze();
        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || !result.changed || tree.contains(dead) ||
            !tree.contains(current) || !tree.contains(next) || tree.name(current) != "r_3" ||
            tree.name(next) != "r_3$NEXT" || graph.opSemanticIds(declaration).size() != 1 ||
            graph.opSemanticIds(declaration).front() != current || graph.opSemanticIds(writer).size() != 1 ||
            graph.opSemanticIds(writer).front() != next || !graph.validateSemanticTree().empty())
            return fail("no-result state declarations/writers must not keep a dead shared owner alive");
        PassManager again;
        again.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics againDiagnostics;
        const auto repeated = again.run(design, againDiagnostics);
        if (!repeated.success || repeated.changed || againDiagnostics.hasError())
            return fail("shared state owner retirement must be idempotent");
    }

    for (const std::string clockMode : {"direct", "alias", "gated"})
    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("f31_dce_" + clockMode + "_clock");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto current = tree.addNode(tree.root(), "state_q");
        const auto next = tree.addNode(tree.root(), "state_q$NEXT");
        const auto sourceClock = tree.addNode(tree.root(), "clock_source");
        const auto clockNode = clockMode == "direct" ? sourceClock :
            tree.addNode(tree.root(), clockMode == "alias" ? "clock_alias" : "clock_gated");
        const auto resetSource = tree.addNode(tree.root(), "reset_source");
        const auto resetEvent = tree.addNode(tree.root(), "reset_event");

        const auto clockInput = graph.createValue(graph.internSymbol("clock_input"), 1, false);
        graph.bindInputPort("clock", clockInput);
        graph.setValueSemanticIds(clockInput, std::span<const ::wolvrix::lib::core::SemanticId>(&sourceClock, 1));
        ::wolvrix::lib::core::ValueId eventClock = clockInput;
        ::wolvrix::lib::core::SemanticId gateNode = 0;
        ::wolvrix::lib::core::ValueId gateEnable = ::wolvrix::lib::core::ValueId::invalid();
        if (clockMode == "alias")
        {
            eventClock = graph.createValue(graph.internSymbol("clock_alias_value"), 1, false);
            const auto alias = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                     graph.internSymbol("clock_alias_op"));
            graph.addOperand(alias, clockInput);
            graph.addResult(alias, eventClock);
            graph.setValueSemanticIds(eventClock, std::span<const ::wolvrix::lib::core::SemanticId>(&clockNode, 1));
            graph.setOpSemanticIds(alias, std::span<const ::wolvrix::lib::core::SemanticId>(&clockNode, 1));
        }
        else if (clockMode == "gated")
        {
            gateNode = tree.addNode(tree.root(), "clock_gate_enable");
            gateEnable = graph.createValue(graph.internSymbol("clock_gate_enable"), 1, false);
            graph.bindInputPort("clock_gate_enable", gateEnable);
            graph.setValueSemanticIds(gateEnable, std::span<const ::wolvrix::lib::core::SemanticId>(&gateNode, 1));
            eventClock = graph.createValue(graph.internSymbol("clock_gated_value"), 1, false);
            const auto gate = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitAnd,
                                                    graph.internSymbol("clock_gated_op"));
            graph.addOperand(gate, clockInput);
            graph.addOperand(gate, gateEnable);
            graph.addResult(gate, eventClock);
            graph.setValueSemanticIds(eventClock, std::span<const ::wolvrix::lib::core::SemanticId>(&clockNode, 1));
            graph.setOpSemanticIds(gate, std::span<const ::wolvrix::lib::core::SemanticId>(&clockNode, 1));
        }

        const auto resetInput = graph.createValue(graph.internSymbol("reset_input"), 1, false);
        graph.bindInputPort("reset", resetInput);
        graph.setValueSemanticIds(resetInput, std::span<const ::wolvrix::lib::core::SemanticId>(&resetSource, 1));
        const auto resetValue = graph.createValue(graph.internSymbol("reset_event_value"), 1, false);
        const auto resetAlias = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                      graph.internSymbol("reset_event_op"));
        graph.addOperand(resetAlias, resetInput);
        graph.addResult(resetAlias, resetValue);
        graph.setValueSemanticIds(resetValue, std::span<const ::wolvrix::lib::core::SemanticId>(&resetEvent, 1));
        graph.setOpSemanticIds(resetAlias, std::span<const ::wolvrix::lib::core::SemanticId>(&resetEvent, 1));

        const auto declaration = makeRegisterDecl(graph, "state");
        graph.setAttr(declaration, "width", int64_t{8});
        graph.setAttr(declaration, "isSigned", false);
        graph.setOpSemanticIds(declaration, std::span<const ::wolvrix::lib::core::SemanticId>(&current, 1));
        const auto read = makeRegisterRead(graph, "state", "state_read", "state_read_op", 8, false);
        graph.setValueSemanticIds(read, std::span<const ::wolvrix::lib::core::SemanticId>(&current, 1));
        graph.setOpSemanticIds(graph.valueDef(read), std::span<const ::wolvrix::lib::core::SemanticId>(&current, 1));
        graph.bindOutputPort("state_out", read);

        const auto enable = makeConst(graph, "write_enable", "write_enable_op", 1, false, "1'b1");
        const auto data = makeConst(graph, "write_data", "write_data_op", 8, false, "8'h5a");
        graph.setValueSemanticIds(data, std::span<const ::wolvrix::lib::core::SemanticId>(&next, 1));
        graph.setOpSemanticIds(graph.valueDef(data), std::span<const ::wolvrix::lib::core::SemanticId>(&next, 1));
        const auto writer = makeRegisterWrite(graph, "state", "state_write",
                                              {enable, data, eventClock, resetValue});
        graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge", "negedge"});
        graph.setAttr(writer, "writerOrder", int64_t{0});
        if (clockMode == "direct") graph.setAttr(writer, "firrtl.clockOperand", int64_t{2});
        graph.setOpSemanticIds(writer, std::span<const ::wolvrix::lib::core::SemanticId>(&next, 1));
        if (clockMode == "direct")
            graph.addSemanticBoundaryUse({sourceClock, next, clockInput, writer, 2, "clock"});
        else if (clockMode == "alias")
            graph.addSemanticBoundaryUse({sourceClock, clockNode, clockInput,
                graph.findOperation("clock_alias_op"), 0, "clock"});
        else
        {
            graph.addSemanticBoundaryUse({sourceClock, clockNode, clockInput,
                graph.findOperation("clock_gated_op"), 0, "clock"});
            graph.addSemanticBoundaryUse({gateNode, clockNode, gateEnable,
                graph.findOperation("clock_gated_op"), 1, "data"});
        }
        graph.addSemanticBoundaryUse({resetSource, resetEvent, resetInput, resetAlias, 0, "reset"});
        graph.freeze();

        std::unique_ptr<::wolvrix::lib::transform::SemanticNodeExchange> exchange;
        ::wolvrix::lib::transform::SemanticExchangeOptions exchangeOptions;
        if (clockMode == "direct") {
            exchangeOptions.directory = "artifacts/f31-live-state-clock-witness";
            exchangeOptions.pass = "dead-code-elim";
            exchange = std::make_unique<::wolvrix::lib::transform::SemanticNodeExchange>(graph, exchangeOptions);
        }
        const auto nextNodeId = tree.nextNodeId();
        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || !graph.findOperation("state_write") ||
            !graph.findOperation("reset_event_op") ||
            (clockMode == "alias" && !graph.findOperation("clock_alias_op")) ||
            (clockMode == "gated" && !graph.findOperation("clock_gated_op")))
            return fail("DCE dropped a live " + clockMode + " clock or reset event dependency");

        const std::vector<std::pair<::wolvrix::lib::core::SemanticId, std::string>> expectedNodes{
            {current, "state_q"}, {next, "state_q$NEXT"},
            {sourceClock, "clock_source"}, {clockNode, clockMode == "direct" ? "clock_source" :
                (clockMode == "alias" ? "clock_alias" : "clock_gated")},
            {resetSource, "reset_source"}, {resetEvent, "reset_event"}};
        for (const auto &[node, expectedName] : expectedNodes)
        {
            if (!tree.contains(node) || tree.name(node) != expectedName)
                return fail("DCE changed a SemanticNode ID/name for the " + clockMode + " clock case");
        }
        gateNode = clockMode == "gated" ? tree.findNode(tree.root(), "clock_gate_enable") :
            ::wolvrix::lib::core::SemanticId{};
        if ((clockMode == "gated" && (!tree.contains(gateNode) ||
                                       tree.name(gateNode) != "clock_gate_enable")) ||
            tree.nextNodeId() != nextNodeId || !graph.validateSemanticTree().empty())
            return fail("DCE changed a gated-clock Node or created/restructured semantic Nodes");
        if (exchange) {
            exchange->finish("post-dead-code-elim");
            std::ifstream stream(exchangeOptions.directory / "evolution.tsv");
            std::string line;
            bool sourceWitness = false, writerWitness = false, boundaryStart = false, aliasAnchor = false;
            while (std::getline(stream, line)) {
                if (line.starts_with("provenance\t") &&
                    line.find("\"node_id\":" + std::to_string(sourceClock) + ",") != std::string::npos) {
                    boundaryStart = boundaryStart ||
                        line.find("\"start_kind\":\"boundary_use\"") != std::string::npos;
                    aliasAnchor = aliasAnchor ||
                        line.find("\"start_kind\":\"anchor\"") != std::string::npos;
                }
                if (!line.starts_with("decision\t")) continue;
                if (line.find("\tnode\tbefore\t" + std::to_string(sourceClock) + "\t") != std::string::npos)
                    sourceWitness = line.find("boundary_source=" + std::to_string(sourceClock)) != std::string::npos &&
                        line.find(";boundary_target=" + std::to_string(next)) != std::string::npos &&
                        line.find(";boundary_user=" + std::to_string(writer.index)) != std::string::npos &&
                        line.find(";boundary_operand_index=2;boundary_kind=clock") != std::string::npos;
                if (line.find("\tnode\tbefore\t" + std::to_string(next) + "\t") != std::string::npos)
                    writerWitness = line.find("active_state_operation=" + std::to_string(writer.index)) != std::string::npos &&
                        line.find(";active_state_clock_operand=2;active_state_clock_value=" +
                            std::to_string(clockInput.index)) != std::string::npos;
            }
            if (!sourceWitness || !writerWitness || !boundaryStart || aliasAnchor)
                return fail("live state clock proof must export the exact writer operand slot and Value");
        }
    }

    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("retention_witness");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto source = tree.addNode(tree.root(), "source");
        const auto consumer = tree.addNode(tree.root(), "consumer");
        const auto data = makeConst(graph, "data", "constant", 8, false, "8'ha7");
        const auto constant = graph.valueDef(data);
        const auto unused = makeConst(graph, "unused", "unused_constant", 8, false, "8'h5c");
        const auto unusedOperation = graph.valueDef(unused);
        const auto output = graph.createValue(8, false);
        const auto assign = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign);
        graph.addOperand(assign, data);
        graph.addResult(assign, output);
        graph.bindOutputPort("out", output);
        graph.setValueSemanticIds(data, std::span<const ::wolvrix::lib::core::SemanticId>(&source, 1));
        graph.setOpSemanticIds(unusedOperation, std::span<const ::wolvrix::lib::core::SemanticId>(&source, 1));
        const std::array<::wolvrix::lib::core::SemanticId, 2> constantOwners{source, consumer};
        graph.setOpSemanticIds(constant, constantOwners);
        graph.setValueSemanticIds(output, std::span<const ::wolvrix::lib::core::SemanticId>(&consumer, 1));
        graph.setOpSemanticIds(assign, std::span<const ::wolvrix::lib::core::SemanticId>(&consumer, 1));
        ::wolvrix::lib::transform::SemanticExchangeOptions options;
        options.directory = "artifacts/f31-retention-witness";
        options.pass = "dead-code-elim";
        ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || !result.changed ||
            graph.findOperation("unused_constant").valid())
            return fail("DCE must remove an unused owned operation while retaining its observable Node");
        exchange.finish("post-dead-code-elim");
        std::ifstream stream(options.directory / "evolution.tsv");
        std::string line;
        bool witnessed = false, witnessedOperationRemoval = false, provenanceHeader = false;
        bool outputRoot = false, valueDefinition = false, operandUse = false, sourceStart = false;
        bool sharedOwnerMembership = false;
        while (std::getline(stream, line)) {
            if (line.starts_with("header\t"))
                provenanceHeader = line.find("\"liveness_provenance\":\"dce-causality.v1\"") != std::string::npos;
            if (line.starts_with("provenance\t")) {
                outputRoot = outputRoot || (line.find("\"relation\":\"root\"") != std::string::npos &&
                    line.find("\"entity_id\":" + std::to_string(output.index)) != std::string::npos &&
                    line.find("\"root_kind\":\"output_port\"") != std::string::npos);
                valueDefinition = valueDefinition || (line.find("\"edge_kind\":\"value_definition\"") != std::string::npos &&
                    line.find("\"from_id\":" + std::to_string(output.index)) != std::string::npos &&
                    line.find("\"to_id\":" + std::to_string(assign.index)) != std::string::npos);
                operandUse = operandUse || (line.find("\"edge_kind\":\"operation_operand\"") != std::string::npos &&
                    line.find("\"from_id\":" + std::to_string(assign.index)) != std::string::npos &&
                    line.find("\"to_id\":" + std::to_string(data.index)) != std::string::npos &&
                    line.find("\"slot\":0") != std::string::npos);
                sourceStart = sourceStart || (line.find("\"start_kind\":\"anchor\"") != std::string::npos &&
                    line.find("\"node_id\":" + std::to_string(source)) != std::string::npos &&
                    line.find("\"entity_id\":" + std::to_string(data.index)) != std::string::npos);
                sharedOwnerMembership = sharedOwnerMembership ||
                    (line.find("\"start_kind\":\"owned_operation\"") != std::string::npos &&
                     line.find("\"node_id\":" + std::to_string(source) + ",") != std::string::npos &&
                     line.find("\"entity_id\":" + std::to_string(constant.index) + ",") != std::string::npos &&
                     line.find("\"owner_count\":2") != std::string::npos);
            }
            if (line.starts_with("decision\t") &&
                line.find("\tnode\tbefore\t" + std::to_string(source) + "\t") != std::string::npos)
                witnessed = witnessed || (line.find("anchor_value=" + std::to_string(data.index)) != std::string::npos &&
                    line.find(";operation=" + std::to_string(constant.index)) != std::string::npos &&
                    line.find("demanded_by_operation=" + std::to_string(assign.index)) != std::string::npos &&
                    line.find("\"blocker_node_ids\":[" + std::to_string(consumer) + "]") != std::string::npos);
            if (line.starts_with("decision\t0\t") &&
                line.find("owned_operations_removed;count=1;hash=") != std::string::npos &&
                line.find("\tnode\tbefore\t" + std::to_string(source) + "\t") != std::string::npos &&
                line.find("\"first_operation\":" + std::to_string(unusedOperation.index)) != std::string::npos &&
                line.find("\"last_operation\":" + std::to_string(unusedOperation.index)) != std::string::npos)
                witnessedOperationRemoval = true;
        }
        if (!witnessed || !witnessedOperationRemoval || !provenanceHeader || !outputRoot ||
            !valueDefinition || !operandUse || !sourceStart || !sharedOwnerMembership)
            return fail("retained Node must cite demand, a root-to-value causal chain, and removed operations");
    }

    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("declared_storage_root_identity");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto storageNode = tree.addNode(tree.root(), "declared_storage");
        const auto registerDecl = makeRegisterDecl(graph, "declared_state");
        graph.addDeclaredSymbol(graph.lookupSymbol("declared_state"));
        graph.setOpSemanticIds(registerDecl, {&storageNode, 1});
        const auto enable = makeConst(graph, "enable", "enable_op", 1, false, "1'b1");
        const auto data = makeConst(graph, "data", "data_op", 8, false, "8'h5a");
        const auto clock = makeConst(graph, "clock", "clock_op", 1, false, "1'b0");
        const auto write = makeRegisterWrite(graph, "declared_state", "declared_state_write",
                                             {enable, data, clock});
        graph.setOpSemanticIds(write, {&storageNode, 1});
        ::wolvrix::lib::transform::SemanticExchangeOptions options;
        options.directory = "artifacts/f31-declared-storage-root";
        options.pass = "dead-code-elim";
        ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
        PassManager manager;
        manager.options().keepDeclaredSymbols = true;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || !graph.findOperation("declared_state").valid() ||
            !graph.findOperation("declared_state_write").valid())
            return fail("declared-storage root fixture must retain its register family");
        exchange.finish("post-dead-code-elim");
        std::ifstream stream(options.directory / "evolution.tsv");
        std::string line;
        bool rootIdentityWitness = false;
        while (std::getline(stream, line))
            if (line.starts_with("provenance\t") &&
                line.find("\"root_kind\":\"declared_storage\"") != std::string::npos &&
                line.find("\"entity_kind\":\"operation\"") != std::string::npos &&
                line.find("\"entity_id\":" + std::to_string(registerDecl.index)) != std::string::npos &&
                line.find("\"root_identity\":" + std::to_string(registerDecl.index)) != std::string::npos &&
                line.find("\"root_identity_generation\":0") != std::string::npos &&
                line.find("\"storage_symbol\":\"declared_state\"") != std::string::npos)
                rootIdentityWitness = true;
        if (!rootIdentityWitness)
            return fail("declared-storage root must export its exact declaration identity and storage symbol");
    }

    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("system_task_clock_retention_witness");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto clockNode = tree.addNode(tree.root(), "clock_alias");
        const auto effectNode = tree.addNode(tree.root(), "effect");
        const auto clock = graph.createValue(graph.internSymbol("clock"), 1, false);
        graph.bindInputPort("clock", clock);
        graph.setValueSemanticIds(clock, {&clockNode, 1});
        const auto task = graph.createOperation(::wolvrix::lib::dialect::grh::op::systemTask,
                                                graph.internSymbol("system_task"));
        graph.addOperand(task, clock);
        graph.setAttr(task, "name", std::string("write"));
        graph.setOpSemanticIds(task, {&effectNode, 1});
        graph.addSemanticBoundaryUse({clockNode, effectNode, clock, task, 0, "clock"});
        ::wolvrix::lib::transform::SemanticExchangeOptions options;
        options.directory = "artifacts/f31-system-task-clock-retention";
        options.pass = "dead-code-elim";
        ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || diagnostics.hasError() || !tree.contains(clockNode) ||
            !tree.contains(effectNode) || !graph.findOperation("system_task"))
            return fail("a live SystemTask clock operand must retain its boundary Node");
        exchange.finish("post-dead-code-elim");
        std::ifstream stream(options.directory / "evolution.tsv");
        std::string line;
        bool clockUseWitness = false, taskRootWitness = false;
        while (std::getline(stream, line)) {
            if (!line.starts_with("decision\t")) continue;
            if (line.find("\tnode\tbefore\t" + std::to_string(clockNode) + "\t") != std::string::npos)
                clockUseWitness = line.find("boundary_source=" + std::to_string(clockNode)) != std::string::npos &&
                    line.find(";boundary_target=" + std::to_string(effectNode)) != std::string::npos &&
                    line.find(";boundary_user=" + std::to_string(task.index)) != std::string::npos &&
                    line.find(";boundary_operand_index=0;boundary_kind=clock") != std::string::npos;
            if (line.find("\tnode\tbefore\t" + std::to_string(effectNode) + "\t") != std::string::npos)
                taskRootWitness = line.find("effect_root_operation=" + std::to_string(task.index)) != std::string::npos &&
                    line.find(";effect_root_kind=system_task;effect_root_operand_count=1;effect_root_clock_operand=0;effect_root_clock_value=" +
                        std::to_string(clock.index)) != std::string::npos;
        }
        if (!clockUseWitness || !taskRootWitness)
            return fail("SystemTask clock retention must cite its exact operand and live task root");
    }

    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("hierarchical_trace_boundary");
        auto &tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto path = tree.addPath(tree.root(), "child");
        const auto node = tree.addNode(path, "dead");
        const auto value = makeConst(graph, "dead", "dead_op", 8, false, "8'h49");
        const auto operation = graph.valueDef(value);
        graph.setValueSemanticIds(value, std::span<const ::wolvrix::lib::core::SemanticId>(&node, 1));
        graph.setOpSemanticIds(operation, std::span<const ::wolvrix::lib::core::SemanticId>(&node, 1));
        const auto before = graph.semanticNodeState(node);
        const auto valueCount = graph.values().size(), operationCount = graph.operations().size();
        DeadCodeElimOptions privateOptions;
        privateOptions.traceSemanticNodes = "artifacts/f31-hierarchical-private.jsonl";
        std::filesystem::remove(privateOptions.traceSemanticNodes);
        PassManager rejected;
        rejected.addPass(std::make_unique<DeadCodeElimPass>(privateOptions));
        PassDiagnostics rejectedDiagnostics;
        const auto refusal = rejected.run(design, rejectedDiagnostics);
        if (refusal.success || !rejectedDiagnostics.hasError() || refusal.changed ||
            graph.values().size() != valueCount || graph.operations().size() != operationCount ||
            graph.semanticNodeState(node) != before || tree.pathCount() != 2 ||
            std::filesystem::exists(privateOptions.traceSemanticNodes))
            return fail("private JSONL must reject hierarchical Path context before any IR or trace mutation");
        ::wolvrix::lib::transform::SemanticExchangeOptions publicOptions;
        publicOptions.directory = "artifacts/f31-hierarchical-public";
        publicOptions.pass = "dead-code-elim";
        ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, publicOptions);
        PassManager supported;
        supported.addPass(std::make_unique<DeadCodeElimPass>());
        supported.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics supportedDiagnostics;
        const auto result = supported.run(design, supportedDiagnostics);
        if (!result.success || supportedDiagnostics.hasError() || !result.changed || tree.contains(node) ||
            tree.pathCount() != 1 || !graph.operations().empty() || !graph.values().empty())
            return fail("public exchange must support hierarchical dead Node and empty Path retirement");
        exchange.finish("post-dead-code-elim");
    }

    return 0;
}
