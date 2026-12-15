#include "core/wolvrix.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "core/transform.hpp"
#include "transform/pass_factory.hpp"
#include "transform/mux_tree_fold.hpp"
#include "transform/register_write_normalize.hpp"
#include "transform/verify.hpp"

#include <functional>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

using namespace wolvrix::lib::transform;
using namespace wolvrix::lib::core;

namespace
{

    int fail(const std::string &message)
    {
        std::cerr << "[mux-tree-fold-tests] " << message << '\n';
        return 1;
    }


    ::wolvrix::lib::core::ValueId makeConst(::wolvrix::lib::core::Graph &graph, const std::string &name, int64_t width,
                           const std::string &literal)
    {
        const ::wolvrix::lib::core::ValueId val =
            graph.createValue(graph.internSymbol(name), static_cast<int32_t>(width), false);
        const ::wolvrix::lib::core::OperationId op =
            graph.createOperation(::wolvrix::lib::dialect::grh::op::constant, graph.internSymbol(name + "_op"));
        graph.addResult(op, val);
        graph.setAttr(op, "constValue", literal);
        return val;
    }

    ::wolvrix::lib::core::ValueId makeInput(::wolvrix::lib::core::Graph &graph, const std::string &name, int64_t width)
    {
        const ::wolvrix::lib::core::ValueId val =
            graph.createValue(graph.internSymbol(name), static_cast<int32_t>(width), false);
        graph.bindInputPort(name, val);
        return val;
    }

    ::wolvrix::lib::core::OperationId makeRegisterArray(::wolvrix::lib::core::Graph &graph, const std::string &sym,
                                       int64_t elemWidth, int64_t elems)
    {
        const ::wolvrix::lib::core::OperationId op =
            graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol(sym));
        graph.setAttr(op, "width", elems * elemWidth);
        graph.setAttr(op, "isSigned", false);
        graph.setAttr(op, "shape", std::vector<int64_t>{elems});
        return op;
    }

    ::wolvrix::lib::core::OperationId makeRegister(::wolvrix::lib::core::Graph &graph, const std::string &sym, int64_t width)
    {
        const ::wolvrix::lib::core::OperationId op =
            graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol(sym));
        graph.setAttr(op, "width", width);
        graph.setAttr(op, "isSigned", false);
        return op;
    }

    ::wolvrix::lib::core::OperationId makeLatch(::wolvrix::lib::core::Graph &graph, const std::string &sym, int64_t width)
    {
        const ::wolvrix::lib::core::OperationId op =
            graph.createOperation(::wolvrix::lib::dialect::grh::op::latch, graph.internSymbol(sym));
        graph.setAttr(op, "width", width);
        graph.setAttr(op, "isSigned", false);
        return op;
    }

    ::wolvrix::lib::core::ValueId makeReadElem(::wolvrix::lib::core::Graph &graph, const std::string &regSym,
                              const std::string &name, ::wolvrix::lib::core::ValueId constIndex,
                              int64_t elemWidth)
    {
        const ::wolvrix::lib::core::ValueId val =
            graph.createValue(graph.internSymbol(name), static_cast<int32_t>(elemWidth), false);
        const ::wolvrix::lib::core::OperationId op = graph.createOperation(
            ::wolvrix::lib::dialect::grh::op::registerReadArrayPort, graph.internSymbol(name + "_op"));
        graph.addOperand(op, constIndex);
        graph.addResult(op, val);
        graph.setAttr(op, "regSymbol", regSym);
        return val;
    }

    ::wolvrix::lib::core::ValueId makeReadWhole(::wolvrix::lib::core::Graph &graph, const std::string &storageSym,
                               const std::string &name, int64_t width, bool latch = false)
    {
        const ::wolvrix::lib::core::ValueId val =
            graph.createValue(graph.internSymbol(name), static_cast<int32_t>(width), false);
        const ::wolvrix::lib::core::OperationKind kind = latch ? ::wolvrix::lib::dialect::grh::op::latchReadPort
                                              : ::wolvrix::lib::dialect::grh::op::registerReadPort;
        const ::wolvrix::lib::core::OperationId op = graph.createOperation(kind, graph.internSymbol(name + "_op"));
        graph.addResult(op, val);
        graph.setAttr(op, latch ? "latchSymbol" : "regSymbol", storageSym);
        return val;
    }

    ::wolvrix::lib::core::ValueId makeOp1(::wolvrix::lib::core::Graph &graph, ::wolvrix::lib::core::OperationKind kind, const std::string &name,
                         int64_t width, ::wolvrix::lib::core::ValueId a)
    {
        const ::wolvrix::lib::core::ValueId val =
            graph.createValue(graph.internSymbol(name), static_cast<int32_t>(width), false);
        const ::wolvrix::lib::core::OperationId op = graph.createOperation(kind, graph.internSymbol(name + "_op"));
        graph.addOperand(op, a);
        graph.addResult(op, val);
        return val;
    }

    ::wolvrix::lib::core::ValueId makeOp2(::wolvrix::lib::core::Graph &graph, ::wolvrix::lib::core::OperationKind kind, const std::string &name,
                         int64_t width, ::wolvrix::lib::core::ValueId a, ::wolvrix::lib::core::ValueId b)
    {
        const ::wolvrix::lib::core::ValueId val =
            graph.createValue(graph.internSymbol(name), static_cast<int32_t>(width), false);
        const ::wolvrix::lib::core::OperationId op = graph.createOperation(kind, graph.internSymbol(name + "_op"));
        graph.addOperand(op, a);
        graph.addOperand(op, b);
        graph.addResult(op, val);
        return val;
    }

    ::wolvrix::lib::core::ValueId makeMux(::wolvrix::lib::core::Graph &graph, const std::string &name, int64_t width,
                         ::wolvrix::lib::core::ValueId cond, ::wolvrix::lib::core::ValueId thenV, ::wolvrix::lib::core::ValueId elseV)
    {
        const ::wolvrix::lib::core::ValueId val =
            graph.createValue(graph.internSymbol(name), static_cast<int32_t>(width), false);
        const ::wolvrix::lib::core::OperationId op =
            graph.createOperation(::wolvrix::lib::dialect::grh::op::mux, graph.internSymbol(name + "_op"));
        graph.addOperand(op, cond);
        graph.addOperand(op, thenV);
        graph.addOperand(op, elseV);
        graph.addResult(op, val);
        return val;
    }

    void makeArrayWrite(::wolvrix::lib::core::Graph &graph, ::wolvrix::lib::dialect::grh::WriterOrder& writerOrder, const std::string &name, const std::string &regSym,
                        ::wolvrix::lib::core::ValueId enable, ::wolvrix::lib::core::ValueId index, ::wolvrix::lib::core::ValueId data,
                        ::wolvrix::lib::core::ValueId clock)
    {
        const ::wolvrix::lib::core::OperationId op = graph.createOperation(
            ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort, graph.internSymbol(name));
        graph.addOperand(op, enable);
        graph.addOperand(op, index);
        graph.addOperand(op, data);
        graph.addOperand(op, clock);
        graph.setAttr(op, "regSymbol", regSym);
        writerOrder.assign(graph, op, regSym);
        graph.setAttr(op, "eventEdge", std::vector<std::string>{"posedge"});
    }

    ::wolvrix::lib::core::OperationId makeWholeWrite(::wolvrix::lib::core::Graph &graph, ::wolvrix::lib::dialect::grh::WriterOrder& writerOrder, const std::string &name,
                                    const std::string &regSym, ::wolvrix::lib::core::ValueId enable,
                                    ::wolvrix::lib::core::ValueId data, ::wolvrix::lib::core::ValueId clock,
                                    bool masked = false, ::wolvrix::lib::core::ValueId mask = {})
    {
        const ::wolvrix::lib::core::OperationKind kind = masked ? ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort
                                               : ::wolvrix::lib::dialect::grh::op::registerWritePort;
        const ::wolvrix::lib::core::OperationId op = graph.createOperation(kind, graph.internSymbol(name));
        graph.addOperand(op, enable);
        graph.addOperand(op, data);
        if (masked) graph.addOperand(op, mask);
        graph.addOperand(op, clock);
        graph.setAttr(op, "regSymbol", regSym);
        writerOrder.assign(graph, op, regSym);
        graph.setAttr(op, "eventEdge", std::vector<std::string>{"posedge"});
        return op;
    }

    ::wolvrix::lib::core::OperationId makeLatchWrite(::wolvrix::lib::core::Graph &graph, ::wolvrix::lib::dialect::grh::WriterOrder& writerOrder, const std::string &name,
                                    const std::string &latchSym, ::wolvrix::lib::core::ValueId enable,
                                    ::wolvrix::lib::core::ValueId data, ::wolvrix::lib::core::ValueId mask)
    {
        const ::wolvrix::lib::core::OperationId op = graph.createOperation(
            ::wolvrix::lib::dialect::grh::op::latchWritePort, graph.internSymbol(name));
        graph.addOperand(op, enable);
        graph.addOperand(op, data);
        graph.addOperand(op, mask);
        graph.setAttr(op, "latchSymbol", latchSym);
        writerOrder.assign(graph, op, latchSym);
        return op;
    }

    ::wolvrix::lib::core::OperationId makeArrayMaskWrite(::wolvrix::lib::core::Graph &graph, ::wolvrix::lib::dialect::grh::WriterOrder& writerOrder, const std::string &name,
                                        const std::string &regSym, ::wolvrix::lib::core::ValueId enable,
                                        ::wolvrix::lib::core::ValueId index, ::wolvrix::lib::core::ValueId data,
                                        ::wolvrix::lib::core::ValueId mask, ::wolvrix::lib::core::ValueId clock)
    {
        const ::wolvrix::lib::core::OperationId op = graph.createOperation(
            ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort, graph.internSymbol(name));
        graph.addOperand(op, enable);
        graph.addOperand(op, index);
        graph.addOperand(op, data);
        graph.addOperand(op, mask);
        graph.addOperand(op, clock);
        graph.setAttr(op, "regSymbol", regSym);
        writerOrder.assign(graph, op, regSym);
        graph.setAttr(op, "eventEdge", std::vector<std::string>{"posedge"});
        return op;
    }

    int countKind(::wolvrix::lib::core::Graph &graph, ::wolvrix::lib::core::OperationKind kind)
    {
        int count = 0;
        for (const ::wolvrix::lib::core::OperationId id : graph.operations())
        {
            if (id.valid() && graph.opKind(id) == kind)
            {
                ++count;
            }
        }
        return count;
    }

    ::wolvrix::lib::core::OperationId findWritePortWithDynamicIndex(::wolvrix::lib::core::Graph &graph, const std::string &regSym)
    {
        for (const ::wolvrix::lib::core::OperationId id : graph.operations())
        {
            if (!id.valid() || graph.opKind(id) != ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort)
            {
                continue;
            }
            const ::wolvrix::lib::core::Operation op = graph.getOperation(id);
            const auto attr = op.attr("regSymbol");
            if (!attr || std::get_if<std::string>(&*attr) == nullptr ||
                *std::get_if<std::string>(&*attr) != regSym)
            {
                continue;
            }
            const auto indexConst = op.operands()[1];
            const ::wolvrix::lib::core::OperationId indexDef = graph.valueDef(indexConst);
            if (!indexDef.valid() || graph.opKind(indexDef) != ::wolvrix::lib::dialect::grh::op::constant)
            {
                return id;
            }
        }
        return ::wolvrix::lib::core::OperationId::invalid();
    }

    // Pattern R: constant-index read mux tree folds to one dynamic array read.
    int testReadTreeFold(bool frozen = false)
    {
        ::wolvrix::lib::core::Design design;
        ::wolvrix::lib::core::Graph &graph = design.createGraph("g");
        makeRegisterArray(graph, "arr", 8, 4);
        ::wolvrix::lib::core::ValueId ptr = makeInput(graph, "p", 2);
        ::wolvrix::lib::core::ValueId out = graph.createValue(graph.internSymbol("out"), 8, false);
        graph.bindOutputPort("out", out);

        // mux(p==0, arr[0], mux(p==1, arr[1], mux(p==2, arr[2], arr[3])))
        ::wolvrix::lib::core::ValueId leaf[4];
        for (int64_t e = 0; e < 4; ++e)
        {
            leaf[e] = makeReadElem(graph, "arr", "r" + std::to_string(e),
                                   makeConst(graph, "c" + std::to_string(e), 2,
                                             "2'h" + std::to_string(e)),
                                   8);
        }
        ::wolvrix::lib::core::ValueId chain = leaf[3];
        for (int64_t e = 2; e >= 0; --e)
        {
            ::wolvrix::lib::core::ValueId cond = makeOp2(graph, ::wolvrix::lib::dialect::grh::op::eq,
                                        "eq" + std::to_string(e), 1, ptr,
                                        makeConst(graph, "k" + std::to_string(e), 2,
                                                  "2'h" + std::to_string(e)));
            chain = makeMux(graph, "t" + std::to_string(e), 8, cond, leaf[e], chain);
        }
        const ::wolvrix::lib::core::OperationId drive =
            graph.createOperation(::wolvrix::lib::dialect::grh::op::assign, graph.internSymbol("drive_out"));
        graph.addOperand(drive, chain);
        graph.addResult(drive, out);
        if (frozen) graph.freeze();

        PassManager manager;
        manager.addPass(std::make_unique<MuxTreeFoldPass>());
        PassDiagnostics diags;
        PassManagerResult res = manager.run(design, diags);
        if (!res.success || diags.hasError())
        {
            return fail("read-tree: pass run failed");
        }
        if (countKind(graph, ::wolvrix::lib::dialect::grh::op::mux) != 0)
        {
            return fail("read-tree: mux ops remain");
        }
        if (countKind(graph, ::wolvrix::lib::dialect::grh::op::eq) != 0)
        {
            return fail("read-tree: eq ops remain");
        }
        // exactly one read port with a dynamic (non-constant) index
        int dynReads = 0;
        for (const ::wolvrix::lib::core::OperationId id : graph.operations())
        {
            if (!id.valid() ||
                graph.opKind(id) != ::wolvrix::lib::dialect::grh::op::registerReadArrayPort)
            {
                continue;
            }
            const ::wolvrix::lib::core::Operation op = graph.getOperation(id);
            const ::wolvrix::lib::core::OperationId idxDef = graph.valueDef(op.operands()[0]);
            if (!idxDef.valid() || graph.opKind(idxDef) != ::wolvrix::lib::dialect::grh::op::constant)
            {
                ++dynReads;
            }
        }
        if (dynReads != 1)
        {
            return fail("read-tree: expected 1 dynamic read, got " + std::to_string(dynReads));
        }
        return 0;
    }

    // Pattern W: per-entry decoder writes fold to dynamic write ports + fill.
    int testWriteDecoderFold()
    {
        ::wolvrix::lib::core::Design design;
        ::wolvrix::lib::core::Graph &graph = design.createGraph("g");
        ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
        makeRegisterArray(graph, "rarr", 8, 4);
        ::wolvrix::lib::core::ValueId clock = makeInput(graph, "clock", 1);
        ::wolvrix::lib::core::ValueId reset = makeInput(graph, "reset", 1);
        ::wolvrix::lib::core::ValueId notReset = makeOp1(graph, ::wolvrix::lib::dialect::grh::op::logicNot, "not_reset", 1, reset);
        ::wolvrix::lib::core::ValueId p0 = makeInput(graph, "p0", 2);
        ::wolvrix::lib::core::ValueId p1 = makeInput(graph, "p1", 2);
        ::wolvrix::lib::core::ValueId en0 = makeInput(graph, "en0", 1);
        ::wolvrix::lib::core::ValueId en1 = makeInput(graph, "en1", 1);
        ::wolvrix::lib::core::ValueId d0 = makeInput(graph, "d0", 8);
        ::wolvrix::lib::core::ValueId d1 = makeInput(graph, "d1", 8);

        for (int64_t e = 0; e < 4; ++e)
        {
            const std::string es = std::to_string(e);
            ::wolvrix::lib::core::ValueId idxC = makeConst(graph, "we" + es, 2, "2'h" + std::to_string(e));
            makeArrayWrite(graph, writerOrder, "rst_w" + es, "rarr", reset, idxC,
                           makeConst(graph, "zero" + es, 8, "8'h0"), clock);
            // chain: mux(en1 & (p1==e), d1, mux(en0 & (p0==e), d0, rarr[e]))
            ::wolvrix::lib::core::ValueId eq1 = makeOp2(graph, ::wolvrix::lib::dialect::grh::op::eq, "eq1_" + es, 1, p1,
                                       makeConst(graph, "e1c" + es, 2, "2'h" + es));
            ::wolvrix::lib::core::ValueId hit1 = makeOp2(graph, ::wolvrix::lib::dialect::grh::op::bitAnd, "hit1_" + es, 1, en1, eq1);
            ::wolvrix::lib::core::ValueId eq0 = makeOp2(graph, ::wolvrix::lib::dialect::grh::op::eq, "eq0_" + es, 1, p0,
                                       makeConst(graph, "e0c" + es, 2, "2'h" + es));
            ::wolvrix::lib::core::ValueId hit0 = makeOp2(graph, ::wolvrix::lib::dialect::grh::op::bitAnd, "hit0_" + es, 1, en0, eq0);
            ::wolvrix::lib::core::ValueId hold = makeReadElem(graph, "rarr", "hold" + es, idxC, 8);
            ::wolvrix::lib::core::ValueId inner = makeMux(graph, "inner" + es, 8, hit0, d0, hold);
            ::wolvrix::lib::core::ValueId chain = makeMux(graph, "chain" + es, 8, hit1, d1, inner);
            makeArrayWrite(graph, writerOrder, "else_w" + es, "rarr", notReset, idxC, chain, clock);
        }

        PassManager manager;
        manager.addPass(std::make_unique<MuxTreeFoldPass>());
        PassDiagnostics diags;
        PassManagerResult res = manager.run(design, diags);
        if (!res.success || diags.hasError())
        {
            return fail("write-decoder: pass run failed");
        }
        // 8 original writes gone; expect 2 dynamic write ports + 1 reset fill
        int writePorts = 0;
        int fills = 0;
        std::vector<std::string> order;
        for (const ::wolvrix::lib::core::OperationId id : graph.operations())
        {
            if (!id.valid())
            {
                continue;
            }
            const ::wolvrix::lib::core::OperationKind kind = graph.opKind(id);
            if (kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort)
            {
                ++writePorts;
                order.push_back("write");
            }
            else if (kind == ::wolvrix::lib::dialect::grh::op::registerFillPort)
            {
                ++fills;
                order.push_back("fill");
            }
        }
        if (writePorts != 2 || fills != 1)
        {
            return fail("write-decoder: expected 2 write ports + 1 fill, got " +
                        std::to_string(writePorts) + "/" + std::to_string(fills));
        }
        // Explicit priorities: port0 (innermost), port1, reset fill last.
        if (order.size() != 3 || order[0] != "write" || order[1] != "write" ||
            order[2] != "fill")
        {
            return fail("write-decoder: bad priority order");
        }
        // hold reads / mux chains swept
        if (countKind(graph, ::wolvrix::lib::dialect::grh::op::mux) != 0 ||
            countKind(graph, ::wolvrix::lib::dialect::grh::op::eq) != 0)
        {
            return fail("write-decoder: chain cone not swept");
        }
        return 0;
    }

    // Pattern P: padded-concat dynamic read folds to clamped array read.
    int testPadReadFold()
    {
        ::wolvrix::lib::core::Design design;
        ::wolvrix::lib::core::Graph &graph = design.createGraph("g");
        makeRegisterArray(graph, "parr", 8, 4);
        ::wolvrix::lib::core::ValueId idx = makeInput(graph, "pi", 3); // 0..7 over 6-element pad concat
        ::wolvrix::lib::core::ValueId out = graph.createValue(graph.internSymbol("out"), 8, false);
        graph.bindOutputPort("out", out);

        // padded = concat(read(0), read(0), read(3), read(2), read(1), read(0))
        // => element map [0,1,2,3,0,0] (identity on [0,4), pad elem 0 above)
        auto rd = [&](int64_t e, const std::string &name) {
            return makeReadElem(graph, "parr", name,
                                makeConst(graph, "pc_" + name, 2, "2'h" + std::to_string(e)), 8);
        };
        const ::wolvrix::lib::core::ValueId concatVal = graph.createValue(graph.internSymbol("padcat"), 48, false);
        const ::wolvrix::lib::core::OperationId concat =
            graph.createOperation(::wolvrix::lib::dialect::grh::op::concat, graph.internSymbol("padcat_op"));
        graph.addOperand(concat, rd(0, "pe5")); // element 5 (pad)
        graph.addOperand(concat, rd(0, "pe4")); // element 4 (pad)
        graph.addOperand(concat, rd(3, "pe3"));
        graph.addOperand(concat, rd(2, "pe2"));
        graph.addOperand(concat, rd(1, "pe1"));
        graph.addOperand(concat, rd(0, "pe0"));
        graph.addResult(concat, concatVal);
        const ::wolvrix::lib::core::ValueId sliceVal = graph.createValue(graph.internSymbol("pread"), 8, false);
        const ::wolvrix::lib::core::OperationId slice =
            graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceArray, graph.internSymbol("pread_op"));
        graph.addOperand(slice, concatVal);
        graph.addOperand(slice, idx);
        graph.addResult(slice, sliceVal);
        const ::wolvrix::lib::core::OperationId drive =
            graph.createOperation(::wolvrix::lib::dialect::grh::op::assign, graph.internSymbol("drive_out"));
        graph.addOperand(drive, sliceVal);
        graph.addResult(drive, out);
        (void)out;

        PassManager manager;
        manager.addPass(std::make_unique<MuxTreeFoldPass>());
        PassDiagnostics diags;
        PassManagerResult res = manager.run(design, diags);
        if (!res.success || diags.hasError())
        {
            return fail("pad-read: pass run failed");
        }
        if (countKind(graph, ::wolvrix::lib::dialect::grh::op::concat) != 0)
        {
            return fail("pad-read: concat cone not swept");
        }
        if (countKind(graph, ::wolvrix::lib::dialect::grh::op::lt) != 1 ||
            countKind(graph, ::wolvrix::lib::dialect::grh::op::mux) != 1)
        {
            return fail("pad-read: expected clamp lt+mux");
        }
        int dynReads = 0;
        for (const ::wolvrix::lib::core::OperationId opId : graph.operations())
        {
            if (!opId.valid() ||
                graph.opKind(opId) != ::wolvrix::lib::dialect::grh::op::registerReadArrayPort)
            {
                continue;
            }
            const ::wolvrix::lib::core::Operation op = graph.getOperation(opId);
            const ::wolvrix::lib::core::OperationId idxDef = graph.valueDef(op.operands()[0]);
            if (idxDef.valid() && graph.opKind(idxDef) == ::wolvrix::lib::dialect::grh::op::mux)
            {
                ++dynReads;
            }
        }
        if (dynReads != 1)
        {
            return fail("pad-read: expected clamped dynamic read");
        }
        return 0;
    }

    // Small independent two-state evaluator: every write samples the same
    // pre-event state and writerOrder resolves write collisions.
    using Inputs = std::map<uint32_t, uint64_t>;
    std::vector<uint64_t> evaluateWrites(::wolvrix::lib::core::Graph &graph, const Inputs &inputs,
                                        const std::vector<uint64_t> &old)
    {
        std::map<uint32_t, uint64_t> cache;
        std::function<uint64_t(::wolvrix::lib::core::ValueId)> eval = [&](::wolvrix::lib::core::ValueId value) -> uint64_t {
            if (auto it = inputs.find(value.index); it != inputs.end()) return it->second;
            if (auto it = cache.find(value.index); it != cache.end()) return it->second;
            const auto def = graph.valueDef(value);
            if (!def.valid()) throw std::runtime_error("unbound evaluator input");
            const auto op = graph.getOperation(def);
            const auto args = op.operands();
            uint64_t result = 0;
            switch (op.kind())
            {
            case ::wolvrix::lib::dialect::grh::op::constant:
            {
                const auto text = std::get<std::string>(*op.attr("constValue"));
                const auto tick = text.find('\'');
                const int base = tick == std::string::npos ? 10 : text[tick + 1] == 'h' ? 16 :
                                 text[tick + 1] == 'b' ? 2 : 10;
                result = std::stoull(text.substr(tick == std::string::npos ? 0 : tick + 2), nullptr, base);
                break;
            }
            case ::wolvrix::lib::dialect::grh::op::assign: result = eval(args[0]); break;
            case ::wolvrix::lib::dialect::grh::op::mux: result = eval(args[0]) ? eval(args[1]) : eval(args[2]); break;
            case ::wolvrix::lib::dialect::grh::op::bitAnd:
            case ::wolvrix::lib::dialect::grh::op::logicAnd: result = eval(args[0]) & eval(args[1]); break;
            case ::wolvrix::lib::dialect::grh::op::bitOr:
            case ::wolvrix::lib::dialect::grh::op::logicOr: result = eval(args[0]) | eval(args[1]); break;
            case ::wolvrix::lib::dialect::grh::op::bitNot: result = ~eval(args[0]); break;
            case ::wolvrix::lib::dialect::grh::op::logicNot: result = !eval(args[0]); break;
            case ::wolvrix::lib::dialect::grh::op::reduceOr: result = eval(args[0]) != 0; break;
            case ::wolvrix::lib::dialect::grh::op::concat:
                for (auto arg : args) result = (result << graph.valueWidth(arg)) | eval(arg);
                break;
            case ::wolvrix::lib::dialect::grh::op::eq: result = eval(args[0]) == eval(args[1]); break;
            case ::wolvrix::lib::dialect::grh::op::ne: result = eval(args[0]) != eval(args[1]); break;
            case ::wolvrix::lib::dialect::grh::op::registerReadArrayPort:
            {
                const auto row = eval(args[0]);
                result = row < old.size() ? old[row] : 0;
                break;
            }
            default: throw std::runtime_error("unsupported evaluator operation");
            }
            const auto width = graph.valueWidth(value);
            if (width < 64) result &= (UINT64_C(1) << width) - 1;
            cache[value.index] = result;
            return result;
        };
        auto next = old;
        std::vector<::wolvrix::lib::core::OperationId> writers;
        for (const auto id : graph.operations())
            if (::wolvrix::lib::dialect::grh::isRegisterWritePortKind(graph.opKind(id))) writers.push_back(id);
        std::sort(writers.begin(), writers.end(), [&](const auto lhs, const auto rhs) {
            return std::get<int64_t>(*graph.getOperation(lhs).attr("writerOrder")) <
                std::get<int64_t>(*graph.getOperation(rhs).attr("writerOrder"));
        });
        for (auto id : writers)
        {
            const auto op = graph.getOperation(id);
            const auto args = op.operands();
            if (!eval(args[0])) continue;
            if (op.kind() == ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort)
            {
                auto row = eval(args[1]);
                if (row < next.size()) next[row] = eval(args[2]);
            }
            else if (op.kind() == ::wolvrix::lib::dialect::grh::op::registerWritePort)
            {
                const auto packed = eval(args[1]);
                for (std::size_t row = 0; row < next.size(); ++row)
                    next[row] = (packed >> (row * 8)) & 255;
            }
            else if (op.kind() == ::wolvrix::lib::dialect::grh::op::registerFillPort)
                std::fill(next.begin(), next.end(), eval(args[1]));
            else throw std::runtime_error("unsupported evaluator write");
        }
        return next;
    }

    int testGuardedWriteNormalization(bool withOr, bool frozen = false)
    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("guarded");
        ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
        makeRegisterArray(graph, "arr", 8, 4);
        const auto clock = makeInput(graph, "clk", 1);
        const auto reset = makeInput(graph, "rst", 1);
        const auto notReset = makeOp1(graph, ::wolvrix::lib::dialect::grh::op::bitNot, "nr", 1, reset);
        const auto one = makeConst(graph, "one", 1, "1'b1");
        ::wolvrix::lib::core::ValueId ptr[4], valid[4], data[3];
        for (int p = 0; p < 4; ++p)
        {
            ptr[p] = makeInput(graph, "p" + std::to_string(p), 3);
            valid[p] = makeInput(graph, "v" + std::to_string(p), 1);
            if (p < 3) data[p] = makeInput(graph, "d" + std::to_string(p), 8);
        }
        // Whole reset is deliberately mixed with the decoder group.
        const auto resetOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort,
                                                    graph.internSymbol("reset_write"));
        graph.addOperand(resetOp, reset);
        graph.addOperand(resetOp, makeConst(graph, "zeros", 32, "32'h0"));
        graph.addOperand(resetOp, clock);
        graph.setAttr(resetOp, "regSymbol", std::string("arr"));
        writerOrder.assign(graph, resetOp, "arr");
        graph.setAttr(resetOp, "eventEdge", std::vector<std::string>{"posedge"});
        for (int row = 0; row < 4; ++row)
        {
            const auto suffix = std::to_string(row);
            const auto idx = makeConst(graph, "idx" + suffix, 3, "3'd" + suffix);
            ::wolvrix::lib::core::ValueId hit[4];
            for (int p = 0; p < 4; ++p)
            {
                const auto tag = std::to_string(p) + "_" + suffix;
                const auto eq = row == 0
                    ? makeOp1(graph, ::wolvrix::lib::dialect::grh::op::bitNot, "eq" + tag, 1,
                        makeOp1(graph, ::wolvrix::lib::dialect::grh::op::reduceOr, "nonzero" + tag, 1, ptr[p]))
                    : makeOp2(graph, ::wolvrix::lib::dialect::grh::op::eq, "eq" + tag, 1, ptr[p], idx);
                hit[p] = makeOp2(graph, ::wolvrix::lib::dialect::grh::op::bitAnd, "hit" + tag, 1, valid[p], eq);
            }
            const auto top = withOr ? makeOp2(graph, ::wolvrix::lib::dialect::grh::op::bitOr, "or" + suffix, 1, hit[2], hit[3]) : hit[2];
            const auto topEnable = makeOp2(graph, ::wolvrix::lib::dialect::grh::op::bitAnd, "top_en" + suffix, 1, notReset, top);
            const auto topData = withOr ? makeConst(graph, "zero_data" + suffix, 8, "8'h0") : data[2];
            if (row != 0)
                makeArrayWrite(graph, writerOrder, "top_w" + suffix, "arr", topEnable, idx, topData, clock);
            const auto noTop = makeOp1(graph, ::wolvrix::lib::dialect::grh::op::bitNot, "no_top" + suffix, 1, top);
            const auto elseEnable = makeOp2(graph, ::wolvrix::lib::dialect::grh::op::bitAnd, "else_en" + suffix, 1, notReset, noTop);
            const auto middleEnable = makeOp2(graph, ::wolvrix::lib::dialect::grh::op::bitAnd, "mid_en" + suffix, 1, elseEnable, hit[1]);
            const auto noMiddle = makeOp1(graph, ::wolvrix::lib::dialect::grh::op::bitNot, "no_mid" + suffix, 1, hit[1]);
            const auto tailEnable = makeOp2(graph, ::wolvrix::lib::dialect::grh::op::bitAnd, "tail_en" + suffix, 1, elseEnable, noMiddle);
            const auto hold = makeReadElem(graph, "arr", "hold" + suffix, idx, 8);
            if (withOr && row == 0) graph.bindOutputPort("old_out", hold);
            const auto tail = makeMux(graph, "tail" + suffix, 8, hit[0], data[0], hold);
            if (row < 2)
            {
                auto middle = makeMux(graph, "middle" + suffix, 8, hit[1], data[1], tail);
                if (row == 0) middle = makeMux(graph, "top_mux" + suffix, 8, top, topData, middle);
                makeArrayWrite(graph, writerOrder, "tail_w" + suffix, "arr", row == 0 ? notReset : elseEnable, idx, middle, clock);
            }
            else
            {
                makeArrayWrite(graph, writerOrder, "mid_w" + suffix, "arr", middleEnable, idx, data[1], clock);
                makeArrayWrite(graph, writerOrder, "tail_w" + suffix, "arr", tailEnable, idx, tail, clock);
            }
        }
        const auto output = makeReadElem(graph, "arr", "read_output", ptr[0], 8);
        graph.bindOutputPort("out", output);
        struct Case { Inputs inputs; std::vector<uint64_t> old, expected; };
        std::vector<Case> cases;
        uint64_t random = 7;
        for (int trial = 0; trial < 4096; ++trial)
        {
            auto nextRandom = [&] { random = random * UINT64_C(6364136223846793005) + 1; return random >> 32; };
            Case c;
            c.inputs[clock.index] = 1;
            c.inputs[reset.index] = trial % 17 == 0;
            c.inputs[one.index] = 1;
            for (int p = 0; p < 4; ++p)
            {
                c.inputs[ptr[p].index] = nextRandom() & 7;
                c.inputs[valid[p].index] = nextRandom() & 1;
                if (p < 3) c.inputs[data[p].index] = nextRandom() & 255;
            }
            for (int row = 0; row < 4; ++row) c.old.push_back(nextRandom() & 255);
            c.expected = evaluateWrites(graph, c.inputs, c.old);
            cases.push_back(std::move(c));
        }
        const auto originalWrites = countKind(graph, ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort);
        if (frozen) graph.freeze();
        PassManager normalizer;
        normalizer.addPass(std::make_unique<RegisterWriteNormalizePass>(true));
        PassDiagnostics diags;
        if (!normalizer.run(design, diags).success || diags.hasError()) return fail("guarded writes: normalization failed");
        if (countKind(graph, ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort) > originalWrites)
            return fail("guarded writes: normalizer expanded write ports");
        for (const auto &c : cases)
            if (evaluateWrites(graph, c.inputs, c.old) != c.expected)
                return fail("guarded writes: normalization changed state transition");
        if (frozen) graph.freeze();
        PassManager manager;
        manager.addPass(std::make_unique<MuxTreeFoldPass>(true));
        manager.addPass(std::make_unique<GrhVerifyPass>());
        if (!manager.run(design, diags).success || diags.hasError())
        {
            for (const auto &diag : diags.messages())
                std::cerr << diag.passName << ": " << diag.message << " [" << diag.context << "]\n";
            return fail("guarded writes: pipeline failed");
        }
        const auto expectedPorts = withOr ? 4 : 3;
        if (countKind(graph, ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort) != expectedPorts)
            return fail("guarded writes: expected " + std::to_string(expectedPorts) + " dynamic ports, got " +
                        std::to_string(countKind(graph, ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort)));
        if (countKind(graph, ::wolvrix::lib::dialect::grh::op::registerReadArrayPort) != (withOr ? 2 : 1))
            return fail("guarded writes: hold reads remain or functional read lost");
        if (countKind(graph, ::wolvrix::lib::dialect::grh::op::registerWritePort) != 1)
            return fail("guarded writes: whole reset lost");
        for (const auto &c : cases)
            if (evaluateWrites(graph, c.inputs, c.old) != c.expected)
                return fail("guarded writes: before/after transition mismatch");
        return 0;
    }

    int testIdentityOverridesEarlierWrite()
    {
        for (const bool reversed : {false, true})
        {
            ::wolvrix::lib::core::Design design;
            auto &graph = design.createGraph("identity_priority");
            ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
            makeRegisterArray(graph, "arr", 8, 4);
            const auto clock = makeInput(graph, "clk", 1);
            const auto condition = makeInput(graph, "condition", 1);
            const auto data = makeInput(graph, "data", 8);
            const auto index = makeConst(graph, "idx", 2, "2'd0");
            const auto one = makeConst(graph, "one", 1, "1'b1");
            makeArrayWrite(graph, writerOrder, "first", "arr", one, index, data, clock);
            const auto hold = makeReadElem(graph, "arr", "old", index, 8);
            const auto selected = makeMux(graph, "last_data", 8, condition,
                                          makeConst(graph, "last_value", 8, "8'd99"), hold);
            makeArrayWrite(graph, writerOrder, "last", "arr", one, index, selected, clock);
            if (reversed)
            {
                graph.setAttr(graph.findOperation("first"), "writerOrder", int64_t{1});
                graph.setAttr(graph.findOperation("last"), "writerOrder", int64_t{0});
            }
            PassManager manager;
            manager.addPass(std::make_unique<RegisterWriteNormalizePass>(true));
            PassDiagnostics diags;
            const auto res = manager.run(design, diags);
            if (!res.success || res.changed != reversed)
                return fail("priority: writerOrder did not control identity removal");
            Inputs inputs{{clock.index, 1}, {condition.index, 0}, {data.index, 42}};
            const auto expected = reversed ? 42 : 7;
            if (evaluateWrites(graph, inputs, {7, 8, 9, 10})[0] != uint64_t(expected))
                return fail("priority: writerOrder changed the winning data");
        }
        return 0;
    }

    int testTwoStateOptIn()
    {
        std::string error;
        if (makePass("register-write-normalize", {}, error))
            return fail("normalization must require explicit two-state semantics");
        const std::string_view arg = "-semantics=2state";
        if (!makePass("register-write-normalize", std::span(&arg, 1), error))
            return fail("normalization two-state factory option failed");
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("default_semantics");
        ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
        makeRegisterArray(graph, "arr", 8, 4);
        const auto index = makeConst(graph, "i", 2, "2'd0");
        const auto enable = makeConst(graph, "en", 1, "1'b1");
        const auto hold = makeReadElem(graph, "arr", "old", index, 8);
        makeArrayWrite(graph, writerOrder, "identity", "arr", enable, index, hold, makeInput(graph, "clk", 1));
        PassManager manager;
        manager.addPass(std::make_unique<RegisterWriteNormalizePass>());
        PassDiagnostics diags;
        const auto result = manager.run(design, diags);
        if (!result.success || result.changed || countKind(graph, ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort) != 1)
            return fail("normalization default must preserve four-state behavior");
        return 0;
    }

    int testFoldScalarWriters(LogicDomain domain)
    {
        namespace grh = wolvrix::lib::dialect::grh;
        Design design;
        auto &graph = design.createGraph("priority");
        const auto state = makeRegister(graph, "q", 8);
        const auto clk = makeInput(graph, "clk", 1);
        const auto rst = makeInput(graph, "rst", 1);
        const auto a = makeInput(graph, "a", 1);
        const auto b = makeInput(graph, "b", 1);
        grh::WriterOrder order;
        const auto reset = makeWholeWrite(graph, order, "reset", "q", rst,
                                          makeConst(graph, "zero", 8, "8'd0"), clk);
        const auto low = makeWholeWrite(graph, order, "low", "q", a,
                                        makeConst(graph, "left", 8, "8'd42"), clk);
        const auto high = makeWholeWrite(graph, order, "high", "q", b,
                                         makeConst(graph, "right", 8, "8'd87"), clk);
        graph.setAttr(reset, "writerOrder", int64_t{3});
        graph.setAttr(reset, "firrtl.resetWriter", std::string("async"));
        for (auto id : {low, high, reset}) {
            auto dataType = graph.valueLogicalType(graph.opOperands(id)[1]);
            dataType.domain = domain;
            graph.setValueLogicalType(graph.opOperands(id)[1], dataType);
            graph.addOperand(id, rst);
            graph.setAttr(id, "eventEdge", std::vector<std::string>{"posedge", "posedge"});
            graph.setAttr(id, "firrtl.clockOperand", int64_t{2});
            graph.setAttr(id, "firrtl.asyncResetOperand", int64_t{3});
        }
        graph.setAttr(state, "domain", std::string(toString(domain)));
        auto &tree = graph.getOrCreateSemanticTree("priority", "test", "top");
        const auto current = graph.addSemanticNode({0, tree.root(), "current", {reset, state}, {}});
        const auto next = graph.addSemanticNode({0, tree.root(), "next", {low, high}, {}});
        const auto clock = graph.addSemanticNode({0, tree.root(), "clock", {}, {clk}});
        for (auto id : {low, high}) {
            graph.addSemanticBoundaryUse({next, current, {}, id, UINT32_MAX, "state_update"});
            graph.addSemanticBoundaryUse({clock, next, clk, id, 2, "clock"});
        }
        graph.freeze();
        std::vector<Inputs> samples;
        std::vector<uint64_t> expected;
        for (unsigned bits = 0; bits < 8; ++bits) {
            samples.push_back({{a.index, bits & 1}, {b.index, bits >> 1 & 1}, {rst.index, bits >> 2}});
            expected.push_back(evaluateWrites(graph, samples.back(), {127}).front());
        }
        PassManager manager;
        manager.addPass(std::make_unique<RegisterWriteNormalizePass>(true, RegisterWriteNormalizePass::Mode::FoldScalarWrites));
        PassDiagnostics diags;
        if (!manager.run(design, diags).success || countKind(graph, grh::op::registerWritePort) != 1)
            return fail("scalar fold: expected one writer");
        const auto args = graph.opOperands(reset);
        const auto edges = graph.getOperation(reset).attr("eventEdge");
        if (args.size() != 4 || args[2] != clk || args[3] != rst || !edges ||
            std::get<std::vector<std::string>>(*edges) != std::vector<std::string>{"posedge", "posedge"} ||
            graph.opAttrRange(reset).find("firrtl.resetWriter"))
            return fail("scalar fold: asynchronous events or reset priority lost");
        for (std::size_t i = 0; i < samples.size(); ++i)
            if (evaluateWrites(graph, samples[i], {127}).front() != expected[i])
                return fail("scalar fold: priority or hold changed");
        const auto owners = graph.opSemanticIds(reset);
        if (owners.size() != 2 || std::find(owners.begin(), owners.end(), current) == owners.end() ||
            std::find(owners.begin(), owners.end(), next) == owners.end() ||
            graph.semanticBoundaryUsesForOperation(reset).size() != 2 ||
            !graph.validateSemanticTree().empty() || !graph.validateSemanticBindings().empty())
            return fail("scalar fold: invalid source ownership or boundary");
        if (manager.run(design, diags).changed)
            return fail("scalar fold: second run changed the single writer");
        return 0;
    }

    int testScalarEnableAndHold(bool premerged)
    {
        namespace grh = wolvrix::lib::dialect::grh;
        Design design;
        auto &graph = design.createGraph("reset_priority");
        makeRegister(graph, "q", 8);
        const auto clk = makeInput(graph, "clk", 1);
        const auto rst = makeInput(graph, "rst", 1);
        const auto enable = makeOp1(graph, grh::op::assign, "alias", 1,
            makeOp1(graph, grh::op::bitNot, "negated", 1, rst));
        const auto data = makeInput(graph, "data", 8);
        const auto old = makeReadWhole(graph, "q", "old", 8);
        const auto zero = makeConst(graph, "zero", 8, "8'd0");
        grh::WriterOrder order;
        OperationId last;
        if (premerged) {
            const auto always = makeOp2(graph, grh::op::bitOr, "guard", 1, rst, enable);
            last = makeWholeWrite(graph, order, "write", "q", always,
                                  makeMux(graph, "reset_data", 8, rst, zero, data), clk);
        } else {
            const auto normal = makeWholeWrite(graph, order, "normal", "q", enable,
                                               makeMux(graph, "payload", 8, rst, old, data), clk);
            graph.setAttr(normal, "firrtl.clockOperand", int64_t{2});
            last = makeWholeWrite(graph, order, "reset", "q", rst, zero, clk);
        }
        graph.setAttr(last, "firrtl.clockOperand", int64_t{2});
        graph.freeze();
        PassManager manager;
        manager.addPass(std::make_unique<RegisterWriteNormalizePass>(true, RegisterWriteNormalizePass::Mode::FoldScalarWrites));
        PassDiagnostics diags;
        if (!manager.run(design, diags).success || countKind(graph, grh::op::registerWritePort) != 1)
            return fail("reset coverage: writer fold failed");
        const auto args = graph.opOperands(last);
        const auto enableOp = graph.valueDef(args[0]);
        const auto dataOp = graph.valueDef(args[1]);
        if (args[2] != clk || graph.opKind(enableOp) != grh::op::constant ||
            graph.getOperation(enableOp).attr("constValue") != AttributeValue(std::string("1'b1")) ||
            graph.opKind(dataOp) != grh::op::mux || graph.opOperands(dataOp)[0] != rst ||
            graph.opOperands(dataOp)[1] != zero || graph.opOperands(dataOp)[2] != data)
            return fail("reset coverage: expected unconditional reset-selected write");
        if (manager.run(design, diags).changed)
            return fail("reset coverage: normalized writer changed on replay");
        return 0;
    }

    int testScalarWinningHold()
    {
        namespace grh = wolvrix::lib::dialect::grh;
        Design design;
        auto &graph = design.createGraph("winning_hold");
        makeRegister(graph, "q", 8);
        const auto clk = makeInput(graph, "clk", 1);
        const auto a = makeInput(graph, "a", 1);
        const auto b = makeInput(graph, "b", 1);
        const auto data = makeInput(graph, "data", 8);
        const auto old = makeReadWhole(graph, "q", "old", 8);
        grh::WriterOrder order;
        const auto low = makeWholeWrite(graph, order, "low", "q", a, data, clk);
        const auto high = makeWholeWrite(graph, order, "hold", "q", b, old, clk);
        for (auto id : {low, high}) graph.setAttr(id, "firrtl.clockOperand", int64_t{2});
        PassManager manager;
        manager.addPass(std::make_unique<RegisterWriteNormalizePass>(true, RegisterWriteNormalizePass::Mode::FoldScalarWrites));
        PassDiagnostics diags;
        if (!manager.run(design, diags).success || graph.opOperands(high)[1] != data ||
            countKind(graph, grh::op::registerWritePort) != 1)
            return fail("winning hold: expected guarded overwrite with no old data");
        for (unsigned bits = 0; bits < 4; ++bits) {
            Inputs inputs{{a.index, bits & 1}, {b.index, bits >> 1}, {data.index, 42}};
            if (evaluateWrites(graph, inputs, {17}).front() != (bits == 1 ? 42u : 17u))
                return fail("winning hold: old-state write did not suppress lower-priority write");
        }
        return 0;
    }

    int testFoldScalarBarriers()
    {
        namespace grh = wolvrix::lib::dialect::grh;
        Design design;
        auto &graph = design.createGraph("barriers");
        grh::WriterOrder order;
        const auto clock = makeInput(graph, "clk", 1);
        const auto secondClock = makeInput(graph, "clk2", 1);
        const auto en = makeInput(graph, "en", 1);
        const auto data = makeInput(graph, "data", 8);
        const auto effect = makeOp1(graph, grh::op::systemFunction, "effect", 8, data);
        const auto fromEffect = makeOp1(graph, grh::op::bitNot, "from_effect", 8, effect);
        for (const std::string sym : {"masked", "clock", "edge", "returned", "bound", "sv_helper"}) {
            makeRegister(graph, sym, 8);
            const auto first = makeWholeWrite(graph, order, sym + "_first", sym, en, data, clock);
            const auto last = makeWholeWrite(graph, order, sym + "_last", sym, en,
                sym == "returned" ? fromEffect : data, sym == "clock" ? secondClock : clock,
                sym == "masked", data);
            if (sym != "sv_helper") {
                graph.setAttr(first, "firrtl.clockOperand", int64_t{2});
                graph.setAttr(last, "firrtl.clockOperand", int64_t{2});
            }
            if (sym == "edge") graph.setAttr(last, "eventEdge", std::vector<std::string>{"negedge"});
            if (sym == "bound") {
                auto &tree = graph.getOrCreateSemanticTree("barriers", "test", "top");
                SemanticBinding binding;
                binding.semantic = graph.addSemanticNode({0, tree.root(), "next", {first}, {}});
                binding.role = SemanticBindingRole::RegisterNext;
                binding.operation = first;
                binding.value = data;
                binding.sourceWidth = 8;
                graph.addSemanticBinding(binding);
            }
        }
        PassManager manager;
        manager.addPass(std::make_unique<RegisterWriteNormalizePass>(true, RegisterWriteNormalizePass::Mode::FoldScalarWrites));
        PassDiagnostics diags;
        const auto result = manager.run(design, diags);
        if (!result.success || result.changed)
            return fail("scalar fold: masked, mixed-event, returned-effect or observed writes were merged");
        return 0;
    }

    bool isAndOf(const ::wolvrix::lib::core::Graph &graph, ::wolvrix::lib::core::ValueId value,
                 ::wolvrix::lib::core::ValueId lhs, ::wolvrix::lib::core::ValueId rhs)
    {
        const auto def = graph.valueDef(value);
        if (!def.valid() || graph.opKind(def) != ::wolvrix::lib::dialect::grh::op::bitAnd)
        {
            return false;
        }
        const auto operands = graph.opOperands(def);
        return operands.size() == 2 &&
               ((operands[0] == lhs && operands[1] == rhs) ||
                (operands[0] == rhs && operands[1] == lhs));
    }

    int testFrozenPruningProvenance()
    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("frozen_pruning");
        ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
        makeRegister(graph, "q", 8);
        const auto clock = makeInput(graph, "clk", 1);
        const auto enable = makeInput(graph, "enable", 1);
        const auto condition = makeInput(graph, "condition", 1);
        const auto hold = makeInput(graph, "hold", 1);
        const auto dataA = makeInput(graph, "data_a", 8);
        const auto dataB = makeInput(graph, "data_b", 8);
        const auto old = makeReadWhole(graph, "q", "old", 8);
        const auto inner = makeMux(graph, "inner", 8, hold, old, dataA);
        const auto outer = makeMux(graph, "outer", 8, condition, inner, dataB);
        ::wolvrix::lib::core::SrcLoc muxLoc;
        muxLoc.file = "f16.fir";
        muxLoc.line = 12;
        muxLoc.column = 3;
        muxLoc.origin = "firrtl";
        muxLoc.note = std::string(192, 'm');
        graph.setOpSrcLoc(graph.valueDef(outer), muxLoc);
        const auto originalWrite = makeWholeWrite(graph, writerOrder, "write", "q", enable, outer, clock);
        ::wolvrix::lib::core::SrcLoc writeLoc = muxLoc;
        writeLoc.line = 13;
        writeLoc.note = std::string(192, 'w');
        graph.setOpSrcLoc(originalWrite, writeLoc);
        const std::vector<std::string> origins{std::string(192, 'o'), "nested"};
        graph.setAttr(originalWrite, "originModules", origins);
        graph.freeze();

        PassManager manager;
        manager.addPass(std::make_unique<RegisterWriteNormalizePass>(true));
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success || !result.changed || diagnostics.hasError())
            return fail("frozen pruning: pipeline failed");
        ::wolvrix::lib::core::OperationId write;
        for (const auto id : graph.operations())
            if (graph.opKind(id) == ::wolvrix::lib::dialect::grh::op::registerWritePort) write = id;
        if (!write.valid()) return fail("frozen pruning: write disappeared");
        const auto writeOp = graph.getOperation(write);
        const auto originsAttr = writeOp.attr("originModules");
        if (!originsAttr || std::get_if<std::vector<std::string>>(&*originsAttr) == nullptr ||
            std::get<std::vector<std::string>>(*originsAttr) != origins || !writeOp.srcLoc() ||
            writeOp.srcLoc()->note != writeLoc.note || writeOp.srcLoc()->line != writeLoc.line)
            return fail("frozen pruning: write attributes or source location changed");
        const auto payload = graph.valueDef(writeOp.operands()[1]);
        if (!payload.valid() || graph.opKind(payload) != ::wolvrix::lib::dialect::grh::op::mux)
            return fail("frozen pruning: pruned branches did not rebuild the payload mux");
        const auto operands = graph.opOperands(payload);
        const auto location = graph.opSrcLoc(payload);
        if (operands.size() != 3 || operands[0] != condition || operands[1] != dataA ||
            operands[2] != dataB || !location || location->note != muxLoc.note ||
            location->file != muxLoc.file || location->line != muxLoc.line)
            return fail("frozen pruning: recursive graph growth lost payload or provenance");
        return 0;
    }

    int testGlobalWriteFamilies()
    {
        // Whole scalar register writes use grh.registerReadPort as their
        // identity value.  The old-value arm must become a write enable.
        {
            ::wolvrix::lib::core::Design design;
            auto &graph = design.createGraph("scalar_register");
            ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
            makeRegister(graph, "q", 8);
            const auto clock = makeInput(graph, "clk", 1);
            const auto enable = makeInput(graph, "enable", 1);
            const auto hold = makeInput(graph, "hold", 1);
            const auto data = makeInput(graph, "data", 8);
            const auto old = makeReadWhole(graph, "q", "old", 8);
            const auto next = makeMux(graph, "next", 8, hold, data, old);
            makeWholeWrite(graph, writerOrder, "write", "q", enable, next, clock);

            PassManager manager;
            manager.addPass(std::make_unique<RegisterWriteNormalizePass>(true));
            PassDiagnostics diags;
            if (!manager.run(design, diags).success || diags.hasError())
                return fail("global scalar register: normalization failed");
            ::wolvrix::lib::core::OperationId write;
            for (const auto id : graph.operations())
                if (id.valid() && graph.opKind(id) == ::wolvrix::lib::dialect::grh::op::registerWritePort)
                    write = id;
            if (!write.valid()) return fail("global scalar register: write disappeared");
            const auto operands = graph.opOperands(write);
            if (operands.size() != 3 || operands[1] != data ||
                !isAndOf(graph, operands[0], enable, hold))
                return fail("global scalar register: old-value path was not guarded");
        }

        // Masked whole writes have the same identity rule; the mask remains
        // attached to the sparse write and is never folded into the payload.
        {
            ::wolvrix::lib::core::Design design;
            auto &graph = design.createGraph("masked_register");
            ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
            makeRegister(graph, "q", 8);
            const auto clock = makeInput(graph, "clk", 1);
            const auto enable = makeInput(graph, "enable", 1);
            const auto hold = makeInput(graph, "hold", 1);
            const auto data = makeInput(graph, "data", 8);
            const auto mask = makeInput(graph, "mask", 8);
            const auto old = makeReadWhole(graph, "q", "old", 8);
            const auto next = makeMux(graph, "next", 8, hold, data, old);
            makeWholeWrite(graph, writerOrder, "write", "q", enable, next, clock, true, mask);

            PassManager manager;
            manager.addPass(std::make_unique<RegisterWriteNormalizePass>(true));
            PassDiagnostics diags;
            if (!manager.run(design, diags).success || diags.hasError())
                return fail("global masked register: normalization failed");
            ::wolvrix::lib::core::OperationId write;
            for (const auto id : graph.operations())
                if (id.valid() && graph.opKind(id) == ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort)
                    write = id;
            if (!write.valid()) return fail("global masked register: write disappeared");
            const auto operands = graph.opOperands(write);
            if (operands.size() != 4 || operands[1] != data || operands[2] != mask ||
                !isAndOf(graph, operands[0], enable, hold))
                return fail("global masked register: mask or guard changed");
        }

        // A latch write has no event operands and uses latchSymbol/read-port
        // attributes, but otherwise follows the same identity transformation.
        {
            ::wolvrix::lib::core::Design design;
            auto &graph = design.createGraph("latch");
            ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
            makeLatch(graph, "l", 8);
            const auto enable = makeInput(graph, "enable", 1);
            const auto hold = makeInput(graph, "hold", 1);
            const auto data = makeInput(graph, "data", 8);
            const auto mask = makeConst(graph, "mask", 8, "8'hff");
            const auto old = makeReadWhole(graph, "l", "old", 8, true);
            const auto next = makeMux(graph, "next", 8, hold, data, old);
            makeLatchWrite(graph, writerOrder, "write", "l", enable, next, mask);

            PassManager manager;
            manager.addPass(std::make_unique<RegisterWriteNormalizePass>(true));
            PassDiagnostics diags;
            if (!manager.run(design, diags).success || diags.hasError())
                return fail("global latch: normalization failed");
            ::wolvrix::lib::core::OperationId write;
            for (const auto id : graph.operations())
                if (id.valid() && graph.opKind(id) == ::wolvrix::lib::dialect::grh::op::latchWritePort)
                    write = id;
            if (!write.valid()) return fail("global latch: write disappeared");
            const auto operands = graph.opOperands(write);
            if (operands.size() != 3 || operands[1] != data || operands[2] != mask ||
                !isAndOf(graph, operands[0], enable, hold))
                return fail("global latch: old-value path was not guarded");
        }

        // Array mask writes use [enable, index, data, mask, events...].
        // Their one-index constant row is eligible for the same sparse form.
        {
            ::wolvrix::lib::core::Design design;
            auto &graph = design.createGraph("masked_array");
            ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
            makeRegisterArray(graph, "arr", 8, 4);
            const auto clock = makeInput(graph, "clk", 1);
            const auto enable = makeInput(graph, "enable", 1);
            const auto hold = makeInput(graph, "hold", 1);
            const auto data = makeInput(graph, "data", 8);
            const auto mask = makeInput(graph, "mask", 8);
            const auto index = makeConst(graph, "index", 2, "2'd1");
            const auto old = makeReadElem(graph, "arr", "old", index, 8);
            const auto next = makeMux(graph, "next", 8, hold, data, old);
            makeArrayMaskWrite(graph, writerOrder, "write", "arr", enable, index, next, mask, clock);

            PassManager manager;
            manager.addPass(std::make_unique<RegisterWriteNormalizePass>(true));
            PassDiagnostics diags;
            if (!manager.run(design, diags).success || diags.hasError())
                return fail("global masked array: normalization failed");
            ::wolvrix::lib::core::OperationId write;
            for (const auto id : graph.operations())
                if (id.valid() && graph.opKind(id) == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort)
                    write = id;
            if (!write.valid()) return fail("global masked array: write disappeared");
            const auto operands = graph.opOperands(write);
            if (operands.size() != 5 || operands[1] != index || operands[2] != data ||
                operands[3] != mask || !isAndOf(graph, operands[0], enable, hold))
                return fail("global masked array: mask or guard changed");
        }

        // Whole writes to an aggregate are also safe: the identity is the
        // aggregate grh.registerReadPort, rather than an element read.
        {
            ::wolvrix::lib::core::Design design;
            auto &graph = design.createGraph("whole_array");
            ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
            makeRegisterArray(graph, "arr", 8, 4);
            const auto clock = makeInput(graph, "clk", 1);
            const auto enable = makeInput(graph, "enable", 1);
            const auto hold = makeInput(graph, "hold", 1);
            const auto data = makeInput(graph, "data", 32);
            const auto old = makeReadWhole(graph, "arr", "old", 32);
            const auto next = makeMux(graph, "next", 32, hold, data, old);
            makeWholeWrite(graph, writerOrder, "write", "arr", enable, next, clock);

            PassManager manager;
            manager.addPass(std::make_unique<RegisterWriteNormalizePass>(true));
            PassDiagnostics diags;
            if (!manager.run(design, diags).success || diags.hasError())
                return fail("global whole array: normalization failed");
            ::wolvrix::lib::core::OperationId write;
            for (const auto id : graph.operations())
                if (id.valid() && graph.opKind(id) == ::wolvrix::lib::dialect::grh::op::registerWritePort)
                    write = id;
            if (!write.valid()) return fail("global whole array: write disappeared");
            const auto operands = graph.opOperands(write);
            if (operands.size() != 3 || operands[1] != data ||
                !isAndOf(graph, operands[0], enable, hold))
                return fail("global whole array: old-value path was not guarded");
        }
        return 0;
    }

    int testGuardedFoldRejections()
    {
        for (int scenario = 0; scenario < 4; ++scenario)
        {
            ::wolvrix::lib::core::Design design;
            auto &graph = design.createGraph("guarded_reject");
            ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
            makeRegisterArray(graph, "arr", 8, 4);
            const auto clock = makeInput(graph, "clk", 1);
            const auto otherClock = makeInput(graph, "clk2", 1);
            const auto pointer = makeInput(graph, "p", 2);
            const auto pointer2 = makeInput(graph, "p2", 2);
            const auto data = makeInput(graph, "d", 8);
            const auto data2 = makeInput(graph, "d2", 8);
            const int rows = scenario == 0 ? 3 : 4;
            for (int row = 0; row < rows; ++row)
            {
                const auto suffix = std::to_string(row);
                const auto index = makeConst(graph, "i" + suffix, 2, "2'd" + suffix);
                const auto hit = makeOp2(graph, ::wolvrix::lib::dialect::grh::op::eq, "eq" + suffix, 1, pointer, index);
                const auto hit2 = makeOp2(graph, ::wolvrix::lib::dialect::grh::op::eq, "eq2_" + suffix, 1, pointer2, index);
                const auto rowData = scenario == 1 ? makeInput(graph, "row_data" + suffix, 8) : data;
                if (scenario == 3 && row % 2 == 0)
                    makeArrayWrite(graph, writerOrder, "w2_" + suffix, "arr", hit2, index, data2, clock);
                makeArrayWrite(graph, writerOrder, "w" + suffix, "arr", hit, index, rowData,
                               scenario == 2 && row == 0 ? otherClock : clock);
                if (scenario == 3 && row % 2 != 0)
                    makeArrayWrite(graph, writerOrder, "w2_" + suffix, "arr", hit2, index, data2, clock);
            }
            PassManager manager;
            manager.addPass(std::make_unique<MuxTreeFoldPass>(true));
            manager.addPass(std::make_unique<GrhVerifyPass>());
            PassDiagnostics diags;
            if (!manager.run(design, diags).success || diags.hasError())
                return fail("guarded reject: invalid resulting graph");
            if (findWritePortWithDynamicIndex(graph, "arr").valid())
                return fail("guarded reject: folded unsafe scenario " + std::to_string(scenario));
        }
        return 0;
    }

    int testWholeWriteBarrier()
    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("guarded_barrier");
        ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
        makeRegisterArray(graph, "arr", 8, 4);
        const auto clock = makeInput(graph, "clk", 1);
        const auto reset = makeInput(graph, "rst", 1);
        ::wolvrix::lib::core::ValueId ptr[2], data[2];
        for (int source = 0; source < 2; ++source)
        {
            ptr[source] = makeInput(graph, "p" + std::to_string(source), 3);
            data[source] = makeInput(graph, "d" + std::to_string(source), 8);
            if (source == 1)
            {
                const auto whole = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort,
                                                         graph.internSymbol("whole"));
                graph.addOperand(whole, reset);
                graph.addOperand(whole, makeConst(graph, "nonuniform", 32, "32'h11223344"));
                graph.addOperand(whole, clock);
                graph.setAttr(whole, "regSymbol", std::string("arr"));
                writerOrder.assign(graph, whole, "arr");
                graph.setAttr(whole, "eventEdge", std::vector<std::string>{"posedge"});
            }
            for (int row = 0; row < 4; ++row)
            {
                const auto suffix = std::to_string(source) + "_" + std::to_string(row);
                const auto index = makeConst(graph, "i" + suffix, 3, "3'd" + std::to_string(row));
                const auto hit = makeOp2(graph, ::wolvrix::lib::dialect::grh::op::eq, "hit" + suffix, 1, ptr[source], index);
                makeArrayWrite(graph, writerOrder, "w" + suffix, "arr", hit, index, data[source], clock);
            }
        }
        struct Case { Inputs inputs; std::vector<uint64_t> expected; };
        const std::vector<uint64_t> old{1, 2, 3, 4};
        std::vector<Case> cases;
        for (unsigned a = 0; a < 8; ++a)
            for (unsigned b = 0; b < 8; ++b)
                for (unsigned rst = 0; rst < 2; ++rst)
                {
                    Inputs inputs{{clock.index, 1}, {reset.index, rst},
                                  {ptr[0].index, a}, {ptr[1].index, b},
                                  {data[0].index, 91}, {data[1].index, 173}};
                    cases.push_back({inputs, evaluateWrites(graph, inputs, old)});
                }
        PassManager manager;
        manager.addPass(std::make_unique<MuxTreeFoldPass>(true));
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diags;
        if (!manager.run(design, diags).success || diags.hasError()) return fail("barrier: pipeline failed");
        if (countKind(graph, ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort) != 2 ||
            countKind(graph, ::wolvrix::lib::dialect::grh::op::registerWritePort) != 1)
            return fail("barrier: static segments were not independently folded");
        for (const auto &c : cases)
            if (evaluateWrites(graph, c.inputs, old) != c.expected)
                return fail("barrier: whole-write priority changed");
        return 0;
    }

    int testBoundedPointerDomain()
    {
        ::wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("bounded_pointer");
        ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
        makeRegisterArray(graph, "arr", 8, 4);
        const auto clock = makeInput(graph, "clk", 1);
        const auto bit = makeInput(graph, "bit", 1);
        const auto data = makeInput(graph, "data", 8);
        const auto pointer = makeOp2(graph, ::wolvrix::lib::dialect::grh::op::concat, "pointer", 3,
                                     makeConst(graph, "zero", 2, "2'b00"), bit);
        for (int row = 0; row < 2; ++row)
        {
            const auto suffix = std::to_string(row);
            const auto index = makeConst(graph, "i" + suffix, 3, "3'd" + suffix);
            const auto hit = makeOp2(graph, ::wolvrix::lib::dialect::grh::op::eq, "hit" + suffix, 1, pointer, index);
            makeArrayWrite(graph, writerOrder, "w" + suffix, "arr", hit, index, data, clock);
        }
        PassManager manager;
        manager.addPass(std::make_unique<MuxTreeFoldPass>(true));
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diags;
        if (!manager.run(design, diags).success || diags.hasError()) return fail("bounded pointer: pipeline failed");
        if (countKind(graph, ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort) != 1 ||
            !findWritePortWithDynamicIndex(graph, "arr").valid())
            return fail("bounded pointer: complete reachable domain was not folded");
        for (uint64_t row = 0; row < 2; ++row)
        {
            Inputs inputs{{clock.index, 1}, {bit.index, row}, {data.index, 87}};
            auto expected = std::vector<uint64_t>{1, 2, 3, 4};
            expected[row] = 87;
            if (evaluateWrites(graph, inputs, {1, 2, 3, 4}) != expected)
                return fail("bounded pointer: wrong row updated");
        }
        return 0;
    }

} // namespace

int main()
{
    if (int rc = testReadTreeFold())
    {
        return rc;
    }
    if (int rc = testWriteDecoderFold())
    {
        return rc;
    }
    if (int rc = testPadReadFold())
    {
        return rc;
    }
    if (int rc = testGuardedWriteNormalization(false)) return rc;
    if (int rc = testGuardedWriteNormalization(true)) return rc;
    if (int rc = testReadTreeFold(true)) return rc;
    if (int rc = testGuardedWriteNormalization(false, true)) return rc;
    if (int rc = testGuardedWriteNormalization(true, true)) return rc;
    if (int rc = testFrozenPruningProvenance()) return rc;
    if (int rc = testIdentityOverridesEarlierWrite()) return rc;
    if (int rc = testTwoStateOptIn()) return rc;
    if (int rc = testFoldScalarWriters(LogicDomain::TwoState)) return rc;
    if (int rc = testFoldScalarWriters(LogicDomain::FourState)) return rc;
    if (int rc = testScalarEnableAndHold(false)) return rc;
    if (int rc = testScalarEnableAndHold(true)) return rc;
    if (int rc = testScalarWinningHold()) return rc;
    if (int rc = testFoldScalarBarriers()) return rc;
    if (int rc = testGlobalWriteFamilies()) return rc;
    if (int rc = testGuardedFoldRejections()) return rc;
    if (int rc = testWholeWriteBarrier()) return rc;
    if (int rc = testBoundedPointerDomain()) return rc;
    std::cout << "[mux-tree-fold-tests] all tests passed\n";
    return 0;
}
