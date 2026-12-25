#include "core/attributes.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "core/transform.hpp"
#include "ingest/ingest.hpp"
#include "transform/grhsim-emit/shape.hpp"
#include "transform/grhsim-partition/partition.hpp"
#include "transform/pass_factory.hpp"
#include "../../lib/transform/grhsim-event-session.hpp"
#include "transform/grhsim-partition/shape.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {
using namespace wolvrix::lib;
using namespace core;
namespace fs = std::filesystem;
namespace partition = transform::partition;

const fs::path fixtures = WOLVRIX_MT_FIXTURES;

void require(bool ok, const std::string& why) {
    if (!ok) throw std::runtime_error(why);
}

std::string read(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    require(bool(file), path.string());
    return {std::istreambuf_iterator<char>(file), {}};
}

// The frontend normally collapses writes in one process into nested muxes.
// Expand the test's ordered register to exercise the other normalized form.
void splitWrites(Graph& graph) {
    namespace sim = dialect::grhsim::op;
    namespace op = dialect::grh::op;
    OperationId writer;
    ValueId previous;
    for (auto id : graph.operations()) {
        if (readAttribute<std::string>(graph, id, "regSymbol") != "ordered") continue;
        if (graph.opKind(id) == sim::registerWritePort) writer = id;
        if (graph.opKind(id) == op::registerReadPort) previous = graph.opResults(id).front();
    }
    auto input = [&](std::string_view name) {
        for (auto port : graph.inputPorts())
            if (port.name == name) return port.value;
        throw std::runtime_error("Missing input");
    };
    const auto fire = graph.opOperands(writer)[0];
    auto value = [&](OperationKind kind) {
        auto operation = graph.createTemporaryOperation(kind);
        auto out = graph.createTemporaryValue(graph.valueLogicalType(previous));
        graph.addResult(operation, out);
        return out;
    };
    auto zero = value(op::constant);
    graph.setAttr(graph.valueDef(zero), "constValue", std::string("64'b0"));
    auto sum = value(op::add);
    graph.addOperand(graph.valueDef(sum), previous);
    graph.addOperand(graph.valueDef(sum), input("step"));
    auto port = [&](OperationId id, int64_t order, ValueId enable, ValueId data) {
        const ValueId operands[]{fire, enable, data};
        graph.replaceOperands(id, operands);
        graph.setAttr(id, "writerOrder", order);
        graph.setAttr(id, "regSymbol", std::string("ordered"));
    };
    port(writer, 0, input("clear"), zero);
    port(graph.createTemporaryOperation(sim::registerWritePort), 1, input("enable"), sum);
    port(graph.createTemporaryOperation(sim::registerWritePort), 2, input("reset"), zero);
}
void emitModel(const fs::path& dir, int threads, bool observe) {
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::SystemVerilog, fixtures / "bank.sv", "test"});
    request.tops = {"top"};
    auto result = ingest::readSources(request);
    for (const auto& diagnostic : result.diagnostics)
        std::cerr << diagnostic.message << '\n';
    require(result.success(), "SV ingestion failed");
    auto& design = *result.design;
    SessionStore session;
    const auto run = [&](std::string_view name, std::initializer_list<std::string_view> args = {}) {
        std::string message;
        auto pass = transform::makePass(name, {args.begin(), args.size()}, message);
        require(bool(pass), message);
        PassManager manager(PassManagerOptions{.session = &session});
        manager.addPass(std::move(pass));
        PassDiagnostics diagnostics;
        const auto status = manager.run(design, diagnostics);
        for (const auto& entry : diagnostics.messages())
            message += entry.message + "\n";
        require(status.success, std::string(name) + " " + message);
    };
    run("hier-flatten", {"-sym-protect=stateful"});
    for (auto step : {"two-state", "import", "normalize", "fold", "share", "cheapen", "state"})
        run(std::string("grhsim-simplify-") + step);
    run("grhsim-partition-decode");
    run("grhsim-simplify-verify");
    splitWrites(*design.findGraph("top"));
    const auto count = "-sim-threads=" + std::to_string(threads);
    // Keep enough independent boxes to exercise byte publication on all 16 lanes.
    run("grhsim-partition-cones",
        {"-in-memory", "-partition-mode=event-two-layer", "-capacity=8", count,
         threads == 4 || threads == 16 ? "-cache-groups=2" : "-cache-groups=1", "-threads-dpi=none"});
    run("grhsim-partition-coarsen", {"-in-memory"});
    run("grhsim-partition-merge", {"-in-memory"});
    run("grhsim-partition-verify-events", {"-in-memory"});
    const auto schedule = requireSessionValue<partition::SessionSchedule>(
                              &session, partition::scheduleSessionKey(*design.findGraph("top")))
                              .schedule;
    if (observe) {
        require(!schedule.demand, "deep tracing must retain ordinary state and task cones");
        return;
    }
    require(schedule.demand && schedule.demand->writers.size() == 258, "missing accumulator bank");
    const auto dynamic = "-dynamic-counts=0";
    run("grhsim-partition-local");
    run("grhsim-partition-shape", {"-dispatch=gsim-byte", "-max-function-ops=128", "-backdoor=1", dynamic});
    run("grhsim-partition-verify-plan");
    if (threads == 1) {
        namespace staged = transform::event_staged;
        const auto& source = *design.findGraph("top");
        const auto& workspace = requireSessionValue<staged::DemandWorkspace>(&session, staged::demandKey(source));
        const auto& plan = requireSessionValue<staged::SessionPlan>(&session, staged::planSessionKey(source));
        auto invalid = *plan.shape;
        std::swap(invalid.bank[0].delta, invalid.bank[1].delta);
        const auto& graph = *workspace.lowered->findGraph("top");
        const auto issues = partition::verifyShape(graph, plan.schedule, invalid, 1, &*plan.local);
        require(std::ranges::find(issues, "Invalid task data program or accumulator layout") != issues.end(),
                "accepted swapped increment cells");
    }
    run("grhsim-partition-skeleton", {"-dispatch=gsim-byte", "-max-function-ops=128", dynamic});
    run("grhsim-emit", {"-output=" + dir.string(), "-backdoor=1", dynamic});
}

void execute(const fs::path& dir, int threads) {
    std::ofstream file(dir / "check.mk");
    file << "include Makefile\n"
         << "CPPFLAGS += -I" WOLVRIX_MT_FST_INCLUDE " -I.\n"
         << "CXXFLAGS += " << (threads > 1 ? "-fsanitize=thread -O1 -g" : "") << "\n"
         << "check: $(ARCHIVE)\n"
         << "\t$(CXX) $(CPPFLAGS) $(CXXFLAGS) " << (fixtures / "bank.cpp").string()
         << " $(ARCHIVE) " WOLVRIX_MT_FST_LIBRARY " -lz -o runner\n"
         << "\tTSAN_OPTIONS=halt_on_error=1 ./runner > output.txt\n";
    file.close();
    auto command = "make -C \"" + dir.string() + "\" -f check.mk -j6 CXX=clang++ check > \"" +
                   (dir / "run.log").string() + "\" 2>&1";
    if (std::system(command.c_str())) throw std::runtime_error(read(dir / "run.log"));
    auto output = read(dir / "output.txt");
    require(output.find("count ffffffffffffffff 2 0") != output.npos, "pre-edge count and sum");
    require(output == read(dir.parent_path() / "1/output.txt"), "task ordering changed");
    require(fs::file_size(dir / "trace.fst") != 0, "empty waveform");
}
} // namespace

int main() {
    try {
        setenv("WOLVRIX_GRHSIM_ACCUMULATE_BANK", "1", 1);
        setenv("WOLVRIX_GRHSIM_WAVEFORM", "1", 1);
        setenv("WOLVRIX_GRHSIM_SNAPSHOT", "1", 1);
        const auto root =
            fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : WOLVRIX_MT_ARTIFACTS) / "grhsim-accumulate-exec";
        setenv("WOLVRIX_GRHSIM_NETS", "*", 1);
        emitModel(root, 1, true);
        unsetenv("WOLVRIX_GRHSIM_NETS");
        for (int threads : {1, 2, 4, 8, 16}) {
            auto dir = root / std::to_string(threads);
            fs::create_directories(dir);
            emitModel(dir, threads, false);
            execute(dir, threads);
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
