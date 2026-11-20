#include "core/grh.hpp"
#include "../../lib/emit/grhsim_bool_lane_pack.hpp"
#include "core/transform.hpp"
#include "emit/grhsim_cpp.hpp"
#include "transform/activity_schedule.hpp"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <numeric>
#include <regex>
#include <sstream>
#include <stdexcept>

using namespace wolvrix::lib::grh;
using namespace wolvrix::lib::transform;
using namespace wolvrix::lib::emit;

namespace
{
    void require(bool ok, const std::string &s)
    {
        if (!ok)
            throw std::runtime_error(s);
    }
    std::string read(const std::filesystem::path &p)
    {
        std::ifstream in(p);
        return {std::istreambuf_iterator<char>(in), {}};
    }
    std::string quote(const std::string &s)
    {
        std::string r = "'";
        for (char c : s)
            r += c == '\'' ? "'\\''" : std::string(1, c);
        return r + "'";
    }
    struct Fixture
    {
        Design d;
        Graph &g;
        SessionStore session;
        ActivityScheduleSupernodeToOps nodes{4};
        Fixture() : g(d.createGraph("top")) { d.markAsTop("top"); }
        ValueId value(std::string n, int w, bool sign = false)
        {
            return g.createValue(g.internSymbol(n), w, sign, ValueType::Logic);
        }
        ValueId input(std::string n, int w)
        {
            auto v = value(n, w);
            g.bindInputPort(n, v);
            return v;
        }
        ValueId op(OperationKind k, std::string n, int w, std::vector<ValueId> args, unsigned group = 0,
                   bool sign = false)
        {
            auto id = g.createOperation(k, g.internSymbol(n + "_op"));
            for (auto a : args)
                g.addOperand(id, a);
            auto v = value(n, w, sign);
            g.addResult(id, v);
            nodes[group].push_back(id);
            return v;
        }
        ValueId constant(std::string n, int w, std::string literal, unsigned group = 0)
        {
            auto v = op(OperationKind::kConstant, n, w, {}, group);
            g.setAttr(g.valueDef(v), "constValue", literal);
            return v;
        }
        void reg(std::string name, int w, bool sign = false)
        {
            auto id = g.createOperation(OperationKind::kRegister, g.internSymbol(name));
            g.setAttr(id, "width", int64_t{w});
            g.setAttr(id, "isSigned", sign);
            g.setAttr(id, "initValue", std::to_string(w) + "'d0");
        }
        ValueId regRead(std::string name, std::string symbol, int w, unsigned group, bool sign = false)
        {
            auto v = op(OperationKind::kRegisterReadPort, name, w, {}, group, sign);
            g.setAttr(g.valueDef(v), "regSymbol", symbol);
            return v;
        }
        void write(std::string name, std::string symbol, std::vector<ValueId> args, unsigned group)
        {
            auto id = g.createOperation(OperationKind::kRegisterWritePort, g.internSymbol(name));
            for (auto v : args)
                g.addOperand(id, v);
            g.setAttr(id, "regSymbol", symbol);
            g.setAttr(id, "eventEdge", std::vector<std::string>{"posedge", "negedge"});
            nodes[group].push_back(id);
        }
        template <class T> void slot(std::string n, T v)
        {
            session.insert_or_assign("top.activity_schedule." + n,
                                     std::make_unique<SessionSlotValue<T>>(std::move(v), "bool-lane-test"));
        }
        void schedule()
        {
            std::map<uint32_t, unsigned> owner;
            for (unsigned n = 0; n < nodes.size(); ++n)
                for (auto id : nodes[n])
                    owner[id.index] = n;
            ActivityScheduleValueFanout fanout(g.values().size());
            ActivityScheduleStateReadSupernodes readers;
            for (unsigned n = 0; n < nodes.size(); ++n)
                for (auto id : nodes[n])
                {
                    const auto operation = g.getOperation(id);
                    for (auto v : operation.operands())
                    {
                        const auto def = g.valueDef(v);
                        if (!def.valid() || !owner.contains(def.index) || owner.at(def.index) != n)
                        {
                            auto &f = fanout[v.index - 1];
                            if (std::find(f.begin(), f.end(), n) == f.end())
                                f.push_back(n);
                        }
                    }
                    if (operation.kind() == OperationKind::kRegisterReadPort)
                    {
                        auto attr = operation.attr("regSymbol");
                        readers[std::get<std::string>(*attr)].push_back(n);
                    }
                }
            ActivityScheduleTopoOrder order(nodes.size());
            std::iota(order.begin(), order.end(), 0u);
            slot("supernode_to_ops", nodes);
            slot("value_fanout", fanout);
            slot("topo_order", order);
            slot("state_read_supernodes", readers);
        }
    };
    // Send one real pack through each horizontal sink, including 64+1.
    void checkHorizontalSinks()
    {
        using namespace bool_lanes;
        for (unsigned width : {1u, 2u, 63u, 64u, 65u})
        {
            for (Kind reduction : {Kind::ReduceOr, Kind::ReduceAnd, Kind::Count})
            {
                std::vector<Row> rows;
                Id id = 1;
                for (unsigned start = 0; start < width; start += 64)
                {
                    const unsigned size = std::min(64u, width - start);
                    std::vector<Id> results;
                    for (unsigned j = 0; j < size; ++j)
                    {
                        Row op;
                        op.value = op.op = id++;
                        op.flags = OneBit;
                        op.kind = Kind::Xor;
                        op.width = op.uses = 1;
                        op.args = {10000, 20000 + j};
                        rows.push_back(op);
                        for (unsigned k = 0; k < 8; ++k)
                        {
                            Id input = op.value;
                            op.op = op.value = id++;
                            op.kind = Kind::Not;
                            op.args = {input};
                            rows.push_back(op);
                        }
                        results.push_back(op.value);
                    }
                    Row concat;
                    concat.value = concat.op = id++;
                    concat.kind = Kind::Concat;
                    concat.uses = 1;
                    concat.width = size;
                    concat.args = results;
                    rows.push_back(concat);
                    Row sink;
                    sink.value = sink.op = id++;
                    sink.kind = reduction;
                    sink.width = reduction == Kind::Count ? std::bit_width(size) : 1;
                    sink.args = {concat.value};
                    rows.push_back(sink);
                }
                auto plan = Planner(rows, false).run();
                require((width == 1 && plan.packs.empty()) ||
                            (width > 1 && plan.packs.size() == 1 && plan.packs.front().sinkKind == reduction &&
                             plan.packs.front().roots.size() == std::min(64u, width)),
                        "horizontal sink coverage mismatch");
                require(std::all_of(plan.packs.begin(), plan.packs.end(),
                                    [](const Pack &p) { return p.roots.size() <= 64; }),
                        "invalid machine-word capacity");
                for (auto &r : rows)
                    if (bitOp(r))
                        r.arm = r.op;
                require(Planner(rows, false).run().packs.empty(), "cross-arm pack was accepted");
            }
        }
    }

    void build(Fixture &f, unsigned n)
    {
        auto clk = f.input("clk", 1), rst = f.input("rst", 1), sel = f.input("sel", 1);
        auto x = f.input("x", 64), y = f.input("y", 64), high = f.input("high", 1);
        auto inputField = [&](ValueId source, std::string name, unsigned bit)
        {
            auto v = f.op(OperationKind::kSliceStatic, name, 1, {source});
            f.g.setAttr(f.g.valueDef(v), "sliceStart", int64_t(bit));
            f.g.setAttr(f.g.valueDef(v), "sliceWidth", int64_t(1));
            return v;
        };
        auto xx = f.op(OperationKind::kAssign, "xx", 64, {x});
        auto yy = f.op(OperationKind::kAssign, "yy", 64, {y});
        for (unsigned k = 0; k < 17; ++k)
        {
            xx = f.op(OperationKind::kXor, "phase" + std::to_string(k), 64, {xx, yy});
        }
        std::vector<ValueId> out;
        ValueId first;
        std::vector<ValueId> xs, ys;
        for (unsigned i = 0; i < n; ++i)
        {
            auto name = std::to_string(i);
            xs.push_back(i == 64 ? high : inputField(xx, "a" + name, i));
            ys.push_back(i == 64 ? sel : inputField(yy, "b" + name, i));
        }
        for (unsigned i = 0; i < n; ++i)
        {
            auto a = xs[i], b = ys[i];
            auto name = std::to_string(i);
            for (unsigned j = 0; j < 6; ++j)
            {
                a = f.op(OperationKind::kXor, "xor" + name + "_" + std::to_string(j), 1, {a, b});
                a = f.op(OperationKind::kNot, "not" + name + "_" + std::to_string(j), 1, {a});
                a = f.op(j % 2 ? OperationKind::kOr : OperationKind::kAnd, "mix" + name + "_" + std::to_string(j),
                         1, {a, j % 2 ? sel : b});
            }
            if (i == 0)
                first = a;
            out.push_back(a);
        }
        f.g.bindOutputPort("observed", f.op(OperationKind::kAssign, "observe_first", 1, {first}, 1));
        unsigned part = 0;
        std::vector<ValueId> counts;
        for (unsigned start = 0; start < n; start += 64, ++part)
        {
            auto width = std::min(64u, n - start);
            std::vector<ValueId> members(out.begin() + start, out.begin() + start + width);
            std::reverse(members.begin(), members.end());
            auto packed = f.op(OperationKind::kConcat, "packed" + std::to_string(part), width, members);
            auto cw = std::bit_width(width);
            auto count = f.op(OperationKind::kCountOnes, "count" + std::to_string(part), cw, {packed});
            if (cw < 7)
            {
                auto pad = f.constant("pad" + std::to_string(part), 7 - cw, std::to_string(7 - cw) + "'d0");
                count = f.op(OperationKind::kConcat, "ext" + std::to_string(part), 7, {pad, count});
            }
            counts.push_back(count);
            // Observable reductions use independent original outputs.
            f.g.bindOutputPort("par" + std::to_string(part),
                               f.op(OperationKind::kReduceOr, "red" + std::to_string(part), 1, {packed}, 1));
        }
        auto cnt = counts[0];
        if (counts.size() == 2)
            cnt = f.op(OperationKind::kAdd, "total", 7, counts);
        auto zero = f.constant("zero", 7, "7'd0", 2), one = f.constant("one", 1, "1'b1", 2),
             all = f.constant("ones", 7, "7'd127", 2);
        auto data = f.op(OperationKind::kMux, "next", 7, {rst, cnt, zero}, 2);
        f.reg("q", 7);
        f.write("write", "q", {one, data, all, clk, rst}, 3);
        f.g.bindOutputPort("total", cnt);
        f.g.bindOutputPort("state", f.regRead("qread", "q", 7, 1));
        f.schedule();
    }

    std::map<std::string, std::string> emit(Fixture &f, const std::filesystem::path &dir, const std::string &option)
    {
        EmitOptions opts;
        opts.outputDir = dir;
        opts.topOverrides = {"top"};
        opts.session = &f.session;
        opts.sessionPathPrefix = "top";
        opts.attributes["waveform"] = "off";
        opts.attributes["bool_lane_pack_audit"] = "1";
        if (!option.empty())
            opts.attributes["bool_lane_pack"] = option;
        EmitDiagnostics diag;
        if (!EmitGrhSimCpp(&diag).emit(f.d, opts).success)
        {
            for (const auto &m : diag.messages())
                std::cerr << m.message << '\n';
            throw std::runtime_error("emit failed");
        }
        std::map<std::string, std::string> files;
        for (const auto &p : std::filesystem::directory_iterator(dir))
            if (p.path().extension() == ".cpp" || p.path().extension() == ".hpp")
                files[p.path().filename().string()] = read(p.path());
        GrhSimExecutionPlan execution;
        require(EmitGrhSimCpp(&diag).analyzeExecutionPlan(f.d, opts, execution).success, "execution plan failed");
        uint64_t planned = 0, emitted = 0;
        for (const auto &region : execution.computeLowering)
            if (auto it = region.features.find("bool_lane_pack.packs"); it != region.features.end())
                planned += it->second;
        for (const auto &[file, text] : files)
            for (size_t i = 0; (i = text.find("// Boolean lane pack:", i)) != std::string::npos; ++i)
                ++emitted;
        require(planned == emitted, "execution plan and emitter lane sets disagree");
        return files;
    }

    void compileAndRun(const std::filesystem::path &dir, const std::map<std::string, std::string> &files)
    {
        const char *cxx = std::getenv("CXX");
        for (auto flags : {"-O0", "-O3"})
        {
            std::string cmd = quote(cxx ? cxx : WOLF_TEST_CXX_COMPILER) + " -std=c++20 " + flags +
                              " -fsanitize=address,undefined -fno-sanitize-recover=all -I" + quote(dir.string());
            for (auto &[name, text] : files)
                if (name.ends_with(".cpp"))
                    cmd += " " + quote((dir / name).string());
            cmd += " " + quote((dir / "oracle.cc").string()) + " -o " + quote((dir / "oracle").string());
            require(std::system(cmd.c_str()) == 0, "sanitized model compile failed");
            require(std::system(quote((dir / "oracle").string()).c_str()) == 0,
                    "sanitized model mismatch in " + dir.string());
        }
    }

    void branchOracle(const std::filesystem::path &dir)
    {
        Fixture f;
        f.nodes.resize(2);
        auto x = f.input("x", 8), enable = f.input("enable", 1), select = f.input("select", 1);
        auto y = f.input("y", 8);
        std::vector<ValueId> bits;
        for (unsigned i = 0; i < 8; ++i)
        {
            auto bit = [&](ValueId v, std::string n)
            {
                auto r = f.op(OperationKind::kSliceStatic, n + std::to_string(i), 1, {v});
                f.g.setAttr(f.g.valueDef(r), "sliceStart", int64_t(i));
                f.g.setAttr(f.g.valueDef(r), "sliceWidth", int64_t(1));
                return r;
            };
            auto a = bit(x, "a"), b = bit(y, "b");
            if (i == 0)
                f.g.bindOutputPort("escape", f.op(OperationKind::kAssign, "escaped", 1, {a}, 1));
            auto v = f.op(OperationKind::kXor, "xv" + std::to_string(i), 1, {a, b});
            for (unsigned j = 0; j < 5; ++j)
            {
                auto suffix = std::to_string(i) + "_" + std::to_string(j);
                v = f.op(OperationKind::kNot, "inv" + suffix, 1, {v});
                v = f.op(OperationKind::kXor, "xor" + suffix, 1, {enable, v});
            }
            bits.push_back(v);
        }
        const auto concat = f.op(OperationKind::kConcat, "joined", 8, bits);
        const auto pc = f.op(OperationKind::kCountOnes, "pop", 4, {concat});
        const auto zero = f.constant("zero", 4, "4'd0");
        const auto mux = f.op(OperationKind::kMux, "select_count", 4, {select, pc, zero});
        f.g.bindOutputPort("result", mux);
        f.schedule();
        setenv("WOLVRIX_GRHSIM_CONDITIONAL_MUX_CONES", "1", 1);
        auto files = emit(f, dir, "1");
        unsetenv("WOLVRIX_GRHSIM_CONDITIONAL_MUX_CONES");
        bool inArm = false;
        for (const auto &[file, text] : files)
        {
            auto root = text.find("// Conditional mux cone:");
            auto lane = text.find("// Boolean lane pack:", root);
            auto end = text.find("} else {", root);
            inArm |= root != std::string::npos && lane < end;
        }
        require(inArm, "conditional fixture missed a compressed true arm");
        std::ofstream oracle(dir / "oracle.cc");
        oracle << R"CPP(
#include "grhsim_top.hpp"
int main(){GrhSIM_top m;
for(int reset=0;reset!=2;++reset){m.init();
for(unsigned v=0;v<256;++v)for(unsigned e=0;e<2;++e)for(unsigned s=0;s<2;++s){
 m.x=v;m.y=(v*31+57)&255;m.enable=e;m.select=s; unsigned total=0;
 for(unsigned j=0;j<8;++j){bool bit=((m.x^m.y)>>j)&1;for(int k=0;k<5;++k)bit=(!bit)^bool(e);total+=bit;}
 for(int n=0;n<2;++n){m.eval();if(m.result!=(s?total:0)||bool(m.escape)!=bool(v&1))return 1;}
}}}
)CPP";
        oracle.close();
        compileAndRun(dir, files);
    }

    void oracle(const std::filesystem::path &dir, unsigned n, const std::map<std::string, std::string> &files)
    {
        std::ofstream out(dir / "oracle.cc");
        out << "#define TEST_LANES " << n << "u\n";
        out << R"CPP(
#include "grhsim_top.hpp"
#include <cstdint>
#include <cstdio>
int main(){
 GrhSIM_top m;uint64_t seed=0x97531;
 auto random=[&](){seed^=seed<<13;seed^=seed>>7;seed^=seed<<17;return seed;};
 for(unsigned init=0;init<2;++init){
  m.init();m.clk=0;m.rst=1;m.x=0;m.y=0;m.sel=0;m.high=0;m.eval();
  bool prevClk=false,prevRst=true;unsigned q=0;
  for(unsigned i=0;i<900;++i) {
   m.x=random();m.y=random();m.sel=i%3==1;m.high=i%5==2;m.clk=i%7==2;m.rst=i%31!=4;
   unsigned total=0;bool observed=false;unsigned part[2]={};
   for(unsigned j=0;j<TEST_LANES;++j){
    bool a=j<64?((m.x^m.y)>>j)&1:m.high,b=j<64?(m.y>>j)&1:m.sel;
    for(unsigned k=0;k<6;++k){a=!(a^b);a=k%2?(a||bool(m.sel)):(a&&b);}
    total+=a;part[j/64]+=a;if(j==0)observed=a;
   }
   if((m.clk&&!prevClk)||(!m.rst&&prevRst))q=m.rst?total:0;
   prevClk=m.clk;prevRst=m.rst;
   for(unsigned rep=0;rep<2;++rep){m.eval();
    if(m.total!=total||m.state!=q||bool(m.observed)!=observed||bool(m.par0)!=bool(part[0]))return 1;
#if TEST_LANES==65
    if(bool(m.par1)!=bool(part[1]))return 2;
#endif
   }
  }
 }
}
)CPP";
        out.close();
        compileAndRun(dir, files);
    }
} // namespace
int main()
{
    try
    {
        const auto root = std::filesystem::path(WOLF_SV_EMIT_ARTIFACT_DIR) / "bool-lanes";
        std::filesystem::create_directories(root);
        std::filesystem::path base;
        for (unsigned attempt = 0;; ++attempt)
        {
            base = root / ("run-" + std::to_string(attempt));
            if (std::filesystem::create_directory(base))
                break;
        }
        const char *env = "WOLVRIX_GRHSIM_BOOL_LANE_PACK";
        unsetenv(env);
        checkHorizontalSinks();
        branchOracle(base / "conditional");
        for (unsigned n : {1u, 2u, 63u, 64u, 65u})
        {
            Fixture f;
            build(f, n);
            auto dir = base / (std::to_string(n) + "-on");
            auto files = emit(f, dir, "1");
            bool hit = false;
            for (const auto &[name, code] : files)
                hit |= code.find("// Boolean lane pack:") != std::string::npos;
            require(hit == (n > 1), "unexpected packing at " + std::to_string(n));
            if (n == 2)
            {
                auto off = emit(f, base / "off", "0");
                require(off == emit(f, base / "default", ""), "default changed");
                setenv(env, "1", 1);
                require(off == emit(f, base / "override", "0"), "attribute precedence failed");
                require(files == emit(f, base / "environment", ""), "environment enable mismatch");
                unsetenv(env);
            }
            oracle(dir, n, files);
        }
    }
    catch (const std::exception &e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
