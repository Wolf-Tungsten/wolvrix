#include "emit/grhsim/cpu-st-cpp.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "function-writer.hpp"
#include "grhsim_partition_fixture.hpp"
#include "ingest/ingest.hpp"
#include "json-writer.hpp"
#include "transform/grhsim/nba-schedule.hpp"
#include "../../lib/transform/grhsim/event-partition.hpp"

#include "slang/text/Json.h"

#include <limits>
#include <sstream>
#include <regex>

namespace {
using namespace partition_test;
namespace emit = wolvrix::lib::emit;
using wolvrix::lib::emit::grhsim_detail::Code;
using wolvrix::lib::emit::grhsim_detail::Function;
using wolvrix::lib::emit::grhsim_detail::Local;
using wolvrix::lib::emit::grhsim_detail::writeFunction;
using wolvrix::lib::emit::grhsim_detail::writeValueStruct;

void partitionEvent(Fixture& fixture, std::initializer_list<std::string_view> options = {}) {
    run(fixture.design, "activity-partition", fixture.session, options);
    run(fixture.design, "split-compute-nba", fixture.session);
}

std::string readFile(const std::filesystem::path& path) {
    std::ifstream stream(path); require(bool(stream), "Missing artifact: " + path.string());
    return {std::istreambuf_iterator<char>(stream), {}};
}

void testStreamingJsonWriter() {
    using wolvrix::lib::emit::grhsim_detail::StreamingJsonWriter;
    std::string text;
    for (unsigned byte = 0; byte < 32; ++byte) text.push_back(static_cast<char>(byte));
    text += "\"/\\ UTF-8: \xc3\xa9 \xe4\xb8\xad \xf0\x9f\x98\x80";
    const auto payload = [&](auto& json) {
        json.startObject();
        json.writeProperty(text); json.writeValue(std::string_view(text));
        json.writeProperty("empty"); json.writeValue(std::string_view{});
        json.writeProperty("nested"); json.startArray();
        json.startObject(); json.endObject();
        json.startArray(); json.endArray();
        json.startObject();
        json.writeProperty("array"); json.startArray(); json.endArray();
        json.writeProperty("object"); json.startObject(); json.endObject();
        json.endObject();
        json.endArray();
        json.writeProperty("numbers"); json.startArray();
        json.writeValue(std::numeric_limits<uint64_t>::max());
        json.writeValue(uint64_t(0));
        json.writeValue(std::numeric_limits<int64_t>::min());
        json.writeValue(std::numeric_limits<int64_t>::max());
        json.writeValue(int64_t(0));
        json.writeValue(true); json.writeValue(false);
        json.endArray();
        json.endObject();
    };
    slang::JsonWriter reference;
    payload(reference);
    std::ostringstream output;
    StreamingJsonWriter streaming(output);
    payload(streaming);
    require(output.str() == reference.view(), "Streaming JSON differs from buffered JSON");

    // Spliced values consume an object property and participate in array
    // comma insertion exactly like values emitted through the regular API.
    std::istringstream objectSpool(output.str()), arraySpool(output.str());
    std::ostringstream rawOutput;
    StreamingJsonWriter raw(rawOutput);
    raw.startObject();
    raw.writeProperty("payload"); raw.writeRawValue(objectSpool);
    raw.writeProperty("array"); raw.startArray();
    raw.writeValue(true); raw.writeRawValue(arraySpool); raw.writeValue(false);
    raw.endArray();
    raw.writeProperty("after"); raw.startObject(); raw.endObject();
    raw.endObject();
    slang::JsonWriter rawReference;
    rawReference.startObject();
    rawReference.writeProperty("payload"); payload(rawReference);
    rawReference.writeProperty("array"); rawReference.startArray();
    rawReference.writeValue(true); payload(rawReference); rawReference.writeValue(false);
    rawReference.endArray();
    rawReference.writeProperty("after"); rawReference.startObject(); rawReference.endObject();
    rawReference.endObject();
    require(rawOutput.str() == rawReference.view(), "Raw JSON spool changed nesting or comma handling");
}

// Resolve names from the emitted map rather than duplicating the naming policy.
std::string mappedName(const std::filesystem::path& directory, std::string_view category, uint32_t index) {
    const auto map = readFile(directory / "code-map.json");
    const auto key = category == "value" ? "value_id" : "operation_id";
    const auto id = std::string(category == "value" ? "v" : "o") + std::to_string(index);
    const std::regex record("\"" + std::string(key) + "\":\"" + id +
        "\",\"cpp_name\":\"([A-Za-z_][A-Za-z0-9_]*)\"");
    std::smatch found;
    require(std::regex_search(map, found, record), "Missing code-map name for " + id);
    return found[1].str();
}

std::string mappedValue(const std::filesystem::path& directory, ::wolvrix::lib::core::ValueId value) {
    return mappedName(directory, "value", value.index);
}

std::string mappedOperation(const std::filesystem::path& directory, ::wolvrix::lib::core::OperationId op) {
    return mappedName(directory, "operation", op.index);
}

std::string mappedPackedPrefix(const std::filesystem::path& directory, ::wolvrix::lib::core::ValueId value) {
    const auto map = readFile(directory / "code-map.json");
    const std::regex record("\"value_id\":\"v" + std::to_string(value.index) +
        "\",\"cpp_name\":\"[A-Za-z_][A-Za-z0-9_]*\",\"packed_prefix\":\"([A-Za-z_][A-Za-z0-9_]*)\"");
    std::smatch found;
    require(std::regex_search(map, found, record), "Missing packed prefix in code-map");
    return found[1].str();
}

std::string generatedCpp(const std::filesystem::path& directory) {
    std::string result;
    for (const auto& entry : std::filesystem::directory_iterator(directory))
        if (entry.path().extension() == ".cpp" || entry.path().extension() == ".hpp") result += readFile(entry.path());
    return result;
}

// Only split top-level records; braces and escaped quotes in source metadata
// are data, and must never truncate an operation's nested storage records.
std::vector<std::string> mappedRecords(const std::string& map, std::string_view array) {
    const auto marker = "\"" + std::string(array) + "\":[";
    const auto begin = map.find(marker);
    require(begin != std::string::npos, "Code map lacks array " + std::string(array));
    std::vector<std::string> result;
    bool quoted = false, escaped = false; unsigned depth = 0; std::size_t start = 0;
    for (std::size_t i = begin + marker.size(); i < map.size(); ++i) {
        const auto ch = map[i];
        if (quoted) {
            if (escaped) escaped = false;
            else if (ch == '\\') escaped = true;
            else if (ch == '"') quoted = false;
            continue;
        }
        if (ch == '"') { quoted = true; continue; }
        if (ch == '{') { if (depth++ == 0) start = i; }
        else if (ch == '}') {
            require(depth != 0, "Unbalanced code-map object");
            if (--depth == 0) result.push_back(map.substr(start, i - start + 1));
        } else if (ch == ']' && depth == 0) return result;
    }
    throw std::runtime_error("Unterminated code-map array");
}

void inspectOperationStorage(const std::filesystem::path& directory, const ::wolvrix::lib::core::Graph& graph) {
    const auto map = readFile(directory / "code-map.json");
    const auto header = readFile(directory / "grhsim_top.hpp");
    const auto records = mappedRecords(map, "operations");
    const auto functions = mappedRecords(map, "functions");
    std::map<std::string, std::set<std::string>> phaseOperations;
    const std::regex root(R"REGEX("root_function":"(~?[A-Za-z_][A-Za-z0-9_]*)")REGEX");
    const std::regex operation(R"REGEX("(o[0-9]+)")REGEX");
    for (const auto& function : functions) {
        std::smatch match; require(std::regex_search(function, match, root), "Function map omitted its root");
        const auto start = function.find("\"operations\":[");
        const auto end = start == std::string::npos ? start : function.find(']', start);
        require(start != std::string::npos && end != std::string::npos, "Function map omitted its operation list");
        const auto body = function.substr(start, end - start);
        for (std::sregex_iterator it(body.begin(), body.end(), operation), last; it != last; ++it)
            phaseOperations[match[1].str()].insert((*it)[1].str());
    }
    const std::regex identity(R"REGEX(^[{]"operation_id":"(o[0-9]+)","cpp_name":"([A-Za-z_][A-Za-z0-9_]*)")REGEX");
    std::map<std::string, std::pair<const std::string*, std::string>> byId;
    for (const auto& record : records) {
        std::smatch match; require(std::regex_search(record, match, identity), "Invalid code-map operation identity");
        byId.emplace(match[1].str(), std::pair{&record, match[2].str()});
    }
    std::map<std::string, std::vector<std::string>> actualStorage;
    const auto declaredFields = [](const std::string& body) {
        std::vector<std::string> result;
        const std::regex field(R"REGEX(^[ \t]+.+[ \t]+([A-Za-z_][A-Za-z0-9_]*)(?:[{][^;]*[}])?;[ \t]*$)REGEX");
        std::istringstream lines(body);
        std::string line;
        while (std::getline(lines, line)) {
            const auto comment = std::min(line.find("/*"), line.find("//"));
            if (comment != std::string::npos) line.resize(comment);
            // Fields use brace initializers. The defaulted constructor has an
            // equals sign and must not become a fictional field named default.
            // Do not reject all parentheses: unsigned _BitInt(N) is a type.
            if (line.find('=') != std::string::npos) continue;
            std::smatch match;
            if (std::regex_match(line, match, field)) result.push_back(match[1].str());
        }
        return result;
    };
    for (const auto& store : mappedRecords(map, "stores")) {
        const std::regex name(R"REGEX(^[{]"name":"([A-Za-z_][A-Za-z0-9_]*)")REGEX");
        std::smatch match; require(std::regex_search(store, match, name), "Invalid exported store name");
        const auto storeName = match[1].str();
        const std::regex type(R"REGEX("type":"([A-Za-z_][A-Za-z0-9_]*)")REGEX");
        require(std::regex_search(store, match, type), "Exported store omitted its declared type");
        const auto begin = header.find("struct " + match[1].str() + " {");
        const auto end = begin == std::string::npos ? begin : header.find("    };", begin);
        require(begin != std::string::npos && end != std::string::npos, "Mapped store has no generated declaration");
        const auto body = header.substr(begin, end - begin);
        const auto fields = mappedRecords(store, "fields");
        for (const auto& member : declaredFields(body)) {
            require(std::any_of(fields.begin(), fields.end(), [&](const auto& record) {
                return record.starts_with("{\"name\":\"" + member + "\",") &&
                    record.find("\"reference\":\"" + storeName + "." + member + "\"") != std::string::npos;
            }), "Exported store omits an actual field: " + storeName + "." + member);
        }
    }
    for (const auto store : {"committed_state_value", "edge_last_sampled_level",
                             "edge_fired_this_round", "system_state_value"}) {
        const auto begin = header.find(std::string("struct ") + store + "Type {");
        const auto end = begin == std::string::npos ? begin : header.find("    };", begin);
        if (begin == std::string::npos || end == std::string::npos) continue;
        const auto body = header.substr(begin, end - begin);
        for (const auto& member : declaredFields(body))
            actualStorage[member].push_back(std::string(store) + "." + member);
    }
    for (const auto op : graph.operations()) {
        const auto id = "o" + std::to_string(op.index);
        const auto entry = byId.find(id); require(entry != byId.end(), "Code map omitted an operation");
        const auto& member = entry->second.second;
        const auto storage = mappedRecords(*entry->second.first, "storage");
        auto expected = actualStorage[member];
        const auto capture = actualStorage.find(member + "_captured_enable");
        if (capture != actualStorage.end()) expected.insert(expected.end(), capture->second.begin(), capture->second.end());
        for (const auto& reference : expected) {
            require(std::any_of(storage.begin(), storage.end(), [&](const auto& record) {
                return record.find("\"reference\":\"" + reference + "\"") != std::string::npos;
            }), "Code map omitted actual operation storage: " + reference);
        }
        if (graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::registerDecl || graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::latch) {
            require(phaseOperations["init"].contains(id), "State initializer is absent from function provenance: " + id);
        }
        if (graph.opKind(op) == ::wolvrix::lib::dialect::grhsim::op::edgeDetect || entry->second.first->find("\"subscription\":") != std::string::npos)
            require(phaseOperations["init"].contains(id), "Detector/subscription initialization lost provenance: " + id);
    }
}

void inspectFunctions(const std::filesystem::path& directory, std::size_t budget,
                      bool byteSizedComputeSegments = false, std::size_t standaloneBudget = 0) {
    static const std::regex prefetchAddressRow(R"(        &Model::sn_[0-9]+,(?: &Model::sn_[0-9]+,){0,5})");
    std::size_t functions = 0;
    std::ofstream report(directory.parent_path() / "function-lines.tsv");
    report << "source\tfunction\tactual_lines\n";
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        if (entry.path().extension() != ".cpp") continue;
        std::istringstream stream(readFile(entry.path()));
        std::string line, signature; std::size_t count = 0;
        bool prefetchHelper = false;
        std::size_t addressRows = 0;
        while (std::getline(stream, line)) {
            if (!count && line.find("GrhSIM_top::") != std::string::npos && line.find('(') != std::string::npos) {
                count = 1;
                signature = line;
                prefetchHelper = entry.path().filename() == "grhsim_top_compute_prefetch.cpp" &&
                    signature.starts_with("[[gnu::noinline]] void GrhSIM_top::prefetch_compute(");
                addressRows = 0;
                continue;
            }
            if (!count) continue;
            ++count;
            if (prefetchHelper && std::regex_match(line, prefetchAddressRow)) ++addressRows;
            if (line == "}") {
                const bool computeSegment = byteSizedComputeSegments &&
                    signature.starts_with("void GrhSIM_top::compute_active_batch_");
                const bool scalarCommit = signature.starts_with("void GrhSIM_top::p_commit_scalars()");
                const auto functionBudget = standaloneBudget && signature.starts_with("void GrhSIM_top::sn_")
                    ? standaloneBudget : budget;
                if (prefetchHelper) {
                    // The separate runtime helper is outside the manifest's graph functions.
                    // Its address data grows with the model, but its executable body stays small.
                    require(addressRows != 0 && count - addressRows <= 32,
                            "Compute prefetch helper must have an address table and bounded code");
                } else {
                    require(computeSegment || scalarCommit || count <= functionBudget,
                            "Function actually exceeds budget: " + signature);
                    ++functions;
                }
                report << entry.path().filename().string() << '\t' << signature << '\t' << count << '\n';
                count = 0;
            }
        }
        require(count == 0, "Generated function did not end at its own scope");
    }
    require(functions > 10, "Independent line scan found too few generated functions");
    const auto manifest = readFile(directory / "manifest.json");
    const auto activation = readFile(directory / "activation-stats.json");
    require(manifest.find("\"activation_stats\": \"activation-stats.json\"") != std::string::npos &&
            activation.find("\"schema\": \"grhsim-activation-stats.v1\"") != std::string::npos,
            "Emitter omitted activation-edge statistics");
    const auto header = readFile(directory / "grhsim_top.hpp");
    require(!readFile(directory / "code-map.json").empty(), "Emitter omitted the code map");
    require(!readFile(directory / "grhsim.txt").empty(), "Emitter omitted the readable graph");
    std::size_t recorded = 0, offset = 0;
    while ((offset = manifest.find("\"lines\":", offset)) != std::string::npos) { ++recorded; ++offset; }
    require(recorded == functions, "Manifest omitted a generated function");
}

void runMakefile(const std::filesystem::path& path) {
    std::ofstream make(path / "run.mk");
    make << "CXX := clang++\nCXXFLAGS := -std=c++20 -O1 -fno-strict-aliasing -DWOLVRIX_GRHSIM_PERF=1 -DWOLVRIX_GRHSIM_SN_TIMING=1\n"
        << "FST_INCLUDE := " << WOLVRIX_CPU_ST_TEST_FST_DIR << "\n"
        << "model/libgrhsim_top.a: model/Makefile\n\t$(MAKE) -C model CXX='$(CXX)' CXXFLAGS='$(CXXFLAGS)'\n"
        << "driver: driver.cpp model/libgrhsim_top.a\n\t$(CXX) $(CXXFLAGS) -I$(FST_INCLUDE) $< model/libgrhsim_top.a -lz -o $@\n"
        << "run: driver\n\tWOLVRIX_GRHSIM_SN_PROFILE=profile.tsv ./driver > observations.txt\n"
        << ".PHONY: run\n";
}

void manualCase(Fixture&, std::string, std::size_t, const std::string&, const std::string&, bool,
                const std::map<std::string, std::string>&);

void testExecutionCounters() {
    Fixture fixture;
    const auto clock = fixture.input("clock"), enable = fixture.input("enable"), data = fixture.input("data", 8);
    const auto scalar = fixture.state("scalar", 8), array = fixture.state("array", 8192, {1024});
    const auto index = fixture.constant(10, "0");
    const auto sum = fixture.compute(::wolvrix::lib::dialect::grh::op::add, Fixture::type(8), {data, fixture.read(scalar)});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, scalar, {enable, sum, clock});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWriteArrayPort, array, {enable, index, sum, clock});
    fixture.graph.bindOutputPort("scalar_out", fixture.read(scalar));
    fixture.graph.bindOutputPort("array_out", fixture.read(array, {index}));
    const auto format = fixture.graph.createOperation(::wolvrix::lib::dialect::grh::op::constant);
    const auto text = fixture.graph.createValue({::wolvrix::lib::core::ValueType::String, 0, false, ::wolvrix::lib::core::LogicDomain::TwoState, {}});
    fixture.graph.addResult(format, text); fixture.graph.setAttr(format, "constValue", std::string("count=%d"));
    fixture.task("display", {enable, text, data, clock}, {"posedge"});
    fixture.task("strobe", {enable, text, data, clock}, {"posedge"});
    fixture.task("monitor", {enable, text, data});
    const auto random = fixture.compute(::wolvrix::lib::dialect::grh::op::systemFunction, Fixture::type(32), {});
    fixture.graph.setAttr(fixture.graph.valueDef(random), "name", std::string("random"));
    fixture.graph.bindOutputPort("random_out", random);
    const auto imported = fixture.graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport, fixture.graph.internSymbol("count_dpi"));
    fixture.graph.setAttr(imported, "argsName", std::vector<std::string>{});
    fixture.graph.setAttr(imported, "argsDirection", std::vector<std::string>{});
    fixture.graph.setAttr(imported, "argsWidth", std::vector<int64_t>{});
    fixture.graph.setAttr(imported, "argsSigned", std::vector<bool>{});
    fixture.graph.setAttr(imported, "hasReturn", false);
    const auto call = fixture.graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicCall);
    fixture.graph.addOperand(call, enable); fixture.graph.addOperand(call, clock);
    fixture.graph.setAttr(call, "targetImportSymbol", std::string("count_dpi"));
    fixture.graph.setAttr(call, "eventEdge", std::vector<std::string>{"posedge"});
    fixture.convert(); fixture.split(); partitionEvent(fixture);
    std::map<std::string, std::string> defaultFiles;
    for (const bool explicitOff : {false, true}) {
        const auto path = artifact(explicitOff ? "execution-counts-off" : "execution-counts-default");
        std::filesystem::remove_all(path);
        ::wolvrix::lib::core::EmitDiagnostics diagnostics; emit::GrhSimCpuStCpp emitter(&diagnostics);
        ::wolvrix::lib::core::EmitOptions options; options.outputDir = path.string(); options.session = &fixture.session;
        if (explicitOff) options.attributes["execution-counters"] = "off";
        const auto result = emitter.emit(fixture.design, options);
        require(result.success, "Failed to emit disabled counter model");
        for (const auto& file : result.artifacts) {
            const auto name = std::filesystem::path(file).filename().string();
            const auto contents = readFile(file);
            if (explicitOff) require(defaultFiles.at(name) == contents, "Disabled counters changed generated source");
            else defaultFiles.emplace(name, contents);
        }
        require(result.artifacts.size() == defaultFiles.size(), "Disabled counters changed emitted files");
    }
    for (const std::size_t budget : {16u, 1024u}) {
        const auto label = "execution-counts-b" + std::to_string(budget);
        manualCase(fixture, label, budget, "static unsigned calls; extern \"C\" void count_dpi() { ++calls; }", R"(
for (unsigned epoch = 0; epoch < 2; ++epoch) {
    model.init(); calls = 0; std::uint8_t expected = 0;
    for (unsigned step = 0; step < 12; ++step) {
        model.clock = step & 1; model.enable = step % 3 != 0; model.data = step + 1; model.eval();
        if (model.clock && model.enable) expected += model.data;
        assert(model.scalar_out == expected && model.array_out == expected);
    }
    assert(calls == 4);
    const char *path = epoch == 0 ? "execution1.tsv" : "execution2.tsv";
    auto *stream = std::fopen(path, "w"); assert(stream); model.dump_execution_counts(stream); std::fclose(stream);
}
)", false, {{"execution-counters", "on"}});
    }
}

void manualCase(const ::wolvrix::lib::core::Design& design, ::wolvrix::lib::core::SessionStore& session,
                std::string label, std::size_t budget, const std::string& support,
                const std::string& body, bool waveform,
                const std::map<std::string, std::string>& attributes, bool singleClock = false) {
    const auto path = artifact(label);
    std::filesystem::remove_all(path); std::filesystem::create_directories(path);
    ::wolvrix::lib::core::EmitDiagnostics diagnostics;
    emit::GrhSimSingleClockCpuStCpp single(&diagnostics);
    emit::GrhSimCpuStCpp general(&diagnostics);
    ::wolvrix::lib::core::Emit& emitter = singleClock ? static_cast<::wolvrix::lib::core::Emit&>(single) : general;
    ::wolvrix::lib::core::EmitOptions options;
    options.outputDir = (path / "model").string(); options.session = &session;
    options.attributes = {{"max-function-lines", std::to_string(budget)}, {"max-tu-bytes", "4096"}, {"waveform", waveform ? "declared-symbols" : "none"}};
    if (singleClock) {
        options.attributes["inline-supernodes"] = "on";
        options.attributes["compact-supernode-expressions"] = "off";
        options.attributes["compact-next-arrays"] = "off";
        options.attributes["compact-compute-dispatch"] = "off";
        options.attributes["small-next-array-bytes"] = "0";
    }
    for (const auto& [key, value] : attributes) options.attributes[key] = value;
    if (!emitter.emit(design, options).success) {
        std::string message;
        for (const auto& entry : diagnostics.messages()) message += entry.message + '\n';
        throw std::runtime_error(label + ": " + message);
    }
    const auto segmentBytes = attributes.find("inline-compute-segment-bytes");
    const auto standaloneBudget = attributes.find("standalone-supernode-max-lines");
    const auto inlineNodes = attributes.find("inline-supernodes");
    const bool standaloneEvent = !singleClock && inlineNodes != attributes.end() && inlineNodes->second == "off";
    const auto standaloneLines = standaloneBudget != attributes.end() ? std::stoull(standaloneBudget->second)
        : standaloneEvent && budget == emit::GrhSimCpuStCpp::defaultMaxFunctionLines ? 4096 : 0;
    inspectFunctions(path / "model", budget, segmentBytes != attributes.end() && segmentBytes->second != "0",
                     standaloneLines);
    inspectOperationStorage(path / "model", *design.findGraph("top"));
    std::ofstream driver(path / "driver.cpp");
    driver << "#include \"model/grhsim_top.hpp\"\n#include <cassert>\n" << support << "\nint main() {\nGrhSIM_top model;\n" << body << "\nreturn 0;\n}\n";
    runMakefile(path);
    std::ofstream make(artifact("Makefile"), std::ios::app);
    make << "\n.PHONY: " << label << "\nrun: " << label << '\n' << label << ":\n\t$(MAKE) -C " << label << " -f run.mk run\n";
}

void manualCase(Fixture& fixture, std::string label, std::size_t budget,
                const std::string& support, const std::string& body, bool waveform = true,
                const std::map<std::string, std::string>& attributes = {}) {
    manualCase(fixture.design, fixture.session, std::move(label), budget, support, body, waveform, attributes);
}

void testTableStateDump() {
    namespace core = ::wolvrix::lib::core;
    namespace grh = ::wolvrix::lib::dialect::grh;
    Fixture fixture;
    auto& graph = fixture.graph;
    fixture.input("bit_value");
    fixture.input("wide", 137);
    const auto input = [&](std::string_view name, const core::LogicalType& type) {
        const auto value = graph.createValue(graph.internSymbol(name), type);
        graph.bindInputPort(name, value);
    };
    auto signedType = Fixture::type(13);
    signedType.isSigned = true;
    input("signed_value", signedType);
    input("real_value", {core::ValueType::Real, 64, false, core::LogicDomain::TwoState, {}});
    input("text", {core::ValueType::String, 0, false, core::LogicDomain::TwoState, {}});
    input("rows", Fixture::type(144, {2, 3}));
    input("wide_rows", Fixture::type(130, {2}));
    const auto state = fixture.state("reg_q", 12);
    grh::setStateInitSpec(graph, state, {{grh::InitKind::Constant, "12'h6ab"}});
    graph.bindOutputPort("receipt", fixture.read(state));
    fixture.convert();
    fixture.split();
    partitionEvent(fixture);

    const std::string driver = R"CPP(
model.init();
model.bit_value = true;
model.signed_value = -2;
model.wide = (static_cast<unsigned _BitInt(192)>(0x1ab) << 128) | 0x12345u;
model.real_value = -0.0;
model.text = std::string("saved\0suffix", 12);
model.rows = {{{0x120001u, 0x340002u, 0x560003u}, {0x780004u, 0x9a0005u, 0xbc0006u}}};
model.wide_rows = {static_cast<unsigned _BitInt(128)>(1) << 64, 0xabcdefu};
model.eval();
assert(model.receipt == 0x6ab);
model.dumpState(nullptr);
model.dumpState(stdout);
)CPP";
    for (const auto* mode : {"off", "on"}) {
        const auto label = std::string("state-dump-") + mode;
        manualCase(fixture, label, 16, "", driver, false, {{"table-state-dump", mode}});
    }
    std::ofstream make(artifact("Makefile"), std::ios::app);
    make << "\n.PHONY: compare-state-dump\nrun: compare-state-dump\n"
         << "compare-state-dump: state-dump-off state-dump-on\n"
         << "\tcmp state-dump-off/observations.txt state-dump-on/observations.txt\n";
}

// A few emitter regressions replace the partitioner's result to exercise a
// particular schedule. Freeze the synthetic partition dependencies as well.
void setTestComputeOrder(Fixture& fixture, std::vector<std::string> order) {
    auto& graph = fixture.graph;
    std::map<std::string, int64_t> ordinals;
    for (std::size_t i = 0; i < order.size(); ++i) ordinals.emplace(order[i], i);
    const auto ordinal = [&](::wolvrix::lib::core::OperationId op) -> std::optional<int64_t> {
        if (!op) return {};
        const auto path = owner(graph, op);
        if (path.size() != 3 || path[0] != "compute") return {};
        return ordinals.at(path[1]);
    };
    std::set<std::pair<int64_t, int64_t>> dataEdges;
    std::map<int64_t, int64_t> effects;
    for (const auto op : graph.operations()) if (const auto target = ordinal(op)) {
        for (const auto value : graph.opOperands(op)) {
            const auto source = ordinal(graph.valueDef(value));
            if (source && *source != *target) dataEdges.emplace(*source, *target);
        }
        if (const auto effect = ::wolvrix::lib::core::readAttribute<int64_t>(graph, op, "grhsim.effectOrder"))
            effects.emplace(*effect, *target);
    }
    auto dependencyEdges = dataEdges;
    std::optional<int64_t> previous;
    for (const auto& [effect, target] : effects) {
        if (previous && *previous != target) dependencyEdges.emplace(*previous, target);
        previous = target;
    }
    const auto flattened = [](const auto& edges) {
        std::vector<int64_t> result;
        for (const auto& [source, target] : edges) {
            result.push_back(source);
            result.push_back(target);
        }
        return result;
    };
    graph.setMetadata(sim::kComputePartitionOrder, std::move(order));
    graph.setMetadata(sim::kActivityDataEdges, flattened(dataEdges));
    graph.setMetadata(sim::kActivityDependencyEdges, flattened(dependencyEdges));
    if (graph.metadata(sim::kEventActivity)) {
        sim::detail::recordEventPartitions(graph);
    }
}

// Expected results are calculated on the pre-partition logical graph. The
// generated program is compiled/executed by the outer project Make target.
void writeCase(Fixture& fixture, const ::wolvrix::lib::core::Design& reference,
               const std::vector<std::map<std::string, uint64_t>>& inputs,
               const std::string& label, std::size_t budget, std::size_t tuBytes,
               const std::map<std::string, std::string>& attributes = {}) {
    const auto path = artifact(label);
    std::filesystem::remove_all(path); std::filesystem::create_directories(path);
    ::wolvrix::lib::core::EmitDiagnostics diagnostics;
    emit::GrhSimCpuStCpp emitter(&diagnostics);
    ::wolvrix::lib::core::EmitOptions options;
    options.outputDir = (path / "model").string(); options.session = &fixture.session;
    options.attributes = {{"max-function-lines", std::to_string(budget)}, {"max-tu-bytes", std::to_string(tuBytes)}, {"waveform", "declared-symbols"}};
    for (const auto& [key, value] : attributes) options.attributes[key] = value;
    const auto checkpoint = json(fixture.design);
    const auto stamp = ::wolvrix::lib::core::DesignStamp::capture(fixture.graph);
    const auto result = emitter.emit(fixture.design, options);
    if (!result.success) {
        std::string message;
        for (const auto& entry : diagnostics.messages()) message += entry.message + "\n";
        throw std::runtime_error(label + ": " + message);
    }
    require(stamp.matches(fixture.graph) && checkpoint == json(fixture.design), "Emit changed graph or partitions");
    sim::requireNbaSchedule(&fixture.session, fixture.graph);
    inspectFunctions(path / "model", budget);
    inspectOperationStorage(path / "model", fixture.graph);
    // Keep the oracle data out of the C++ source for large shaped outputs.
    std::ofstream values(path / "expected.txt");
    values.exceptions(std::ios::badbit | std::ios::failbit);
    std::ofstream driver(path / "driver.cpp");
    driver << R"CPP(
#include "model/grhsim_top.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>

template<unsigned Width, class Leaf>
bool matches(const Leaf& value, std::istream& expected, unsigned& row, unsigned& word) {
    for (word = 0; word < (Width + 63) / 64; ++word) {
        std::uint64_t actual = static_cast<std::uint64_t>(value);
        if constexpr (Width > 64) {
            actual = static_cast<std::uint64_t>(value >> (word * 64));
        }
        const unsigned bits = std::min(64u, Width - word * 64);
        const auto mask = bits == 64 ? UINT64_MAX : (UINT64_C(1) << bits) - 1;
        std::uint64_t saved;
        if (!(expected >> saved) || (actual & mask) != saved) {
            return false;
        }
    }
    ++row;
    return true;
}

template<unsigned Width, class Element, std::size_t Size>
bool matches(const std::array<Element, Size>& value, std::istream& expected, unsigned& row, unsigned& word) {
    for (const auto& element : value) {
        if (!matches<Width>(element, expected, row, word)) {
            return false;
        }
    }
    return true;
}

int main() {
    std::ifstream expected("expected.txt");
    if (!expected) {
        std::fputs("Could not open expected.txt\n", stderr);
        return 1;
    }
    GrhSIM_top model;
    model.configure_waveform(true, "trace.fst");
    model.set_runtime_profile_enabled(true);
    unsigned row, word;
)CPP";
    grhsim_test::Oracle oracle(*reference.findGraph("top"));
    for (unsigned epoch = 0; epoch < 3; ++epoch) {
        oracle.init(); driver << "model.init();\n";
        for (std::size_t step = 0; step < inputs.size(); ++step) {
            for (const auto& [name, value] : inputs[step]) driver << "model." << name << " = " << value << ";\n";
            driver << "model.eval();\n";
            const auto expected = oracle.eval(inputs[step]);
            for (const auto& port : reference.findGraph("top")->outputPorts()) {
                const auto type = reference.findGraph("top")->valueLogicalType(port.value);
                const auto value = slang::SVInt::fromString(expected.outputs.at(port.name));
                const auto width = type.leafWidth(), rows = type.width / width;
                driver << "row = 0;\nif (!matches<" << width << ">(model." << port.name
                       << ", expected, row, word)) { std::fprintf(stderr, \"" << label
                       << " epoch=" << epoch << " step=" << step << " port=" << port.name
                       << " row=%u word=%u mismatch\\n\", row, word); return 1; }\n";
                for (int64_t row = 0; row < rows; ++row) {
                    const auto cell = value.slice((row + 1) * width - 1, row * width);
                    for (int64_t word = 0; word < (width + 63) / 64; ++word) {
                        values << cell.getRawPtr()[word] << '\n';
                    }
                }
            }
        }
    }
    driver << "std::uint64_t extra;\nif (expected >> extra) return 1;\n"
           << "model.dump_runtime_profile();\nmodel.dumpState(stdout);\nreturn 0;\n}\n";
    runMakefile(path);
}

void testChunkWriter() {
    Function function{"run"};
    function.locals = {{"std::size_t", "i"}, {"std::uint64_t", "sum"}, {"std::array<std::uint64_t,17>", "values"}};
    std::vector<Code> loop;
    for (unsigned i = 0; i < 40; ++i) loop.push_back(Code::line("@values@[@i@] += " + std::to_string(i) + ";"));
    loop.push_back(Code::line("@sum@ += @values@[@i@];"));
    function.body = {Code::block("for (@i@ = 0; @i@ < @values@.size(); ++@i@)", std::move(loop)), Code::line("result = @sum@;")};
    for (const auto budget : {12, 24, 1024}) {
        const auto result = writeFunction(function, "ChunkTest", budget);
        for (const auto& part : result.functions) require(part.lines <= std::size_t(budget), "Actual function budget exceeded");
        if (budget == 12) {
            require(result.functions.size() > 10 && result.frameDeclaration.find("values") != std::string::npos,
                "Tiny budget failed to split loops/spill cross-chunk array");
            require(result.frameDeclaration.find("i") != std::string::npos, "Loop control did not cross chunks");
        }
    }
    rejects([&] { writeFunction(function, "ChunkTest", 4); }, "Impossible budget accepted");

    Function large{"manyLocals"};
    large.locals.push_back({"std::uint64_t", "sum"});
    for (unsigned i = 0; i < 2048; ++i) {
        const auto name = "value" + std::to_string(i);
        large.locals.push_back({"std::uint64_t", name});
        large.body.push_back(Code::line("@" + name + "@ = " + std::to_string(i) + ";"));
        large.body.push_back(Code::line("@sum@ += @" + name + "@;"));
    }
    large.body.push_back(Code::line("// @unknown@sum@ and @unknown@@sum@"));
    const auto written = writeFunction(large, "ChunkTest", 128);
    require(written.functions.size() > 32, "Large local set did not split");
    std::string definitions;
    for (const auto& part : written.functions) {
        require(part.lines <= 128, "Large local set exceeded the function budget");
        require(part.definition.find("@value") == std::string::npos, "Unresolved local placeholder");
        definitions += part.definition;
    }
    require(definitions.find("// @unknownchunkFrame.sum and @unknown@chunkFrame.sum") != std::string::npos,
            "Overlapping unknown delimiters lost a local placeholder");
    Function assigned = large;
    assigned.name = "assigned"; assigned.zeroInitializeLocals = false;
    assigned.locals[0].initializer = " = 0";
    const auto assignedWritten = writeFunction(assigned, "ChunkTest", 128);
    require(assignedWritten.functions.front().definition.find("chunkFrame_assigned chunkFrame;") != std::string::npos &&
            assignedWritten.frameDeclaration.find("sum = 0;") != std::string::npos,
            "Assigned locals still cleared the frame or lost an explicit initializer");

    Function proven{"proven"};
    proven.budgetByStatements = true;
    proven.omitProvenLocalInit = true;
    proven.locals = {{"std::uint64_t", "bothArms"}, {"std::uint64_t", "oneArm"},
                     {"std::uint64_t", "readFirst"}};
    proven.body.push_back(Code::conditional("condition", {
        Code::line("@bothArms@ = 1;"), Code::line("@oneArm@ = 2;")
    }, {Code::line("@bothArms@ = 3;")}));
    proven.body.push_back(Code::line("@readFirst@ = @readFirst@ + 1;"));
    for (unsigned i = 0; i < 20; ++i)
        proven.body.push_back(Code::line("result = @bothArms@ + @oneArm@ + @readFirst@;"));
    const auto provenWritten = writeFunction(std::move(proven), "ChunkTest", 16);
    require(provenWritten.frameDeclaration.find("bothArms;") != std::string::npos &&
            provenWritten.frameDeclaration.find("oneArm{};") != std::string::npos &&
            provenWritten.frameDeclaration.find("readFirst{};") != std::string::npos &&
            provenWritten.functions.front().definition.find("chunkFrame_proven chunkFrame;") != std::string::npos,
            "Frame initialization must follow assignments across both branches and retain potential initial reads");

    Function dispatch{"dispatch"};
    for (unsigned i = 0; i < 2048; ++i) {
        const auto ordinal = std::to_string(i);
        dispatch.body.push_back(Code::block("if (active[" + ordinal + "])", {
            Code::line("active[" + ordinal + "] = false;"),
            Code::line("node_" + ordinal + "();")
        }));
    }
    const auto batched = writeFunction(dispatch, "ChunkTest", 128);
    require(batched.functions.size() < 160, "Small dispatch guards created one helper per branch");
    require(batched.frameDeclaration.empty(), "A dispatcher-only split created an empty chunk frame");
    for (const auto& part : batched.functions)
        require(part.declaration.find("chunkFrame") == std::string::npos &&
                    part.definition.find("chunkFrame") == std::string::npos,
                "A dispatcher-only split still threaded a frame argument");
    for (const auto& part : batched.functions)
        require(part.lines <= 128, "Batched dispatch exceeded the actual function budget");
    dispatch.body.push_back(Code::line("accept(chunkFrame);"));
    const auto externalCall = writeFunction(dispatch, "ChunkTest", 128);
    require(std::any_of(externalCall.functions.begin(), externalCall.functions.end(), [](const auto& part) {
                return part.definition.find("accept(chunkFrame);") != std::string::npos;
            }), "Removing an unused spill argument changed a source call");

    Function privateSpill{"private_spill"};
    std::string privateSum = "result = ";
    for (unsigned i = 0; i < 20; ++i) {
        const auto name = "private" + std::to_string(i);
        privateSpill.locals.push_back({"std::uint64_t", name});
        privateSum += (i ? " + @" : "@") + name + "@";
    }
    privateSpill.body = {Code::line(privateSum + ";")};
    const auto legacyPrivate = writeFunction(privateSpill, "ChunkTest", 12);
    require(legacyPrivate.functions.front().localReferences.at("private19") == "chunkFrame.private19",
            "Generic callers localized spills without an address-lifetime contract");
    privateSpill.localizePrivateNumericSpills = true;
    for (const bool zero : {false, true}) {
        privateSpill.zeroInitializeLocals = zero;
        const auto local = writeFunction(privateSpill, "ChunkTest", 12);
        require(local.functions.front().localReferences.at("private19") == "localFrame.private19" &&
                    local.frameDeclaration.find("struct localFrame_private_spill") != std::string::npos &&
                    local.frameDeclaration.find("chunkFrame_private_spill") == std::string::npos,
                "Single-part numeric declaration spills escaped into a shared frame");
        require(local.functions.front().definition.find(std::string("localFrame_private_spill localFrame") +
                    (zero ? "{};" : ";")) != std::string::npos,
                "Part-local aggregate lost the producer's initialization policy");
        require(local.functions.front().lines <= 12, "Part-local aggregate exceeded the line budget");
    }
    privateSpill.locals.push_back({"std::string", "text"});
    privateSpill.locals.push_back({"std::uint64_t", "explicitInit", "{7}"});
    privateSpill.body.push_back(Code::line("result += @text@.size() + @explicitInit@;"));
    const auto lifetimes = writeFunction(privateSpill, "ChunkTest", 12);
    require(lifetimes.functions.front().localReferences.at("text") == "chunkFrame.text" &&
                lifetimes.functions.front().localReferences.at("explicitInit") == "chunkFrame.explicitInit",
            "Nontrivial or explicit initialization moved to a part-local aggregate");
    function.localizePrivateNumericSpills = true;
    const auto repeatedLocals = writeFunction(function, "ChunkTest", 12);
    for (const auto& part : repeatedLocals.functions) {
        const auto values = part.localReferences.find("values");
        if (values != part.localReferences.end())
            require(values->second.starts_with("chunkFrame."), "Repeated loop storage was initialized per helper call");
        require(part.lines <= 12, "Repeated-loop frame accounting exceeded the line budget");
    }
}

void testModels() {
    Fixture fixture;
    const auto clock0 = fixture.input("clock0"), clock1 = fixture.input("clock1");
    const auto enable = fixture.input("enable"), i = fixture.input("i", 2), j = fixture.input("j", 3), data = fixture.input("data", 8);
    const auto q = fixture.state("q", 8), memory = fixture.state("memory", 64, {2, 4});
    auto signedType = Fixture::type(5); signedType.isSigned = true;
    const auto signedData = fixture.graph.createValue(fixture.graph.internSymbol("signed_data"), signedType);
    const auto signedMask = fixture.graph.createValue(fixture.graph.internSymbol("signed_mask"), signedType);
    fixture.graph.bindInputPort("signed_data", signedData); fixture.graph.bindInputPort("signed_mask", signedMask);
    const auto signedQ = fixture.state("signed_q", 5);
    ::wolvrix::lib::dialect::grh::setStateLogicalType(fixture.graph, signedQ, signedType);
    const auto latch = fixture.state("latch", 8); fixture.graph.setOpKind(latch, ::wolvrix::lib::dialect::grh::op::latch);
    const auto mask = fixture.constant(8, "8'h5a");
    const auto qRead = fixture.read(q);
    const auto sum = fixture.compute(::wolvrix::lib::dialect::grh::op::add, Fixture::type(8), {data, qRead});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, q, {enable, data, clock0});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWriteMaskPort, q, {enable, sum, mask, clock1});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, signedQ, {enable, signedData, clock0});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWriteMaskPort, signedQ, {enable, signedData, signedMask, clock1});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerFillPort, memory, {enable, sum, clock0});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort, memory, {enable, i, j, qRead, mask, clock1});
    const auto addressed = fixture.read(memory, {i, j});
    fixture.write(::wolvrix::lib::dialect::grh::op::latchWritePort, latch, {enable, addressed, mask});
    fixture.graph.bindOutputPort("q", qRead);
    fixture.graph.bindOutputPort("memory", fixture.read(memory));
    fixture.graph.bindOutputPort("latch", fixture.read(latch));
    fixture.graph.bindOutputPort("addressed", addressed);
    fixture.graph.bindOutputPort("partial", fixture.read(memory, {i}));
    fixture.graph.bindOutputPort("signed_q", fixture.read(signedQ));
    fixture.graph.bindOutputPort("single_leaf", fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(5, {1}), {signedData}));
    fixture.convert(); const auto reference = fixture.design.clone();
    run(fixture.design, "split-event-output", fixture.session);
    partitionEvent(fixture, {"-max-supernode-nodes=4"});
    std::vector<std::map<std::string, uint64_t>> inputs;
    for (unsigned step = 0; step < 48; ++step) inputs.push_back({{"clock0", step / 2 & 1}, {"clock1", step / 3 & 1},
        {"enable", step % 7 != 0}, {"i", step / 4 & 3}, {"j", step / 5 & 7}, {"data", step * 17 & 255},
        {"signed_data", step * 7 & 31}, {"signed_mask", step * 11 & 31}});
    std::ofstream make(artifact("Makefile")); make << ".PHONY: run\nrun:";
    std::vector<std::string> labels;
    for (const auto budget : {16, 48, 1024}) for (const auto tu : {4096, 1048576}) {
        const auto label = "phases-b" + std::to_string(budget) + "-tu" + std::to_string(tu);
        writeCase(fixture, reference, inputs, label, budget, tu); labels.push_back(label); make << ' ' << label;
        const auto generated = generatedCpp(artifact(label) / "model");
        require(!std::regex_search(generated, std::regex(R"(for \([^;\n]+;[^;\n]+ < 1;)")),
                "Scalar or indexed one-leaf model retained a single-iteration loop");
    }
    make << '\n';
    for (const auto& label : labels) make << ".PHONY: " << label << '\n' << label << ":\n\t$(MAKE) -C " << label << " -f run.mk run\n";
    // Missing/stale schedules and impossible options must leave no output.
    emit::GrhSimCpuStCpp emitter;
    ::wolvrix::lib::core::EmitOptions options; options.outputDir = artifact("invalid").string();
    std::filesystem::remove_all(*options.outputDir);
    require(!emitter.emit(fixture.design, options).success && !std::filesystem::exists(*options.outputDir), "Missing schedule wrote files");
    options.session = &fixture.session; options.attributes["max-function-lines"] = "4";
    require(!emitter.emit(fixture.design, options).success && !std::filesystem::exists(*options.outputDir), "Impossible budget wrote files");
    const auto failureParent = artifact("streaming-failure");
    std::filesystem::remove_all(failureParent);
    std::filesystem::create_directories(failureParent);
    options.outputDir = (failureParent / "model").string();
    options.attributes.clear(); options.maxOutputFileBytes = 1;
    require(!emitter.emit(fixture.design, options).success, "Artifact byte budget was ignored");
    require(std::filesystem::is_empty(failureParent), "Failed streaming emission left output or staging");
    options.maxOutputFileBytes = ::wolvrix::lib::core::EmitOptions{}.maxOutputFileBytes;
    require(emitter.emit(fixture.design, options).success, "Emission did not recover after staging cleanup");
    require(std::distance(std::filesystem::directory_iterator(failureParent), std::filesystem::directory_iterator{}) == 1,
            "Successful streaming emission left staging");
    require(!std::filesystem::exists(std::filesystem::path(*options.outputDir) / ".function-bodies"),
            "Private function spool was published");
    options.outputDir = artifact("invalid").string();
    options.attributes.clear(); fixture.graph.setMetadata("test.invalidates", true);
    require(!emitter.emit(fixture.design, options).success && !std::filesystem::exists(*options.outputDir), "Stale schedule wrote files");
}

void testMultipleComputePartitionActivation() {
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto clock0 = fixture.input("clock0"), clock1 = fixture.input("clock1");
    const auto enable = fixture.input("enable");
    const auto data0 = fixture.input("data0", 8), data1 = fixture.input("data1", 8);
    const auto source0 = fixture.state("source0", 8), source1 = fixture.state("source1", 8);
    const auto sink0a = fixture.state("sink0a", 8), sink0b = fixture.state("sink0b", 8);
    const auto sink1a = fixture.state("sink1a", 8), sink1b = fixture.state("sink1b", 8);
    const auto sum0 = fixture.compute(::wolvrix::lib::dialect::grh::op::add, Fixture::type(8), {fixture.read(source0), data0});
    const auto sum1 = fixture.compute(::wolvrix::lib::dialect::grh::op::add, Fixture::type(8), {fixture.read(source1), data1});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, source0, {enable, data0, clock0});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, source1, {enable, data1, clock1});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, sink0a, {enable, sum0, clock0});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, sink0b, {enable, sum0, clock0});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, sink1a, {enable, sum1, clock1});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, sink1b, {enable, sum1, clock1});
    graph.bindOutputPort("sum0", sum0); graph.bindOutputPort("sum1", sum1);
    fixture.convert(); fixture.split();
    partitionEvent(fixture, {"-max-supernode-nodes=1"});
    std::set<std::string> partitions;
    for (const auto op : graph.operations()) {
        const auto path = owner(graph, op);
        if (path.size() == 3 && path[0] == "compute") partitions.insert(path[1]);
    }
    if (partitions.size() < 2) {
        std::string detail = "Multi-branch activation fixture did not create multiple nonsink partitions (" +
            std::to_string(partitions.size()) + "):";
        for (const auto& partition : partitions) detail += " [" + partition + "]";
        detail += " all:";
        std::set<Owner> all;
        for (const auto op : graph.operations()) all.insert(owner(graph, op));
        for (const auto& path : all) { detail += " ["; for (const auto& item : path) detail += item + "/"; detail += "]"; }
        throw std::runtime_error(detail);
    }
    const std::string body = R"CPP(
for (unsigned epoch = 0; epoch < 3; ++epoch) {
    model.init(); model.enable = true; model.data0 = 3; model.data1 = 5; model.clock0 = false; model.clock1 = false;
    model.eval(); assert(model.sum0 == 3 && model.sum1 == 5);
    model.clock0 = true; model.eval(); assert(model.sum0 == 6 && model.sum1 == 5);
    model.clock0 = false; model.clock1 = true; model.eval(); assert(model.sum0 == 6 && model.sum1 == 10);
    model.clock1 = false; model.data0 = 7; model.data1 = 11; model.eval();
    assert(model.sum0 == 10 && model.sum1 == 16);
    model.clock0 = true; model.eval(); assert(model.sum0 == 14 && model.sum1 == 16);
    model.clock0 = false; model.clock1 = true; model.eval(); assert(model.sum0 == 14 && model.sum1 == 22);
}
)CPP";
    for (const auto budget : {16u, 1024u})
        manualCase(fixture, "multiple-nonsink-b" + std::to_string(budget), budget, "", body, false);
}

void testSameRoundComputePropagation() {
    namespace grh = wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto data = fixture.input("data", 8), clock = fixture.input("clock");
    const auto enable = fixture.input("enable");
    const auto first = fixture.compute(grh::add, Fixture::type(8), {data, data});
    const auto second = fixture.compute(grh::bitNot, Fixture::type(8), {first});
    const auto third = fixture.compute(grh::add, Fixture::type(8), {second, second});
    const auto state = fixture.state("saved", 8);
    const auto writer = fixture.write(grh::registerWritePort, state, {enable, third, clock});
    graph.bindOutputPort("result", fixture.read(state));
    fixture.convert();
    fixture.split();
    run(fixture.design, "activity-partition", fixture.session);

    // Exercise propagation independently of the partitioner's chain coarsening.
    std::vector<std::string> order;
    for (const auto value : {first, second, third}) {
        order.push_back("chain_" + std::to_string(order.size()));
        graph.setAttr(graph.valueDef(value), sim::kPartition, Owner{"compute", order.back(), "node"});
    }
    order.push_back("chain_writer");
    graph.setAttr(writer, sim::kPartition, Owner{"compute", order.back(), "writer"});
    setTestComputeOrder(fixture, std::move(order));
    run(fixture.design, "split-compute-nba", fixture.session);

    const std::string body = R"CPP(
model.init();
const auto steps = [&](unsigned data, bool clock, unsigned rounds, unsigned partitions, unsigned result) {
    const auto before = model.perf_counters();
    model.data = data;
    model.clock = clock;
    model.eval();
    const auto after = model.perf_counters();
    assert(after.totalRoundCount - before.totalRoundCount == rounds);
    assert(after.computeBatchExecCount - before.computeBatchExecCount == partitions);
    assert(model.result == result);
};
model.enable = true;
steps(7, false, 1, 3, 0);
steps(19, false, 1, 3, 0);
steps(19, false, 1, 0, 0);
steps(11, true, 2, 4, 210);
steps(23, false, 1, 3, 210);
steps(23, true, 2, 1, 162);
steps(23, false, 1, 0, 162);
steps(23, true, 1, 0, 162);
)CPP";
    manualCase(fixture, "same-round-compute-propagation", 16, "", body, false);
    manualCase(fixture, "same-round-compute-propagation-no-inline", 16, "", body, false,
               {{"inline-supernodes", "off"}});
    manualCase(fixture, "same-round-compute-propagation-sparse", 64, "", body, false,
               {{"inline-supernodes", "off"}, {"sparse-compute-bytes", "0"}});
}

void testComputePendingWordGuard(bool shared = false) {
    namespace grh = wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto data = fixture.input("data", 8), clock = fixture.input("clock");
    const auto idle = fixture.input("idle", 8), enable = fixture.input("enable");
    std::vector<::wolvrix::lib::core::ValueId> values;
    const auto first = values.emplace_back(fixture.compute(grh::add, Fixture::type(8), {data, data}));
    for (unsigned i = 1; i < (shared ? 62u : 63u); ++i) {
        const auto value = values.emplace_back(fixture.compute(grh::bitNot, Fixture::type(8), {idle}));
        const auto symbol = graph.internSymbol("idle_value_" + std::to_string(i));
        graph.setValueSymbol(value, symbol);
        graph.addDeclaredSymbol(symbol);
    }
    const auto middle = values.emplace_back(fixture.compute(grh::bitNot, Fixture::type(8), {first}));
    const auto last = values.emplace_back(fixture.compute(grh::bitNot, Fixture::type(8), {middle}));
    const auto state = fixture.state("saved", 8);
    const auto writer = fixture.write(grh::registerWritePort, state, {enable, last, clock});
    graph.bindOutputPort("result", fixture.read(state));
    std::vector<::wolvrix::lib::core::ValueId> sharedFillers;
    if (shared)
        for (unsigned i = 0; i < 8; ++i) {
            const auto value = sharedFillers.emplace_back(fixture.compute(grh::bitNot, Fixture::type(8), {idle}));
            const auto symbol = graph.internSymbol("shared_idle_value_" + std::to_string(i));
            graph.setValueSymbol(value, symbol);
            graph.addDeclaredSymbol(symbol);
        }
    run(fixture.design, "grh-to-grhsim", fixture.session);
    fixture.split();
    run(fixture.design, "activity-partition", fixture.session);
    std::vector<std::string> order;
    for (const auto value : values) {
        order.push_back("guard_" + std::to_string(order.size()));
        graph.setAttr(graph.valueDef(value), sim::kPartition, Owner{"compute", order.back(), "node"});
    }
    if (shared) {
        order.push_back("guard_writer");
        graph.setAttr(writer, sim::kPartition, Owner{"compute", order.back(), "writer"});
        for (const auto value : sharedFillers) {
            const auto i = order.size();
            order.push_back("shared_idle_" + std::to_string(i));
            graph.setAttr(graph.valueDef(value), sim::kPartition, Owner{"compute", order.back(), "node"});
        }
    } else {
        graph.setAttr(writer, sim::kPartition, Owner{"compute", order.back(), "writer"});
    }
    setTestComputeOrder(fixture, std::move(order));
    run(fixture.design, "split-compute-nba", fixture.session);

    const std::string label = "compute-pending-word-guard";
    const std::string body = R"CPP(
model.init();
model.eval();
const auto before = model.perf_counters();
model.data = 17;
model.clock = model.enable = true;
model.eval();
const auto after = model.perf_counters();
assert(model.result == 34);
assert(after.totalRoundCount - before.totalRoundCount == 2);
assert(after.computeBatchExecCount - before.computeBatchExecCount == expectedPartitions);
model.eval();
assert(model.perf_counters().computeBatchExecCount == after.computeBatchExecCount);
)CPP";
    if (shared) {
        const auto sharedLabel = "compute-pending-word-guard-shared";
        const auto sharedBody = body + R"CPP(
model.data = 29;
model.clock = false;
model.eval();
assert(model.result == 34);
const auto blocked = model.perf_counters();
model.eval();
assert(model.perf_counters().computeBatchExecCount == blocked.computeBatchExecCount);
model.clock = true;
model.eval();
assert(model.result == 58);
assert(model.perf_counters().totalRoundCount - blocked.totalRoundCount == 3);
)CPP";
        const std::string support = "static constexpr unsigned expectedPartitions = 4;";
        manualCase(fixture, "compute-pending-word-guard-shared-control", 1024, support, sharedBody, false,
                   {{"inline-supernodes", "off"}});
        manualCase(fixture, sharedLabel, 1024, support, sharedBody, false,
                   {{"inline-supernodes", "off"}, {"shared-compute-bytes", "all"}});
        const auto sharedCpp = generatedCpp(artifact(sharedLabel) / "model");
        require(sharedCpp.find("dispatch_compute_byte(7, compute_active_flags_7, nullptr);") != std::string::npos &&
                    sharedCpp.find("dispatch_compute_byte(8, compute_active_flags_8, needs_next_round);") != std::string::npos &&
                    sharedCpp.find("dispatch_compute_byte(9,") == std::string::npos,
                "Shared dispatch needs a full byte and must pass the round flag to writers");
        return;
    }
    const std::string support = "static constexpr unsigned expectedPartitions = 3;";
    manualCase(fixture, label, 16, support, body, false, {{"inline-supernodes", "off"}});
    manualCase(fixture, "compute-pending-word-guard-inline", 256, support, body, false);
    const std::string segmentedLabel = "compute-pending-word-guard-segmented";
    manualCase(fixture, segmentedLabel, 16, support, body, false,
               {{"inline-compute-segment-bytes", "1"}});
    const auto segmentedCpp = generatedCpp(artifact(segmentedLabel) / "model");
    require(segmentedCpp.find("    compute_active_batch_0();\n    compute_active_batch_1();") != std::string::npos &&
                !std::regex_search(segmentedCpp, std::regex(R"(compute_active_batch_[0-9]+_chunk)")),
            "Byte-sized Compute segments must run in order without line-based splitting");
    const std::string guardedSegmentLabel = "compute-pending-word-guard-inline-segment";
    manualCase(fixture, guardedSegmentLabel, 16, support, body, false,
               {{"inline-compute-segment-bytes", "1048576"}, {"guard-inline-compute-words", "on"}});
    const auto guardedSegmentCpp = generatedCpp(artifact(guardedSegmentLabel) / "model");
    const auto guardedSegmentStats = readFile(artifact(guardedSegmentLabel) / "model" / "activation-stats.json");
    const auto trailingGuard = "    if ((compute_partition_pending_bits[8] & ~compute_blocked_byte(8))) {";
    require(guardedSegmentCpp.find("if (compute_pending_word(0))") != std::string::npos &&
                guardedSegmentCpp.find("if (compute_pending_word(8))") == std::string::npos &&
                guardedSegmentCpp.find(trailingGuard) != std::string::npos &&
                guardedSegmentStats.find("\"guarded_inline_compute_words\": 1") != std::string::npos,
            "An inline segment must guard a full group and dispatch a trailing byte directly");
    const std::string guardedSplitLabel = "compute-pending-word-guard-inline-split";
    manualCase(fixture, guardedSplitLabel, 16, support, body, false,
               {{"inline-compute-segment-bytes", "1"}, {"guard-inline-compute-words", "on"}});
    const auto guardedSplitCpp = generatedCpp(artifact(guardedSplitLabel) / "model");
    require(guardedSplitCpp.find("    compute_active_batch_0();\n    compute_active_batch_1();") != std::string::npos &&
                guardedSplitCpp.find("compute_pending_word(") == std::string::npos &&
                guardedSplitCpp.find(trailingGuard) != std::string::npos,
            "Wide guards must never span the boundary between inline Compute segments");
    for (const auto budget : {47u, 1024u}) {
        const auto sparseLabel = "compute-pending-word-guard-sparse-b" + std::to_string(budget);
        manualCase(fixture, sparseLabel, budget, support, body, false,
                   {{"inline-supernodes", "off"}, {"sparse-compute-bytes", "0-8"}});
        const auto sparseCpp = generatedCpp(artifact(sparseLabel) / "model");
        require(sparseCpp.find("default: __builtin_unreachable();") != std::string::npos,
                "Selected full pending bytes must use sparse dispatch");
    }
    const auto cpp = generatedCpp(artifact(label) / "model");
    require(cpp.find("if (compute_pending_word(0))") != std::string::npos &&
                cpp.find("if (compute_pending_word(8))") == std::string::npos,
            "The wide guard must only read complete pending words");
}

void testComputeBatchGuard() {
    namespace grh = wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto data = fixture.input("data", 8), idle = fixture.input("idle", 8);
    const auto clock = fixture.input("clock"), enable = fixture.input("enable");
    const auto first = fixture.compute(grh::add, Fixture::type(8), {data, data});
    std::vector<::wolvrix::lib::core::ValueId> values{first};
    for (std::size_t i = 1; i < 384; ++i) {
        const auto input = i == 192 ? first : idle;
        const auto value = values.emplace_back(fixture.compute(grh::bitNot, Fixture::type(8), {input}));
        const auto symbol = graph.internSymbol("batch_value_" + std::to_string(i));
        graph.setValueSymbol(value, symbol);
        graph.addDeclaredSymbol(symbol);
    }
    const auto state = fixture.state("saved", 8);
    const auto writer = fixture.write(grh::registerWritePort, state, {enable, values[192], clock});
    graph.bindOutputPort("result", fixture.read(state));
    fixture.convert();
    fixture.split();
    run(fixture.design, "activity-partition", fixture.session);
    std::vector<std::string> order;
    for (const auto value : values) {
        order.push_back("batch_" + std::to_string(order.size()));
        graph.setAttr(graph.valueDef(value), sim::kPartition, Owner{"compute", order.back(), "node"});
    }
    graph.setAttr(writer, sim::kPartition, Owner{"compute", order[192], "writer"});
    setTestComputeOrder(fixture, std::move(order));
    run(fixture.design, "split-compute-nba", fixture.session);

    const std::string body = R"CPP(
model.init();
model.eval();
const auto before = model.perf_counters();
model.data = 17;
model.enable = model.clock = true;
model.eval();
const auto after = model.perf_counters();
assert(model.result == 221);
assert(after.totalRoundCount - before.totalRoundCount == 2);
assert(after.computeBatchExecCount - before.computeBatchExecCount == 2);
model.eval();
assert(model.perf_counters().computeBatchExecCount == after.computeBatchExecCount);
)CPP";
    const std::string label = "compute-batch-guard";
    manualCase(fixture, label, 1024, "", body, false,
               {{"inline-supernodes", "off"}, {"guard-compute-batches", "on"}});
    const auto cpp = generatedCpp(artifact(label) / "model");
    require(cpp.find("if (compute_pending_word(24) | compute_pending_word(32) | compute_pending_word(40))") !=
                std::string::npos,
            "The dispatcher must test the second full batch before calling it");
}

void testComputePendingAfterDpiException() {
    namespace grh = wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto data = fixture.input("data", 8), clock = fixture.input("clock");
    const auto enable = fixture.input("enable"), idle = fixture.input("idle", 8);
    const auto imported = graph.createOperation(grh::dpicImport, graph.internSymbol("throw_from_compute"));
    graph.setAttr(imported, "argsName", std::vector<std::string>{"data"});
    graph.setAttr(imported, "argsDirection", std::vector<std::string>{"input"});
    graph.setAttr(imported, "argsWidth", std::vector<int64_t>{8});
    graph.setAttr(imported, "argsSigned", std::vector<bool>{false});
    graph.setAttr(imported, "hasReturn", false);
    const auto call = graph.createOperation(grh::dpicCall);
    graph.setAttr(call, "targetImportSymbol", std::string("throw_from_compute"));
    graph.addOperand(call, enable);
    graph.addOperand(call, data);
    const auto first = fixture.compute(grh::add, Fixture::type(8), {data, data});
    const auto second = fixture.compute(grh::bitNot, Fixture::type(8), {first});
    const auto state = fixture.state("saved", 8);
    const auto writer = fixture.write(grh::registerWritePort, state, {enable, second, clock});
    graph.bindOutputPort("result", fixture.read(state));
    std::vector<::wolvrix::lib::core::ValueId> fillers;
    for (unsigned i = 0; i < 5; ++i) {
        const auto value = fillers.emplace_back(fixture.compute(grh::bitNot, Fixture::type(8), {idle}));
        const auto symbol = graph.internSymbol("callback_padding_value_" + std::to_string(i));
        graph.setValueSymbol(value, symbol);
        graph.addDeclaredSymbol(symbol);
    }
    fixture.convert();
    fixture.split();
    run(fixture.design, "activity-partition", fixture.session);
    graph.setAttr(call, sim::kPartition, Owner{"compute", "callback", "effect"});
    const auto fire = graph.valueDef(graph.opOperands(call).front());
    if (owner(graph, fire).front() == "compute")
        graph.setAttr(fire, sim::kPartition, Owner{"compute", "callback", "node"});
    graph.setAttr(graph.valueDef(first), sim::kPartition, Owner{"compute", "first", "node"});
    graph.setAttr(graph.valueDef(second), sim::kPartition, Owner{"compute", "second", "node"});
    graph.setAttr(writer, sim::kPartition, Owner{"compute", "second", "writer"});
    std::vector<std::string> order{"callback", "first", "second"};
    for (const auto filler : fillers) {
        order.push_back("callback_padding_" + std::to_string(order.size()));
        graph.setAttr(graph.valueDef(filler), sim::kPartition, Owner{"compute", order.back(), "node"});
    }
    setTestComputeOrder(fixture, std::move(order));
    run(fixture.design, "split-compute-nba", fixture.session);

    const std::string support = R"CPP(
struct CallbackError {};
static unsigned calls;
static GrhSIM_top* activeModel;
extern "C" void throw_from_compute(std::uint8_t data) {
    ++calls;
    if (data == 17) throw CallbackError{};
    if (data == 23) {
        activeModel->clock = true;
        activeModel->eval();
        assert(activeModel->result == 209);
    }
}
)CPP";
    const std::string body = R"CPP(
model.init();
activeModel = &model;
model.enable = true;
model.eval();
assert(calls == 1 && model.result == 0);
const auto before = model.perf_counters().computeBatchExecCount;
model.data = 17;
model.idle = 1;
try {
    model.eval();
    assert(false);
} catch (const CallbackError&) {
}
assert(calls == 2);
assert(model.perf_counters().computeBatchExecCount == before);
// Resume the producer and the five padding nodes with the writer still blocked.
model.eval();
assert(calls == 2 && model.result == 0);
const auto resumed = model.perf_counters().computeBatchExecCount;
assert(resumed - before == 6);
model.eval();
assert(model.perf_counters().computeBatchExecCount == resumed);
model.clock = true;
model.eval();
assert(calls == 2 && model.result == 221);
assert(model.perf_counters().computeBatchExecCount - resumed == 1);

model.clock = false;
model.eval();
const auto beforeReentry = model.perf_counters().computeBatchExecCount;
model.data = 23;
model.eval();
assert(calls == 3 && model.result == 209);
assert(model.perf_counters().computeBatchExecCount - beforeReentry == 3);
)CPP";
    manualCase(fixture, "compute-pending-after-dpi-exception", 16, support, body, false);
    manualCase(fixture, "compute-pending-after-dpi-exception-segmented", 16, support, body, false,
               {{"inline-compute-segment-bytes", "1"}});
    manualCase(fixture, "compute-pending-after-dpi-exception-no-inline", 16, support, body, false,
               {{"inline-supernodes", "off"}});
    const std::string sparseLabel = "compute-pending-after-dpi-exception-sparse";
    manualCase(fixture, sparseLabel, 64, support, body, false,
               {{"inline-supernodes", "off"}, {"sparse-compute-bytes", "all"}});
    const auto cpp = generatedCpp(artifact(sparseLabel) / "model");
    require(cpp.find("switch (bit)") == std::string::npos &&
                cpp.find("if (compute_partition_pending_bits[0] & UINT8_C(2))") != std::string::npos &&
                cpp.find("compute_partition_pending_bits[0] &= static_cast<std::uint8_t>(~UINT8_C(2));") != std::string::npos,
            "A pending byte with a DPI callback must retain per-bit dispatch");
    const auto sharedLabel = "compute-pending-after-dpi-exception-shared";
    manualCase(fixture, sharedLabel, 64, support, body, false,
               {{"inline-supernodes", "off"}, {"shared-compute-bytes", "all"}});
    const auto sharedCpp = generatedCpp(artifact(sharedLabel) / "model");
    require(sharedCpp.find("dispatch_compute_byte(") == std::string::npos &&
                sharedCpp.find("compute_partition_pending_bits[0] &= static_cast<std::uint8_t>(~UINT8_C(2));") != std::string::npos,
            "A pending byte with a DPI callback must preserve the unvisited bits");
    const std::regex pendingCall(R"(\bdispatch_pending_compute_byte\([0-9]+,)");
    for (const auto* gateActivity : {"on", "off"}) {
        const bool useSharedPending = std::string_view(gateActivity) == "on";
        const auto label = useSharedPending ? "compute-pending-after-dpi-exception-shared-pending" :
                                             "compute-pending-after-dpi-exception-shared-pending-gates-off";
        manualCase(fixture, label, 64, support, body, false,
                   {{"inline-supernodes", "off"}, {"shared-pending-compute-bytes", "all"},
                    {"event-gate-activity-words", gateActivity}});
        const auto pendingCpp = generatedCpp(artifact(label) / "model");
        require(std::regex_search(pendingCpp, pendingCall) == useSharedPending,
                "Shared pending dispatch must match the event gate activity mode");
        if (!useSharedPending)
            require(pendingCpp.find("compute_partition_pending_bits[0] &= static_cast<std::uint8_t>(~UINT8_C(2));") !=
                        std::string::npos,
                    "Per-bit dispatch must consume the producer bit before invoking it");
    }
}

void testEvalPortLifetime() {
    namespace grh = wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto data = fixture.input("data", 8), clock = fixture.input("clock");
    const auto one = fixture.constant(1, "1'b1");
    const auto triggered = fixture.state("triggered", 1);
    fixture.write(grh::registerWritePort, triggered, {one, one, clock});
    const auto derivedClock = fixture.read(triggered);

    const auto import = graph.createOperation(grh::dpicImport, graph.internSymbol("capture_port_lifetime"));
    graph.setAttr(import, "argsName", std::vector<std::string>{"data"});
    graph.setAttr(import, "argsDirection", std::vector<std::string>{"input"});
    graph.setAttr(import, "argsWidth", std::vector<int64_t>{8});
    graph.setAttr(import, "argsSigned", std::vector<bool>{false});
    graph.setAttr(import, "hasReturn", false);
    const auto call = graph.createOperation(grh::dpicCall);
    graph.setAttr(call, "targetImportSymbol", std::string("capture_port_lifetime"));
    graph.setAttr(call, "eventEdge", std::vector<std::string>{"posedge", "posedge"});
    for (const auto operand : {one, data, clock, derivedClock}) graph.addOperand(call, operand);
    graph.bindOutputPort("result", fixture.compute(grh::bitNot, Fixture::type(8), {data}));

    fixture.convert();
    fixture.split();
    partitionEvent(fixture);
    const std::string support = R"CPP(
static GrhSIM_top* activeModel;
static unsigned calls;
extern "C" void capture_port_lifetime(std::uint8_t data) {
    assert(data == 7);
    assert(activeModel->result == 252);
    ++calls;
    activeModel->data = 99;
}
)CPP";
    manualCase(fixture, "eval-port-lifetime", 16, support, R"CPP(
activeModel = &model;
model.init();
model.data = 3;
model.eval();
assert(calls == 0 && model.result == 252);
model.data = 7;
model.clock = true;
const auto before = model.perf_counters();
model.eval();
const auto after = model.perf_counters();
assert(after.totalRoundCount - before.totalRoundCount == 2);
assert(calls == 2 && model.data == 99 && model.result == 248);
model.eval();
assert(calls == 2 && model.result == 156);
)CPP", false);
}

void testChunkExecution() {
    Fixture fixture;
    fixture.graph.bindOutputPort("one", fixture.constant(1, "1'b1"));
    fixture.convert(); fixture.split();
    partitionEvent(fixture);
    Function function{"run", "unsigned stop", "std::uint64_t"};
    function.locals = {{"unsigned", "stop", "{}", true}, {"std::size_t", "i"}, {"std::uint64_t", "sum"},
                       {"unsigned", "calls"}, {"std::array<std::uint64_t,17>", "values"}};
    std::vector<Code> inner;
    inner.push_back(Code::line("@sum@ += @i@;"));
    inner.push_back(Code::block("if (@i@ == @stop@)", {Code::line("return @sum@;", true)}));
    for (unsigned i = 0; i < 40; ++i) inner.push_back(Code::line("@values@[@i@] += " + std::to_string(i) + ";"));
    inner.push_back(Code::line("++@calls@;"));
    inner.push_back(Code::line("record = @calls@;"));
    inner.push_back(Code::line("last = @values@[@i@];"));
    function.body = {Code::block("for (@i@ = 0; @i@ < @values@.size(); ++@i@)", std::move(inner)),
                     Code::line("return @sum@;", true)};
    function.localizePrivateNumericSpills = true;
    for (const auto budget : {16, 1024}) {
        const auto written = writeFunction(function, "ChunkTest", budget);
        std::string support = "class ChunkTest { public: unsigned record=0; std::uint64_t last=0;\n" + written.frameDeclaration;
        for (const auto& part : written.functions) support += part.declaration;
        support += "};\n";
        for (const auto& part : written.functions) support += part.definition;
        manualCase(fixture, "chunk-control-b" + std::to_string(budget), budget, support,
            "for (unsigned stop=0; stop<20; ++stop) { ChunkTest test; const auto result=test.run(stop); "
            "const auto n=std::min(stop,16u); assert(result==n*(n+1)/2); "
            "assert(test.record==std::min(stop,17u)); if(stop) assert(test.last==780); }");
    }
    // A single guarded statement can fit while its private declarations do
    // not. Repeated helper extraction must terminate and preserve initializers.
    Function declarations{"run"};
    declarations.localizePrivateNumericSpills = true;
    std::string expression;
    for (unsigned i = 0; i < 20; ++i) {
        const auto name = "x" + std::to_string(i);
        declarations.locals.push_back({"std::uint64_t", name, "{" + std::to_string(i + 1) + "}"});
        expression += (expression.empty() ? "" : " + ") + std::string("@") + name + "@";
    }
    declarations.body = {Code::block("if (result == 0)", {Code::line("result = " + expression + ";")})};
    for (const auto budget : {12, 1024}) {
        const auto written = writeFunction(declarations, "ChunkTest", budget);
        std::string support = "class ChunkTest { public: std::uint64_t result=0;\n" + written.frameDeclaration;
        for (const auto& part : written.functions) {
            require(part.lines <= std::size_t(budget), "Declaration spill exceeded actual line budget");
            support += part.declaration;
        }
        if (budget == 12) require(written.frameDeclaration.find("x19") != std::string::npos,
                                 "Indivisible statement did not spill private locals");
        support += "};\n";
        for (const auto& part : written.functions) support += part.definition;
        manualCase(fixture, "chunk-declarations-b" + std::to_string(budget), budget, support,
                   "ChunkTest test; test.run(); assert(test.result == 210); test.run(); assert(test.result == 210);");
    }
    // Independent guarded payloads force private declarations after splitting.
    // Each helper must reinitialize its numeric aggregate on the next run.
    Function localSpills{"run", "unsigned parity"};
    localSpills.parameters = "unsigned parity";
    localSpills.locals.push_back({"unsigned", "parity", "{}", true});
    localSpills.localizePrivateNumericSpills = true;
    for (unsigned group = 0; group < 8; ++group) {
        std::string value;
        for (unsigned i = 0; i < 18; ++i) {
            const auto name = "local" + std::to_string(group) + "_" + std::to_string(i);
            localSpills.locals.push_back({"std::uint64_t", name});
            value += (i ? " + @" : "@") + name + "@";
        }
        const auto array = "array" + std::to_string(group);
        localSpills.locals.push_back({"std::array<std::array<std::uint64_t,2>,2>", array});
        localSpills.body.push_back(Code::block("if (@parity@ == " + std::to_string(group % 2) + ")", {
            Code::line("++@local" + std::to_string(group) + "_0@;"),
            Code::line("++@" + array + "@[1][1];"),
            Code::line("result += " + value + " + @" + array + "@[1][1];")
        }));
    }
    for (const auto budget : {24, 1024}) {
        const auto written = writeFunction(localSpills, "ChunkTest", budget);
        std::string support = "class ChunkTest { public: std::uint64_t result=0;\n" + written.frameDeclaration;
        bool sawLocal = false;
        for (const auto& part : written.functions) {
            require(part.lines <= std::size_t(budget), "Part-local spill execution exceeded the line budget");
            sawLocal |= part.definition.find("localFrame_") != std::string::npos;
            support += part.declaration;
        }
        if (budget == 24) require(sawLocal, "Guarded payload fixture did not exercise private aggregate spills");
        support += "};\n";
        for (const auto& part : written.functions) support += part.definition;
        manualCase(fixture, "chunk-private-numeric-b" + std::to_string(budget), budget, support,
                   "ChunkTest test; for(unsigned epoch=0; epoch<3; ++epoch) { test.run(0); test.run(1); "
                   "assert(test.result==16*(epoch+1)); }");
    }
    // Inline phases contain many independently oversized guarded scopes.
    // Splitting them together must preserve each initializer and early return.
    Function scopes{"run", "unsigned parity, unsigned stop", "std::uint64_t"};
    scopes.locals = {{"unsigned", "parity", "{}", true}, {"unsigned", "stop", "{}", true},
                     {"std::uint64_t", "sum", "{5}"}};
    for (unsigned group = 0; group < 128; ++group) {
        const auto name = "value" + std::to_string(group);
        scopes.locals.push_back({"std::uint64_t", name, "{" + std::to_string(group + 1) + "}"});
        std::vector<Code> body;
        if (group == 64) body.push_back(Code::block("if (@stop@ == 64)",
                                                   {Code::line("return @sum@;", true)}));
        for (unsigned step = 0; step < 96; ++step) {
            body.push_back(Code::line("@sum@ += @" + name + "@;"));
            body.push_back(Code::line("++@" + name + "@;"));
        }
        scopes.body.push_back(Code::block("if (@parity@ == " + std::to_string(group % 2) + ")", std::move(body)));
    }
    scopes.body.push_back(Code::line("return @sum@;", true));
    for (const auto budget : {64, 1024}) {
        const auto written = writeFunction(scopes, "ChunkTest", budget);
        std::string support = "class ChunkTest { public:\n" + written.frameDeclaration;
        for (const auto& part : written.functions) {
            require(part.lines <= std::size_t(budget), "Guarded scopes exceeded actual line budget");
            support += part.declaration;
        }
        support += "};\n";
        for (const auto& part : written.functions) support += part.definition;
        manualCase(fixture, "chunk-many-scopes-b" + std::to_string(budget), budget, support, R"CPP(
ChunkTest test;
for (unsigned parity = 0; parity < 2; ++parity) for (unsigned stop = 0; stop <= 128; ++stop) {
    std::uint64_t expected = 5;
    for (unsigned group = parity; group < 128; group += 2) {
        if (group == 64 && stop == 64) break;
        expected += 96 * (group + 1) + 95 * 96 / 2;
    }
    assert(test.run(parity, stop) == expected);
}
)CPP");
    }
}

void testReadableFunctionWriter() {
    const std::string unsafe = "original @ghost@ */ INJECTED /* \n\r\t\\";
    Function plain{"readable_chunks"};
    plain.locals = {{"unsigned", "sum"}};
    for (unsigned i = 0; i < 80; ++i)
        plain.body.push_back(Code::line("@sum@ += " + std::to_string(i) + ";"));
    plain.body.push_back(Code::line("result = @sum@;"));
    Function annotated = plain;
    annotated.comment = unsafe; annotated.locals[0].comment = unsafe;
    for (std::size_t i = 0; i < annotated.body.size(); ++i) {
        annotated.body[i] = Code::commented(std::move(annotated.body[i]), unsafe);
        annotated.body[i].sourceOperation = "o" + std::to_string(i + 1);
    }
    for (const auto budget : {16u, 1024u}) {
        const auto before = writeFunction(plain, "ChunkTest", budget);
        const auto after = writeFunction(annotated, "ChunkTest", budget);
        require(before.functions.size() == after.functions.size(), "Comments changed function splitting");
        std::set<std::string> operations;
        for (std::size_t i = 0; i < after.functions.size(); ++i) {
            const auto& part = after.functions[i];
            require(part.name == before.functions[i].name && part.lines == before.functions[i].lines &&
                    part.localReferences == before.functions[i].localReferences,
                    "Comments changed the budget, local liveness or physical references");
            require(part.lines <= budget && part.definition.find("@ghost@") == std::string::npos &&
                    part.definition.find("*/ INJECTED /*") == std::string::npos &&
                    part.definition.find("\\\n") == std::string::npos &&
                    part.definition.find('\r') == std::string::npos,
                    "Source documentation escaped a comment or affected preprocessing");
            operations.insert(part.operations.begin(), part.operations.end());
        }
        for (std::size_t i = 0; i < annotated.body.size(); ++i)
            require(operations.contains("o" + std::to_string(i + 1)), "Chunk mapping lost a source operation");
    }
    Function frame{"readable_frame"};
    std::string expression = "result = ";
    for (unsigned i = 0; i < 1100; ++i) {
        const auto name = "module_payload_" + std::to_string(i);
        frame.locals.push_back({"unsigned", name});
        expression += (i ? " + @" : "@") + name + "@";
    }
    frame.body = {Code::line(expression + ";")};
    for (const auto budget : {16u, 1024u}) {
        const auto written = writeFunction(frame, "ChunkTest", budget);
        require(written.frameDeclaration.find("unsigned module_payload_1099;") != std::string::npos,
                "Large frame did not retain logical field names");
        require(written.functions.front().localReferences.at("module_payload_1099") == "chunkFrame.module_payload_1099",
                "Frame map does not describe the emitted physical reference");
    }
    Function parameter{"shared_parameter"};
    parameter.parameters = "unsigned input";
    parameter.locals = {{"unsigned", "input", "{}", true}};
    std::vector<Code> repeated;
    for (unsigned i = 0; i < 40; ++i) repeated.push_back(Code::line("result += @input@;"));
    parameter.body = {Code::block("if (true)", std::move(repeated))};
    const auto shared = writeFunction(parameter, "ChunkTest", 16);
    require(shared.functions.size() > 1 &&
            shared.functions.front().localReferences.at("input") == "chunkFrame.input",
            "Root parameter-to-frame assignment is absent from the local reference map");
    require(std::any_of(shared.functions.begin() + 1, shared.functions.end(), [&](const auto& part) {
        const auto found = part.localReferences.find("input");
        return found != part.localReferences.end() && found->second == "chunkFrame.input";
    }), "Extracted helper lost its shared parameter reference");
    // Return control is synthesized after the caller's locals are collected.
    // Its map must follow the actual root/helper rendering, including helpers
    // which use only a return check and helpers with no return control at all.
    for (const bool returnsValue : {false, true}) {
        Function control{"mapped_return_control", "bool stop", returnsValue ? "std::uint64_t" : "void"};
        control.locals = {{"bool", "stop", "{}", true}, {"std::uint64_t", "sum", "{5}"}};
        std::vector<Code> early, ordinary;
        for (unsigned i = 0; i < 40; ++i) {
            early.push_back(Code::line("++@sum@;"));
            ordinary.push_back(Code::line("@sum@ += 2;"));
        }
        const auto terminal = returnsValue ? "return @sum@;" : "return;";
        early.push_back(Code::block("if (@sum@ > 10)", {Code::line(terminal, true)}));
        control.body = {Code::block("if (@stop@)", std::move(early)),
                        Code::block("if (true)", std::move(ordinary)), Code::line(terminal, true)};
        const auto written = writeFunction(control, "ChunkTest", 16);
        require(written.functions.size() > 2 &&
                written.functions.front().localReferences.contains("chunk_returned") &&
                written.functions.front().localReferences.contains("chunk_result") == returnsValue,
                "Root return check omitted its physical control references");
        bool terminalHelper = false, ordinaryHelper = false;
        for (std::size_t i = 0; i < written.functions.size(); ++i) {
            const auto& part = written.functions[i];
            require(part.localReferences.size() == part.localTypes.size(),
                    "A mapped writer local omitted its type");
            for (const auto& [name, reference] : part.localReferences) {
                require(part.localTypes.contains(name) && !part.localTypes.at(name).empty(),
                        "A physical local reference omitted its type");
            }
            for (const auto name : {"chunk_returned", "chunk_result"}) {
                const auto reference = std::string("chunkFrame.") + name;
                const bool emitted = part.definition.find(reference) != std::string::npos;
                require(part.localReferences.contains(name) == emitted,
                        "Return control map disagrees with an actual emitted reference");
                if (emitted) {
                    require(part.localReferences.at(name) == reference &&
                            part.localTypes.at(name) == (std::string_view(name) == "chunk_returned" ? "bool" : "std::uint64_t"),
                            "Return control map has an incorrect physical reference or type");
                }
            }
            if (i && part.definition.find("chunkFrame.chunk_returned = true;") != std::string::npos) {
                terminalHelper = true;
                require(part.localReferences.contains("chunk_returned") &&
                        part.localReferences.contains("chunk_result") == returnsValue,
                        "Extracted terminal helper omitted its return control");
            }
            if (i && !part.localReferences.contains("chunk_returned")) ordinaryHelper = true;
            if (!returnsValue) require(!part.localReferences.contains("chunk_result"),
                                       "Void function exported nonexistent result storage");
        }
        require(terminalHelper && ordinaryHelper, "Control mapping fixture did not exercise both helper paths");
    }
}

void testReadableEmission() {
    Fixture fixture; auto& graph = fixture.graph;
    const auto clock = fixture.input("clock"), enable = fixture.input("enable");
    const auto data = fixture.input("data", 8);
    const auto first = fixture.state("tile$pipe-a", 8), second = fixture.state("tile$pipe$a", 8);
    const auto keyword = fixture.state("class", 8);
    const auto unicode = fixture.state("top$\xc3\xa9tage$payload", 8);
    const std::string longPath = "top$" + std::string(300, 'a') + "$decode$" + std::string(180, 'b');
    const auto distant = fixture.state("distant_state", 8);
    graph.setAttr(distant, "originModules", std::vector<std::string>{longPath});
    for (const auto state : {first, second, distant, keyword, unicode})
        fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, state, {enable, data, clock});
    const auto sum = fixture.compute(::wolvrix::lib::dialect::grh::op::add, Fixture::type(8), {fixture.read(first), data});
    const auto sumOp = graph.valueDef(sum);
    graph.setAttr(sumOp, "originModules", std::vector<std::string>{"top$core0$alu", "top$core1$alu"});
    ::wolvrix::lib::core::SrcLoc location; location.file = "rtl/original @ghost@ */ INJECTED /* \n\r\t\\";
    location.line = 37; location.column = 9; location.origin = "rtl";
    graph.setOpSrcLoc(sumOp, location);
    graph.setValueSymbol(sum, graph.internSymbol("top$execute$sum"));
    graph.addDeclaredSymbol(graph.valueSymbol(sum));
    const auto missing = fixture.compute(::wolvrix::lib::dialect::grh::op::bitXor, Fixture::type(8), {fixture.read(second), data});
    const auto missingOp = graph.valueDef(missing);
    graph.bindOutputPort("sum", sum); graph.bindOutputPort("missing", missing);
    graph.bindOutputPort("distant", fixture.read(distant));
    run(fixture.design, "grh-to-grhsim", fixture.session); fixture.split(); partitionEvent(fixture);
    const auto checkpoint = json(fixture.design);
    const auto stamp = ::wolvrix::lib::core::DesignStamp::capture(graph);
    const std::string body = R"CPP(
for (unsigned epoch = 0; epoch < 2; ++epoch) {
    model.init(); model.clock = 0; model.enable = 1; model.data = 7; model.eval();
    assert(model.sum == 7 && model.missing == 7 && model.distant == 0);
    model.clock = 1; model.eval();
    assert(model.sum == 14 && model.missing == 0 && model.distant == 7);
    model.clock = 0; model.enable = 0; model.data = 11; model.eval();
    assert(model.sum == 18 && model.missing == 12 && model.distant == 7);
    model.clock = 1; model.eval();
    assert(model.sum == 18 && model.missing == 12 && model.distant == 7);
}
)CPP";
    for (const auto budget : {16u, 1024u}) {
        const auto label = "readable-emission-b" + std::to_string(budget);
        manualCase(fixture, label, budget, "", body, false);
        const auto directory = artifact(label) / "model";
        const auto source = generatedCpp(directory);
        const auto map = readFile(directory / "code-map.json");
        const auto dump = readFile(directory / "grhsim.txt");
        std::set<std::string> allNames;
        for (const auto value : graph.values()) {
            const auto name = mappedValue(directory, value);
            require(name.starts_with("val_") && name.size() <= 180 && allNames.insert(name).second,
                    "Readable value names are invalid, unbounded or ambiguous");
        }
        for (const auto op : graph.operations()) {
            const auto name = mappedOperation(directory, op);
            require(name.starts_with("op_") && name.size() <= 180 && allNames.insert(name).second,
                    "Readable operation names are invalid, unbounded or ambiguous");
        }
        require(mappedOperation(directory, first) != mappedOperation(directory, second),
                "Sanitized hierarchical declaration names collided");
        require(mappedOperation(directory, keyword).find("class") != std::string::npos &&
                mappedOperation(directory, unicode) != mappedOperation(directory, keyword),
                "Keyword or non-ASCII source identifiers lost their unique safe spelling");
        require(mappedOperation(directory, distant).find("distant_state") != std::string::npos &&
                dump.find(longPath) != std::string::npos, "Long source paths were lost from readable exports");
        require(mappedOperation(directory, sumOp).find("shared2") != std::string::npos &&
                dump.find("top$core0$alu") != std::string::npos && dump.find("top$core1$alu") != std::string::npos,
                "Merged logic lost its multiple defining origins");
        require(mappedOperation(directory, missingOp).find("generated") != std::string::npos &&
                source.find("origin unavailable/generated") != std::string::npos,
                "Missing provenance was replaced with an invented RTL origin");
        require(source.find("Phase 1 Input") != std::string::npos &&
                source.find("Phase 5 Output") != std::string::npos &&
                source.find("source=rtl/original") != std::string::npos,
                "Generated source lacks phase and operation documentation");
        require(source.find("@ghost@") == std::string::npos &&
                source.find("*/ INJECTED /*") == std::string::npos && source.find("\\\n") == std::string::npos &&
                source.find('\r') == std::string::npos, "RTL provenance escaped generated C++ comments");
        require(map.find("\"operations\":[\"o") != std::string::npos &&
                map.find("\"source\":\"grhsim_top_tu") != std::string::npos &&
                map.find("\"reference\":") != std::string::npos,
                "Code map omitted function provenance or emitted references");
        const auto repeat = label + "-repeat";
        manualCase(fixture, repeat, budget, "", body, false);
        for (const auto& entry : std::filesystem::directory_iterator(directory))
            if (entry.is_regular_file()) require(readFile(entry.path()) == readFile(artifact(repeat) / "model" / entry.path().filename()),
                                                "Repeated readable emission was not deterministic");
        require(stamp.matches(graph) && checkpoint == json(fixture.design), "Readable emission modified its graph");
        sim::requireNbaSchedule(&fixture.session, graph);
    }
}

void testLargeStoreConstruction() {
    const auto path = artifact("large-store-construction");
    std::filesystem::create_directories(path);
    std::vector<Local> fields{{"std::string", "first"}};
    for (unsigned i = 0; i < 70000; ++i)
        fields.push_back({"std::uint8_t", "v" + std::to_string(i)});
    fields.push_back({"std::string", "last"});
    fields.push_back({"std::array<std::string,2>", "strings"});
    fields.push_back({"unsigned", "nonzero", "{42}"});
    const auto direct = writeDirectValueLayout("Direct", fields);
    require(direct.physicalFields.size() == fields.size() &&
                direct.references.at("v69999") == "v69999" &&
                direct.declaration.find("std::uint8_t v69999;") != std::string::npos,
            "Direct store layout did not retain named members");
    std::ofstream driver(path / "driver.cpp");
    driver << "#include <array>\n#include <cassert>\n#include <cstdint>\n#include <memory>\n#include <string>\n"
        << writeValueStruct("Store", fields)
        << "struct Model { Store persistent{}; Store chunkFrame{}; };\n"
        << "int main() { auto model=std::make_unique<Model>();\n"
        << "for (auto store : {&model->persistent, &model->chunkFrame}) {\n"
        << "assert(store->first.data() && store->last.data() && store->strings[1].data());\n"
        << "assert(!store->v0 && !store->v65535 && !store->v69999 && store->nonzero == 42);\n"
        << "store->last = std::string(128, 'x'); store->strings[1] = store->last;\n"
        << "store->last.clear(); *store = {};\n"
        << "assert(store->last.empty() && store->strings[1].empty() && store->nonzero == 42);\n"
        << "}\n"
        << "}\n";
    std::ofstream run(path / "run.mk");
    run << "CXX := clang++\n.PHONY: run\nrun: driver\n\t./driver\n"
        << "driver: driver.cpp\n\t$(CXX) -std=c++20 -O1 $< -o $@\n";
    std::ofstream make(artifact("Makefile"), std::ios::app);
    make << "\n.PHONY: large-store-construction\nrun: large-store-construction\n"
        << "large-store-construction:\n\t$(MAKE) -C large-store-construction -f run.mk run\n";
}

void testNamedModelStores() {
    testReadableFunctionWriter(); testReadableEmission();
    Fixture fixture;
    const auto clk = fixture.input("clk"), en = fixture.input("en"), data = fixture.input("data", 8);
    const auto address = fixture.constant(1, "0");
    const auto one = fixture.constant(8, "1");
    auto sum = fixture.constant(32, "0");
    for (unsigned i = 0; i < 1100; ++i) {
        const auto scalar = fixture.state("scalar" + std::to_string(i), 8);
        const auto memory = fixture.state("memory" + std::to_string(i), 1024, {128});
        fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, scalar, {en, data, clk});
        fixture.write(::wolvrix::lib::dialect::grh::op::registerWriteArrayPort, memory, {en, address, data, clk});
        const auto first = fixture.read(scalar), second = fixture.read(memory, {address});
        const auto a = fixture.compute(::wolvrix::lib::dialect::grh::op::add, Fixture::type(8), {first, one});
        const auto b = fixture.compute(::wolvrix::lib::dialect::grh::op::add, Fixture::type(8), {second, one});
        const auto wide = [&](::wolvrix::lib::core::ValueId value) {
            return fixture.compute(::wolvrix::lib::dialect::grh::op::concat, Fixture::type(32), {fixture.constant(24, "0"), value});
        };
        sum = fixture.compute(::wolvrix::lib::dialect::grh::op::add, Fixture::type(32), {sum, wide(a)});
        sum = fixture.compute(::wolvrix::lib::dialect::grh::op::add, Fixture::type(32), {sum, wide(b)});
    }
    fixture.graph.bindOutputPort("sum", sum);
    run(fixture.design, "grh-to-grhsim", fixture.session);
    fixture.split(); partitionEvent(fixture);
    manualCase(fixture, "named-model-stores", 1024, "", R"(
for (unsigned epoch = 0; epoch < 2; ++epoch) {
    model.init(); model.clk = 0; model.en = 1; model.data = 7; model.eval();
    assert(model.sum == 2200);
    model.clk = 1; model.eval(); assert(model.sum == 17600);
    model.clk = 0; model.en = 0; model.data = 13; model.eval();
    const auto before = model.perf_counters();
    model.clk = 1; model.eval(); assert(model.sum == 17600);
    const auto after = model.perf_counters();
    // Each folded scalar writer selects its current value. The array writes remain gated.
    assert(after.touchedWriteCount - before.touchedWriteCount == 1100);
    assert(after.touchedScalarStateCount == before.touchedScalarStateCount);
}
)", false, {{"branchless-publications", "off"}});
    const auto header = readFile(artifact("named-model-stores") / "model/grhsim_top.hpp");
    for (const auto store : {"committed_state_value", "input_port_last_sampled_value",
                             "compute_boundary_value", "edge_last_sampled_level",
                             "edge_fired_this_round", "system_state_value"}) {
        const auto begin = header.find(std::string("struct ") + store + "Type {");
        if (begin == std::string::npos) continue;
        const auto end = header.find("    };", begin);
        require(end != std::string::npos && header.substr(begin, end - begin).find("cells_") == std::string::npos,
                std::string("Named store was emitted through cells_: ") + store);
    }
    const auto scalarField = mappedOperation(artifact("named-model-stores") / "model",
                                            fixture.graph.findOperation("scalar0"));
    require(header.find("std::uint8_t " + scalarField + ";") != std::string::npos,
            "Model state store did not retain direct semantic fields");
    require(header.find("smallSinkStore") == std::string::npos &&
            header.find("largeSinkStore") == std::string::npos &&
            header.find("BeforeImage") == std::string::npos,
            "Commit generated separate state stores or persistent before-images");
}

void testGuardedWriteArguments() {
    namespace grh = ::wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto clock = fixture.input("clock");
    const auto enable = fixture.input("enable");
    const auto data = fixture.input("data", 8);
    const auto divisor = fixture.input("divisor", 8);
    const auto quotient = fixture.compute(grh::div, Fixture::type(8), {data, divisor});
    const auto shared = fixture.compute(grh::bitXor, Fixture::type(8), {data, divisor});
    const auto saved = fixture.state("saved", 8);
    fixture.write(grh::registerWritePort, saved, {fixture.constant(1, "1'b1"), shared, clock});
    graph.bindOutputPort("shared_out", fixture.read(saved));
    const auto format = fixture.compute(grh::constant,
        {::wolvrix::lib::core::ValueType::String, 1, false, ::wolvrix::lib::core::LogicDomain::TwoState, {}}, {});
    graph.setAttr(graph.valueDef(format), "constValue", std::string("%0d/%0d\n"));
    const auto write = fixture.task("write", {enable, format, quotient, shared, clock}, {"posedge"});
    graph.setAttr(write, "firrtl.effectKind", std::string("printf"));
    fixture.convert();
    fixture.split();
    run(fixture.design, "activity-partition", fixture.session);
    for (const auto op : graph.operations()) {
        const auto path = owner(graph, op);
        if (path.size() == 3 && path[0] == "compute")
            graph.setAttr(op, sim::kPartition, Owner{"compute", "write_args", "cone"});
    }
    setTestComputeOrder(fixture, {"write_args"});
    run(fixture.design, "split-compute-nba", fixture.session);

    const std::string body = R"CPP(
model.init();
std::ostringstream output;
auto* previous = std::cout.rdbuf(output.rdbuf());
model.data = 63; model.divisor = 7; model.enable = false;
model.clock = false; model.eval();
model.clock = true; model.eval();
assert(model.shared_out == (63 ^ 7) && output.str().empty());
model.clock = false; model.enable = true; model.eval();
model.clock = true; model.eval();
assert(output.str() == "9/56\n");
model.clock = false; model.divisor = 0; model.eval();
model.clock = true; model.eval();
assert(model.shared_out == 63 && output.str() == "9/56\n0/63\n");
std::cout.rdbuf(previous);
)CPP";
    const std::string support = "#include <iostream>\n#include <sstream>\n";
    for (const auto budget : {16, 1024}) {
        const auto label = "guarded-write-arguments-b" + std::to_string(budget);
        manualCase(fixture, label, budget, support, body, false,
                   {{"guard-write-arguments", "on"}, {"inline-supernodes", "off"}});
        if (budget == 1024) {
            const auto cpp = generatedCpp(artifact(label) / "model");
            const auto guard = cpp.find("grhsim.systemTask");
            const auto division = cpp.find(" grh.div ", guard);
            const auto taskCall = cpp.find("system_task(\"write\"", guard);
            const auto sharedCalculation = cpp.find(" grh.bitXor ");
            require(guard != std::string::npos && division != std::string::npos && taskCall != std::string::npos &&
                        division < taskCall && sharedCalculation < guard,
                    "Private divide did not move into the write argument guard");
        }
    }
}

void testMergedWriteCallGuards() {
    namespace grh = wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto clock = fixture.input("clock"), enable = fixture.input("enable");
    const auto overrideEnable = fixture.input("override_enable"), index = fixture.input("index", 2);
    const auto data = fixture.input("data", 8), mask = fixture.input("mask", 8);
    const auto callEnable = fixture.compute(grh::bitAnd, Fixture::type(1), {enable, fixture.input("call_gate")});
    const auto value = fixture.state("value", 8), array = fixture.state("cells", 16, {2});
    const auto sampled = fixture.state("sampled", 8);
    const auto replacement = fixture.constant(8, "8'ha5");
    const auto oldValue = fixture.read(value);
    const auto capture = fixture.write(grh::registerWritePort, sampled, {enable, oldValue, clock});
    const std::array writes{
        fixture.write(grh::registerWritePort, value, {enable, data, clock}),
        fixture.write(grh::registerWriteArrayPort, array, {enable, index, data, clock}),
        fixture.write(grh::registerWritePort, value, {overrideEnable, replacement, clock}),
        fixture.write(grh::registerWriteMaskPort, value, {enable, data, mask, clock}),
        fixture.write(grh::registerWriteArrayMaskPort, array, {enable, index, replacement, mask, clock}),
    };
    graph.bindOutputPort("scalar_out", oldValue);
    graph.bindOutputPort("array_out", fixture.read(array));
    graph.bindOutputPort("sampled_out", fixture.read(sampled));

    const auto quotient = fixture.compute(grh::div, Fixture::type(8), {data, fixture.constant(8, "8'd7")});
    const auto print = [&](std::string format, auto argument) {
        const auto literal = fixture.compute(grh::constant,
            {wolvrix::lib::core::ValueType::String, 1, false, wolvrix::lib::core::LogicDomain::TwoState, {}}, {});
        graph.setAttr(graph.valueDef(literal), "constValue", std::move(format));
        const auto call = fixture.task("write", {callEnable, literal, argument, clock}, {"posedge"});
        graph.setAttr(call, "firrtl.effectKind", std::string("printf"));
        return call;
    };
    const auto first = print("A=%0d ", quotient);
    const auto imported = graph.createOperation(grh::dpicImport, graph.internSymbol("guard_test_callback"));
    graph.setAttr(imported, "argsName", std::vector<std::string>{"data"});
    graph.setAttr(imported, "argsDirection", std::vector<std::string>{"input"});
    graph.setAttr(imported, "argsWidth", std::vector<int64_t>{8});
    graph.setAttr(imported, "argsSigned", std::vector<bool>{false});
    graph.setAttr(imported, "hasReturn", false);
    const auto callback = graph.createOperation(grh::dpicCall);
    graph.setAttr(callback, "targetImportSymbol", std::string("guard_test_callback"));
    graph.setAttr(callback, "eventEdge", std::vector<std::string>{"posedge"});
    for (const auto operand : {callEnable, data, clock}) graph.addOperand(callback, operand);
    const auto flipped = fixture.compute(grh::bitXor, Fixture::type(8), {data, fixture.constant(8, "8'd15")});
    const auto last = print("B=%0d\n", flipped);

    fixture.convert();
    fixture.split();
    run(fixture.design, "activity-partition", fixture.session);
    // Exercise multiple void calls in a single same-edge supernode.
    for (const auto op : graph.operations()) {
        const auto path = owner(graph, op);
        if (path.size() == 3 && path[0] == "compute")
            graph.setAttr(op, sim::kPartition, Owner{"compute", "prepare", "node"});
    }
    for (const auto op : writes) graph.setAttr(op, sim::kPartition, Owner{"compute", "writes", "writer"});
    graph.setAttr(capture, sim::kPartition, Owner{"compute", "capture", "writer"});
    for (const auto op : {first, callback, last, graph.valueDef(callEnable), graph.valueDef(quotient), graph.valueDef(flipped)})
        graph.setAttr(op, sim::kPartition, Owner{"compute", "calls", "node"});
    setTestComputeOrder(fixture, {"prepare", "capture", "writes", "calls"});
    run(fixture.design, "split-compute-nba", fixture.session, {"-fold-scalar-writes=0"});

    const std::string support = R"CPP(
#include <iostream>
#include <sstream>
extern "C" void guard_test_callback(std::uint8_t data) { std::cout << "D=" << unsigned(data) << ' '; }
)CPP";
    const std::string body = R"CPP(
model.init();
model.call_gate = true;
std::ostringstream output;
auto* previous = std::cout.rdbuf(output.rdbuf());
const auto pulse = [&](bool enable, bool overrideEnable, unsigned index, unsigned data, unsigned mask) {
    model.enable = enable;
    model.override_enable = overrideEnable;
    model.index = index;
    model.data = data;
    model.mask = mask;
    model.clock = false;
    model.eval();
    model.clock = true;
    model.eval();
    const auto writes = model.perf_counters().touchedWriteCount;
    model.eval();
    assert(model.perf_counters().touchedWriteCount == writes);
};
pulse(false, true, 0, 99, 0xff);
assert(model.scalar_out == 0xa5 && model.sampled_out == 0 && model.array_out[0] == 0);
assert(model.perf_counters().touchedWriteCount == 1);
assert(output.str().empty());
pulse(true, true, 0, 63, 0x0f);
assert(model.scalar_out == 0xaf && model.sampled_out == 0xa5 && model.array_out[0] == 0x35);
assert(model.perf_counters().touchedWriteCount == 7);
assert(output.str() == "A=9 D=63 B=48\n");
pulse(true, false, 3, 21, 0xff);
assert(model.scalar_out == 21 && model.sampled_out == 0xaf);
assert(model.array_out[0] == 0x35 && model.array_out[1] == 0);
assert(model.perf_counters().touchedWriteCount == 10);
pulse(false, false, 1, 0, 0xff);
assert(model.scalar_out == 21 && model.sampled_out == 0xaf && model.array_out[1] == 0);
assert(model.perf_counters().touchedWriteCount == 10);
assert(output.str() == "A=9 D=63 B=48\nA=3 D=21 B=26\n");
std::cout.rdbuf(previous);
)CPP";
    for (const auto& [mode, budget] : {std::pair{"off", 1024}, {"on", 1024}, {"off", 16}, {"on", 16}}) {
        const auto label = std::string("merged-write-call-guards-") + mode + "-b" + std::to_string(budget);
        manualCase(fixture, label, budget, support, body, false,
                   {{"merge-write-call-guards", mode}, {"guard-write-arguments", "on"},
                    {"inline-supernodes", "off"}, {"private-mux-regions", "off"}});
        if (std::string_view(mode) == "on" && budget == 1024) {
            const auto manifest = readFile(artifact(label) / "model" / "manifest.json");
            require(std::regex_search(manifest, std::regex(R"("merged_write_sites":\s*[1-9])")),
                    "Same-ValueId writes did not share a guard");
            require(std::regex_search(manifest, std::regex(R"("merged_call_sites":\s*3\b)")),
                    "Same-ValueId system task and DPI calls did not share a guard");
        }
    }
}

void testFirrtlLiteralFormats() {
    Fixture fixture; auto& graph = fixture.graph;
    const auto clock = fixture.input("clock"), enable = fixture.input("enable"), data = fixture.input("data", 8);
    const auto letter = fixture.constant(8, "8'd90");
    const auto literal = [&](std::string text, const std::vector<::wolvrix::lib::core::ValueId>& payload) {
        const auto format = fixture.compute(::wolvrix::lib::dialect::grh::op::constant,
            {::wolvrix::lib::core::ValueType::String, 1, false, ::wolvrix::lib::core::LogicDomain::TwoState, {}}, {});
        graph.setAttr(graph.valueDef(format), "constValue", std::move(text));
        const auto task = graph.createOperation(::wolvrix::lib::dialect::grh::op::systemTask);
        for (const auto value : {enable, format}) graph.addOperand(task, value);
        for (const auto value : payload) graph.addOperand(task, value);
        graph.addOperand(task, clock);
        graph.setAttr(task, "name", std::string("write"));
        graph.setAttr(task, "firrtl.effectKind", std::string("printf"));
        graph.setAttr(task, "eventEdge", std::vector<std::string>{"posedge"});
        return task;
    };
    literal("", {}); literal("", {data});
    literal("%%|quote=\"\\ @\t\r\nUTF-8:\xc3\xa9\001|%0d/%04h/%c\n", {data, data, letter});
    literal(std::string("NUL=%0d\0hidden=%0d", sizeof("NUL=%0d\0hidden=%0d") - 1), {data, data});
    literal("\n", {});
    std::string large(8192, 'L'); large += "|";
    const std::vector<::wolvrix::lib::core::ValueId> arguments(80, data);
    for (std::size_t i = 0; i < arguments.size(); ++i) large += "%0d,";
    large += "\n"; literal(large, arguments);
    fixture.convert(); fixture.split(); partitionEvent(fixture);
    for (const auto value : graph.values())
        require(graph.valueType(value) != ::wolvrix::lib::core::ValueType::String, "literal printf retained String dataflow");
    const std::string support = R"CPP(
#include <cstdlib>
#include <iostream>
#include <new>
#include <sstream>
static bool forbidLiteralAllocations;
void* operator new(std::size_t bytes) {
    if(forbidLiteralAllocations) std::abort();
    if(void* memory=std::malloc(bytes ? bytes : 1)) return memory;
    throw std::bad_alloc();
}
void* operator new[](std::size_t bytes) { return ::operator new(bytes); }
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory,std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory,std::size_t) noexcept { std::free(memory); }
)CPP";
    const std::string body = R"CPP(
for(unsigned epoch=0;epoch<3;++epoch) {
    model.init(); model.clock=false; model.enable=false; model.data=42; model.eval();
    forbidLiteralAllocations=true;
    for(unsigned step=0;step<32;++step) {
        model.clock=step&1; model.data=step; model.eval();
    }
    model.clock=false; model.enable=true; model.eval();
    model.data=42; model.eval(); // No edge, including enabled consumers.
    forbidLiteralAllocations=false;
    std::ostringstream output; auto* previous=std::cout.rdbuf(output.rdbuf());
    model.clock=true; model.eval();
    std::cout.rdbuf(previous);
    std::string expected="%|quote=\"\\ @\t\r\nUTF-8:\xc3\xa9\001|42/002a/Z\nNUL=42\n";
    expected+=std::string(8192,'L')+"|";
    for(unsigned i=0;i<80;++i) expected+="42,";
    expected+='\n'; assert(output.str()==expected);
    output.str(""); previous=std::cout.rdbuf(output.rdbuf());
    model.eval(); std::cout.rdbuf(previous); assert(output.str().empty());
}
)CPP";
    for (const auto budget : {16, 1024}) {
        const auto label = "firrtl-literal-formats-b" + std::to_string(budget);
        manualCase(fixture, label, budget, support, body, false);
        const auto cpp = generatedCpp(artifact(label) / "model");
        require(cpp.find("TaskArg{'f', \"\"") != std::string::npos &&
                cpp.find("NUL=%0d\\000hidden=%0d\", 7, 0, false}") != std::string::npos &&
                cpp.find("static const std::string") == std::string::npos,
                "literal task did not use immutable bytes, empty presence or legacy NUL length");
    }

    Fixture interrupted; auto& interruptedGraph = interrupted.graph;
    const auto interruptedClock = interrupted.input("clock"), interruptedEnable = interrupted.input("enable");
    const auto orderedWrite = [&](const std::string& text) {
        const auto format = interrupted.compute(::wolvrix::lib::dialect::grh::op::constant,
            {::wolvrix::lib::core::ValueType::String, 1, false, ::wolvrix::lib::core::LogicDomain::TwoState, {}}, {});
        interruptedGraph.setAttr(interruptedGraph.valueDef(format), "constValue", text);
        const auto task = interrupted.task("write", {interruptedEnable, format, interruptedClock}, {"posedge"});
        interruptedGraph.setAttr(task, "firrtl.effectKind", std::string("printf"));
    };
    orderedWrite("before\n");
    const auto imported = interruptedGraph.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport,
        interruptedGraph.internSymbol("literal_format_interrupt"));
    interruptedGraph.setAttr(imported, "argsName", std::vector<std::string>{});
    interruptedGraph.setAttr(imported, "argsDirection", std::vector<std::string>{});
    interruptedGraph.setAttr(imported, "argsWidth", std::vector<int64_t>{});
    interruptedGraph.setAttr(imported, "argsSigned", std::vector<bool>{});
    interruptedGraph.setAttr(imported, "hasReturn", false);
    const auto call = interruptedGraph.createOperation(::wolvrix::lib::dialect::grh::op::dpicCall);
    for (const auto value : {interruptedEnable, interruptedClock}) interruptedGraph.addOperand(call, value);
    interruptedGraph.setAttr(call, "targetImportSymbol", std::string("literal_format_interrupt"));
    interruptedGraph.setAttr(call, "eventEdge", std::vector<std::string>{"posedge"});
    orderedWrite("after\n");
    interrupted.convert(); interrupted.split(); partitionEvent(interrupted);
    const std::string interruptedSupport = R"CPP(
#include <iostream>
#include <sstream>
static bool interruptLiteralFormat;
extern "C" void literal_format_interrupt() {
    if(interruptLiteralFormat) throw std::runtime_error("expected literal-format interruption");
}
)CPP";
    const std::string interruptedBody = R"CPP(
for(unsigned epoch=0;epoch<3;++epoch) {
    model.init(); model.enable=true; model.clock=false; model.eval();
    std::ostringstream output; auto* previous=std::cout.rdbuf(output.rdbuf());
    interruptLiteralFormat=true; model.clock=true; bool caught=false;
    try { model.eval(); } catch(const std::runtime_error&) { caught=true; }
    std::cout.rdbuf(previous); assert(caught && output.str()=="before\n");
    model.init(); model.enable=true; model.clock=false; model.eval();
    interruptLiteralFormat=false; output.str(""); previous=std::cout.rdbuf(output.rdbuf());
    model.clock=true; model.eval(); std::cout.rdbuf(previous);
    assert(output.str()=="before\nafter\n");
}
)CPP";
    for (const auto budget : {16, 1024})
        manualCase(interrupted, "firrtl-literal-interrupted-b" + std::to_string(budget), budget,
                   interruptedSupport, interruptedBody, false);
}

void testConstantTaskFormats() {
    namespace core = ::wolvrix::lib::core;
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto clock = fixture.input("clock");
    const auto writeEnable = fixture.input("write_enable"), fatalEnable = fixture.input("fatal_enable");
    const auto literalFatalEnable = fixture.input("literal_fatal_enable");
    const auto invalidFatalEnable = fixture.input("invalid_fatal_enable");
    const auto data = fixture.input("data", 8);
    const auto handle = fixture.constant(32, "32'h80000001");
    const auto stderrHandle = fixture.constant(32, "32'h80000002");
    const auto exitCode = fixture.constant(32, "32'd7");
    const auto literalExitCode = fixture.constant(32, "32'd1");
    const auto constant = [&](std::string text) {
        const auto value = fixture.compute(::wolvrix::lib::dialect::grh::op::constant,
            {core::ValueType::String, 1, false, core::LogicDomain::TwoState, {}}, {});
        graph.setAttr(graph.valueDef(value), "constValue", std::move(text));
        return value;
    };
    constexpr char format[] = "formatted=%04h|%c\0hidden";
    const auto eligible = constant(std::string(format, sizeof(format) - 1));
    const auto shared = constant("shared");
    fixture.task("fwrite", {writeEnable, handle, eligible, data, data, clock}, {"posedge"});
    fixture.task("fwrite", {writeEnable, stderrHandle, shared, clock}, {"posedge"});
    fixture.task("fwrite", {writeEnable, stderrHandle, constant("|%s"), shared, clock}, {"posedge"});
    fixture.task("fatal", {fatalEnable, exitCode, constant("fatal=%0d"), data, clock}, {"posedge"});
    constexpr char literalFatal[] = "literal %% %m %0d\0hidden";
    fixture.task("fatal", {literalFatalEnable, literalExitCode,
        constant(std::string(literalFatal, sizeof(literalFatal) - 1)), clock}, {"posedge"});
    fixture.task("fatal", {invalidFatalEnable, literalExitCode, constant("%99999999d"), clock}, {"posedge"});
    fixture.convert(); fixture.split(); partitionEvent(fixture);

    manualCase(fixture, "constant-task-formats", 1024, R"CPP(
#include <iostream>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>
)CPP", R"CPP(
std::ostringstream output, error;
auto* previousOut = std::cout.rdbuf(output.rdbuf());
auto* previousErr = std::cerr.rdbuf(error.rdbuf());
model.init();
model.clock = false;
model.write_enable = true;
model.fatal_enable = false;
model.literal_fatal_enable = false;
model.invalid_fatal_enable = false;
model.data = 'Z';
model.eval();
model.clock = true;
model.eval();
std::cout.rdbuf(previousOut);
std::cerr.rdbuf(previousErr);
assert(output.str() == "formatted=005a|Z");
assert(error.str() == "shared|shared");
const auto checkFatal = [&](bool literal, int expectedCode, std::string_view expectedOutput) {
    int pipefd[2];
    assert(pipe(pipefd) == 0);
    const auto child = fork();
    assert(child >= 0);
    if (child == 0) {
        close(pipefd[0]);
        if (dup2(pipefd[1], STDERR_FILENO) == -1) _exit(100);
        close(pipefd[1]);
        model.clock = false;
        model.write_enable = false;
        model.fatal_enable = !literal;
        model.literal_fatal_enable = literal;
        model.eval();
        model.clock = true;
        model.eval();
        _exit(101);
    }
    close(pipefd[1]);
    std::string fatalOutput;
    char buffer[64];
    ssize_t bytes;
    while ((bytes = read(pipefd[0], buffer, sizeof(buffer))) > 0) fatalOutput.append(buffer, bytes);
    assert(bytes == 0);
    close(pipefd[0]);
    int status;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == expectedCode);
    assert(fatalOutput == expectedOutput);
};
checkFatal(false, 7, "[fatal] fatal=90\n");
checkFatal(true, 1, "[fatal] literal % top %d\n");

model.write_enable = false;
model.invalid_fatal_enable = true;
model.clock = false;
model.eval();
model.clock = true;
bool caught = false;
try {
    model.eval();
} catch (const std::runtime_error& error) {
    caught = std::string_view(error.what()) == "task format width/precision exceeds limit";
}
assert(caught);
model.invalid_fatal_enable = false;
model.write_enable = true;
model.clock = false;
model.eval();
output.str("");
error.str("");
previousOut = std::cout.rdbuf(output.rdbuf());
previousErr = std::cerr.rdbuf(error.rdbuf());
model.clock = true;
model.eval();
std::cout.rdbuf(previousOut);
std::cerr.rdbuf(previousErr);
assert(output.str() == "formatted=005a|Z");
assert(error.str() == "shared|shared");
)CPP", false);
    const auto cpp = generatedCpp(artifact("constant-task-formats") / "model");
    require(cpp.find("TaskArg{'f', \"formatted=%04h|%c\\000hidden\", 17, 0, false}") != std::string::npos &&
            cpp.find("TaskArg{'f', \"fatal=%0d\", 9, 0, false}") != std::string::npos &&
            cpp.find("system_fatal_literal(\"literal %% %m %0d\\000hidden\", 17);") != std::string::npos &&
            cpp.find("system_fatal_literal(\"%99999999d\", 10);") != std::string::npos &&
            cpp.find("static const std::string value(\"shared\");") != std::string::npos &&
            cpp.find("static const std::string value(\"formatted=") == std::string::npos &&
            cpp.find("static const std::string value(\"fatal=") == std::string::npos,
            "Runtime format literals and mixed-use string constants were not lowered correctly");
}

void testEffectsAndCalls() {
    Fixture fixture;
    const auto clk = fixture.input("clk"), en = fixture.input("en"), input = fixture.input("input", 8);
    const auto one = fixture.constant(1, "1'b1");
    const auto wide = fixture.compute(::wolvrix::lib::dialect::grh::op::replicate, Fixture::type(128), {input});
    fixture.graph.setAttr(fixture.graph.valueDef(wide), "rep", int64_t{16});
    const auto text = fixture.compute(::wolvrix::lib::dialect::grh::op::constant, {::wolvrix::lib::core::ValueType::String, 1, false, ::wolvrix::lib::core::LogicDomain::TwoState, {}}, {});
    fixture.graph.setAttr(fixture.graph.valueDef(text), "constValue", std::string("wide=%0h bit=%0d @tick"));
    const auto imported = fixture.graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport, fixture.graph.internSymbol("test_dpi"));
    fixture.graph.setAttr(imported, "argsName", std::vector<std::string>{"wide", "bit", "out", "io", "text"});
    fixture.graph.setAttr(imported, "argsDirection", std::vector<std::string>{"input", "input", "output", "inout", "input"});
    fixture.graph.setAttr(imported, "argsWidth", std::vector<int64_t>{128, 1, 1, 8, 1});
    fixture.graph.setAttr(imported, "argsSigned", std::vector<bool>{false, false, false, false, false});
    fixture.graph.setAttr(imported, "argsType", std::vector<std::string>{"logic", "bit", "bit", "byte", "string"});
    fixture.graph.setAttr(imported, "hasReturn", true); fixture.graph.setAttr(imported, "returnWidth", int64_t{1});
    fixture.graph.setAttr(imported, "returnSigned", false);
    const auto call = fixture.graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicCall, fixture.graph.internSymbol("call"));
    for (const auto value : {en, wide, one, text, input, clk}) fixture.graph.addOperand(call, value);
    fixture.graph.setAttr(call, "targetImportSymbol", std::string("test_dpi"));
    fixture.graph.setAttr(call, "eventEdge", std::vector<std::string>{"posedge"});
    const auto returned = fixture.graph.createValue(Fixture::type(1)), out = fixture.graph.createValue(Fixture::type(1)), io = fixture.graph.createValue(Fixture::type(8));
    for (const auto value : {returned, out, io}) fixture.graph.addResult(call, value);
    fixture.graph.bindOutputPort("returned", returned); fixture.graph.bindOutputPort("out", out); fixture.graph.bindOutputPort("io", io);
    const auto random = fixture.compute(::wolvrix::lib::dialect::grh::op::systemFunction, Fixture::type(32), {});
    fixture.graph.setAttr(fixture.graph.valueDef(random), "name", std::string("random"));
    fixture.graph.bindOutputPort("random", random);
    fixture.task("display", {en, text, wide, returned, clk}, {"posedge"});
    fixture.task("strobe", {en, text, wide, returned, clk}, {"posedge"});
    fixture.task("monitor", {one, input});
    fixture.convert(); fixture.split(); partitionEvent(fixture);
    const std::string support = R"CPP(
static unsigned calls = 0;
extern "C" std::uint8_t test_dpi(const unsigned _BitInt(128)& wide, std::uint8_t bit, std::uint8_t *out, std::uint8_t *io, const char *text) {
    ++calls;
    assert(bit == 1 && std::string(text) == "wide=%0h bit=%0d @tick");
    assert(static_cast<std::uint8_t>(wide) == *io);
    *out = 2; *io = static_cast<std::uint8_t>(*io + 1); return 3;
}
static std::uint64_t next(std::uint64_t& state) {
    auto z = (state += UINT64_C(0x9e3779b97f4a7c15));
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    return z ^ (z >> 31);
}
)CPP";
    const std::string body = R"CPP(
model.configure_waveform(true, "trace.fst");
model.set_runtime_profile_enabled(true);
for (unsigned epoch = 0; epoch < 3; ++epoch) {
    model.init(); calls = 0;
    std::uint64_t rng = UINT64_C(0x6a09e667f3bcc909);
    unsigned expected = 0;
    for (unsigned step = 0; step < 12; ++step) {
        model.clk = step & 1; model.en = step % 3 != 0; model.input = step * 7;
        model.eval();
        expected += (step & 1) && model.en;
        assert(calls == expected);
        assert(model.random == static_cast<std::uint32_t>(next(rng)));
        if (expected) { assert(model.returned && !model.out); }
    }
}
model.dump_runtime_profile();
model.dumpState(stdout);
)CPP";
    for (const auto budget : {16, 1024}) manualCase(fixture, "effects-b" + std::to_string(budget), budget, support, body);
}

void testDpiTriggerActivation() {
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto clk = fixture.input("clk"), a = fixture.input("a", 8), d = fixture.input("d", 8);
    const auto one = fixture.constant(1, "1'b1"), mask = fixture.constant(8, "8'hff");
    const auto call = [&](std::string name, ::wolvrix::lib::core::ValueId input, bool clocked) {
        const auto imported = graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport, graph.internSymbol(name));
        graph.setAttr(imported, "argsName", std::vector<std::string>{"input"});
        graph.setAttr(imported, "argsDirection", std::vector<std::string>{"input"});
        graph.setAttr(imported, "argsWidth", std::vector<int64_t>{8});
        graph.setAttr(imported, "argsSigned", std::vector<bool>{false});
        graph.setAttr(imported, "hasReturn", true); graph.setAttr(imported, "returnWidth", int64_t{8});
        const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicCall);
        graph.setAttr(op, "targetImportSymbol", name);
        graph.addOperand(op, one); graph.addOperand(op, input);
        if (clocked) { graph.addOperand(op, clk); graph.setAttr(op, "eventEdge", std::vector<std::string>{"posedge"}); }
        const auto result = graph.createValue(Fixture::type(8)); graph.addResult(op, result);
        return result;
    };
    const auto y = call("trigger_inc", a, false), z = call("trigger_dbl", d, true);
    const auto q = fixture.state("q", 8), q2 = fixture.state("q2", 8);
    graph.setOpKind(q, ::wolvrix::lib::dialect::grh::op::latch); graph.setOpKind(q2, ::wolvrix::lib::dialect::grh::op::latch);
    fixture.write(::wolvrix::lib::dialect::grh::op::latchWritePort, q, {one, y, mask});
    fixture.write(::wolvrix::lib::dialect::grh::op::latchWritePort, q2, {one, z, mask});
    graph.bindOutputPort("o", fixture.read(q)); graph.bindOutputPort("o2", fixture.read(q2));
    fixture.convert(); fixture.split(); partitionEvent(fixture);
    const std::string support = R"CPP(
static unsigned incCalls = 0, dblCalls = 0;
extern "C" std::uint8_t trigger_inc(std::uint8_t x) { ++incCalls; return x + 1; }
extern "C" std::uint8_t trigger_dbl(std::uint8_t x) { ++dblCalls; return x * 2; }
)CPP";
    const std::string body = R"CPP(
for (unsigned epoch = 0; epoch < 3; ++epoch) {
    model.init(); incCalls = dblCalls = 0;
    model.eval(); assert(incCalls == 1 && dblCalls == 0 && model.o == 1);
    model.a = 1; model.eval(); assert(incCalls == 2 && model.o == 2);
    // d and clk are not inputs to trigger_inc. A formerly shared owner
    // dragged this unclocked call along with trigger_dbl's data and fire.
    model.d = 3; model.eval(); assert(incCalls == 2 && dblCalls == 0);
    model.clk = true; model.eval(); assert(incCalls == 2 && dblCalls == 1 && model.o2 == 6);
    model.clk = false; model.eval(); assert(incCalls == 2 && dblCalls == 1);
    model.eval(); assert(incCalls == 2 && dblCalls == 1);
    model.d = 4; model.eval(); assert(incCalls == 2 && dblCalls == 1);
    model.clk = true; model.eval(); assert(incCalls == 2 && dblCalls == 2 && model.o2 == 8);
    model.a = 255; model.eval(); assert(incCalls == 3 && dblCalls == 2 && model.o == 0);
    model.eval(); assert(incCalls == 3 && dblCalls == 2);
}
)CPP";
    for (const auto budget : {16, 1024}) manualCase(fixture, "dpi-trigger-b" + std::to_string(budget), budget, support, body);
}

void testSingleClockCompactComputeDispatch() {
    namespace grh = wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    auto& graph = fixture.graph;
    graph.setMetadata("firrtl.version", std::string("3.2.0"));
    const auto clock = fixture.input("clock"), enable = fixture.input("enable");
    fixture.input("reset");
    const auto data = fixture.input("data", 8);
    const auto idleEnable = fixture.input("idle_enable");
    const auto first = fixture.compute(grh::bitNot, Fixture::type(8), {data});
    const auto second = fixture.compute(grh::bitNot, Fixture::type(8), {first});
    std::vector values{first, second};
    std::vector<::wolvrix::lib::core::OperationId> idleWriters;
    for (std::size_t i = 2; i < 192; ++i) {
        const auto input = fixture.input("idle_" + std::to_string(i), 8);
        const auto value = fixture.compute(grh::bitNot, Fixture::type(8), {input});
        const auto state = fixture.state("idle_state_" + std::to_string(i), 8);
        const auto writer = fixture.write(grh::registerWritePort, state, {idleEnable, value, clock});
        graph.setAttr(writer, "firrtl.clockOperand", int64_t{2});
        values.push_back(value);
        idleWriters.push_back(writer);
    }
    const auto last = fixture.compute(grh::bitNot, Fixture::type(8), {second});
    values.push_back(last);
    // Exercise forward activations across bytes in one batch, then
    // across a batch boundary into the final partial byte.
    std::swap(values[1], values[8]);
    const auto state = fixture.state("saved", 8);
    const auto write = fixture.write(grh::registerWritePort, state, {enable, last, clock});
    graph.setAttr(write, "firrtl.clockOperand", int64_t(2));
    graph.bindOutputPort("result", fixture.read(state));
    run(fixture.design, "event-exemption", fixture.session);
    fixture.convert();
    run(fixture.design, "event-free-activity-partition", fixture.session);
    std::vector<std::string> order;
    for (const auto value : values) {
        order.push_back("compact_batch_" + std::to_string(order.size()));
        graph.setAttr(graph.valueDef(value), sim::kPartition, Owner{"compute", order.back(), "node"});
    }
    for (std::size_t i = 0; i < idleWriters.size(); ++i)
        graph.setAttr(idleWriters[i], sim::kPartition, Owner{"compute", order[i + 2 == 8 ? 1 : i + 2], "writer"});
    for (const auto op : graph.operations()) {
        const auto path = owner(graph, op);
        if (path.empty() || path.front() != "compute" ||
            std::find(order.begin(), order.end(), path[1]) != order.end())
            continue;
        graph.setAttr(op, sim::kPartition, Owner{"compute", order.back(), "node"});
    }
    setTestComputeOrder(fixture, std::move(order));
    const std::string label = "single-clock-compact-compute-dispatch";
    const std::string support = "#include <fstream>\n";
    const std::string body = R"CPP(
assert(setenv("WOLVRIX_GRHSIM_COMPUTE_PROFILE", "compute-activity.tsv", 1) == 0);
model.init();
model.set_runtime_profile_enabled(true);
model.enable = true;
model.step();
assert(model.result == 255);
model.step();
const auto before = model.perf_counters();
model.data = 17;
model.step();
const auto after = model.perf_counters();
assert(model.result == 238);
assert(after.computeBatchExecCount - before.computeBatchExecCount == 3);
model.step();
assert(model.perf_counters().computeBatchExecCount == after.computeBatchExecCount);
model.dump_runtime_profile();
std::ifstream activity("compute-activity.tsv");
std::string line;
assert(std::getline(activity, line) &&
       line == "compute_pass\tnonzero_bytes\tset_bits_1\tset_bits_2\tset_bits_3\tset_bits_4\tset_bits_5\tset_bits_6\tset_bits_7\tset_bits_8");
assert(std::getline(activity, line) && std::getline(activity, line));
assert(std::getline(activity, line) && line == "3\t3\t3\t0\t0\t0\t0\t0\t0\t0");
assert(std::getline(activity, line) && line == "4\t0\t0\t0\t0\t0\t0\t0\t0\t0");
assert(!std::getline(activity, line));
)CPP";
    manualCase(fixture.design, fixture.session, label, 1024, support, body, false,
               {{"max-tu-bytes", "1048576"}, {"inline-supernodes", "off"},
                {"compact-compute-dispatch", "on"}}, true);
    const auto model = artifact(label) / "model";
    const auto stats = readFile(model / "activation-stats.json");
    require(stats.find("\"guarded_compute_batches\": 2") != std::string::npos &&
            stats.find("\"colocated_compute_batches\": 2") != std::string::npos,
            "Both the full Compute batch and its tail need a guard and colocated code");
    const auto cpp = generatedCpp(model);
    require(cpp.find("void GrhSIM_top::sn_0(") == std::string::npos &&
            cpp.find("void GrhSIM_top::sn_100(") != std::string::npos &&
            cpp.find("if (compute_partition_pending_bits[24])") != std::string::npos,
            "Compact Compute needs short inlining, a bounded batch, and a safe tail guard");
}

void testSingleClockNext() {
    namespace stateOps = ::wolvrix::lib::dialect::grh;
    namespace grh = ::wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    auto& graph = fixture.graph;
    graph.setMetadata("firrtl.version", std::string("3.2.0"));
    const auto clock = fixture.input("clock");
    const auto reset = fixture.input("reset");
    const auto en = fixture.input("en");
    const auto observe = fixture.input("observe");
    const auto restoreRow = fixture.input("restore_row");
    const auto data = fixture.input("data", 8), address = fixture.input("addr", 2);
    const auto resettableEnable = fixture.input("resettable_en");
    const auto resetAddress = fixture.input("reset_addr", 3);
    const auto q = fixture.state("first", 8), r = fixture.state("second", 8);
    const auto resettable = fixture.state("resettable", 8);
    const auto resettableTable = fixture.state("resettable_table", 32, {4});
    const auto mem = fixture.state("table", 32, {4});
    stateOps::setStateInitSpec(graph, mem, {{stateOps::InitKind::Constant, "32'h0000005a"}});
    const auto oldQ = fixture.read(q);
    const auto inc = fixture.constant(8, "8'h01"), low = fixture.constant(8, "8'h0f");
    const auto high = fixture.constant(8, "8'hfc");
    const auto one = fixture.constant(1, "1'b1");
    const auto write = [&](OperationKind kind, auto state, std::initializer_list<::wolvrix::lib::core::ValueId> args) {
        const auto op = fixture.write(kind, state, args);
        graph.setAttr(op, "firrtl.clockOperand", int64_t(args.size() - 1));
    };
    const auto oldR = fixture.read(r);
    write(grh::registerWritePort, q, {en, data, clock});
    write(grh::registerWritePort, q, {fixture.input("swap"), oldR, clock});
    write(grh::registerWritePort, r, {one, oldQ, clock});
    write(grh::registerWriteArrayMaskPort, mem, {en, address, data, high, clock});
    write(grh::registerWriteArrayMaskPort, mem, {en, address, oldQ, low, clock});
    const auto oldRow = fixture.read(mem, {address});
    write(grh::registerWriteArrayPort, mem, {restoreRow, address, oldRow, clock});
    // An older checkpoint can carry a normal write that is independent of
    // reset. The later reset group must win even while its input is stable.
    const auto rowOne = fixture.constant(2, "2'd1");
    write(grh::registerWritePort, resettable, {resettableEnable, data, clock});
    write(grh::registerWriteArrayPort, resettableTable, {resettableEnable, rowOne, data, clock});
    const auto resetWriter = fixture.write(grh::registerWritePort, resettable,
        {reset, fixture.constant(8, "8'd0"), clock});
    const auto resetRowWriter = fixture.write(grh::registerWriteArrayMaskPort, resettableTable,
        {reset, resetAddress, fixture.constant(8, "8'hf0"), high, clock});
    for (const auto op : {resetWriter, resetRowWriter}) {
        graph.setAttr(op, "firrtl.clockOperand", int64_t(graph.opOperands(op).size() - 1));
        graph.setAttr(op, "firrtl.resetWriter", std::string("sync"));
    }
    graph.bindOutputPort("resettable_out", fixture.read(resettable));
    graph.bindOutputPort("resettable_row", fixture.read(resettableTable, {rowOne}));
    graph.bindOutputPort("resettable_untouched", fixture.read(resettableTable, {fixture.constant(2, "2'd0")}));
    graph.bindOutputPort("next_plus_one", fixture.compute(grh::add, Fixture::type(8), {oldQ, inc}));
    graph.bindOutputPort("prior", oldR);
    graph.bindOutputPort("row", oldRow);
    graph.bindOutputPort("untouched", fixture.read(mem, {fixture.constant(2, "2'd0")}));
    const auto imported = graph.createOperation(grh::dpicImport, graph.internSymbol("record_sample"));
    graph.setAttr(imported, "argsName", std::vector<std::string>{"sample"});
    graph.setAttr(imported, "argsDirection", std::vector<std::string>{"input"});
    graph.setAttr(imported, "argsWidth", std::vector<int64_t>{8});
    graph.setAttr(imported, "argsSigned", std::vector<bool>{false});
    graph.setAttr(imported, "hasReturn", false);
    const auto dpi = graph.createOperation(grh::dpicCall);
    for (const auto arg : {observe, oldQ, clock}) graph.addOperand(dpi, arg);
    graph.setAttr(dpi, "eventEdge", std::vector<std::string>{"posedge"});
    graph.setAttr(dpi, "targetImportSymbol", std::string("record_sample"));
    run(fixture.design, "event-exemption", fixture.session);
    fixture.convert();
    run(fixture.design, "event-free-activity-partition", fixture.session, {"-max-supernode-nodes=1"});
    require(owner(graph, resetWriter) == owner(graph, resetRowWriter),
            "Scalar and indexed array reset writers must share an Activity node");
    const std::string support = R"CPP(
#include <fstream>
#include <map>

template<class Model> constexpr bool has_clock = requires(Model model) { model.clock; };
template<class Model> constexpr bool has_eval = requires(Model model) { model.eval(); };
template<class Model> constexpr bool has_clock_setter = requires(Model model) { model.grhsim_gen_clock(1); };
template<class Model> constexpr bool has_reset_setter = requires(Model model) { model.grhsim_gen_reset(1); };
static_assert(!has_clock<GrhSIM_top> && !has_eval<GrhSIM_top> &&
              !has_clock_setter<GrhSIM_top> && !has_reset_setter<GrhSIM_top>);
static unsigned calls;
static std::uint8_t sample;
extern "C" void record_sample(std::uint8_t v) { ++calls; sample = v; }
)CPP";
    const std::string body = R"CPP(
for (unsigned epoch = 0; epoch < 2; ++epoch) {
    model.init();
    calls = 0;
    unsigned steps = 0;
    std::map<unsigned, unsigned> previousFires;
    const auto step = [&]() {
        model.step();
        const auto counters = model.perf_counters();
        ++steps;
        assert(counters.evalCount == steps && counters.totalRoundCount == steps &&
               counters.round1Count == steps && counters.round2Count == 0);
        model.dump_runtime_profile();
        std::ifstream profile("profile.tsv");
        std::string header, phase;
        assert(std::getline(profile, header) && header.starts_with("supernode_id\tphase\tfires\t"));
        unsigned id, fires;
        std::uint64_t ticks;
        while (profile >> id >> phase >> fires >> ticks) {
            assert(phase == "Compute" && fires >= previousFires[id] && fires - previousFires[id] <= 1);
            previousFires[id] = fires;
        }
        assert(profile.eof() && !previousFires.empty());
    };
    model.en = model.observe = true;
    model.data = 0x21; model.addr = 3;
    step();
    assert(calls == 1 && sample == 0 && model.next_plus_one == 0x22 && model.prior == 0 && model.row == 0x20);
    model.data = 0xa7;
    step();
    assert(calls == 2 && sample == 0x21 && model.next_plus_one == 0xa8 && model.prior == 0x21 && model.row == 0xa1);
    step();
    assert(calls == 3 && sample == 0xa7 && model.row == 0xa7);
    step();
    assert(calls == 4 && sample == 0xa7 && model.row == 0xa7);

    model.en = false; model.observe = false; model.swap = true;
    step();
    model.en = true; model.swap = false; model.data = 0x09;
    step();
    assert(model.next_plus_one == 0x0a && model.prior == 0xa7);
    model.en = false; model.swap = true;
    step();
    assert(model.next_plus_one == 0xa8 && model.prior == 0x09);
    step();
    assert(model.next_plus_one == 0x0a && model.prior == 0xa7);

    const auto row = model.row;
    model.reset = true;
    assert(calls == 4);
    step();
    assert(calls == 4 && model.row == row);
    model.reset = false;
    step();
    assert(calls == 4 && model.row == row);
}

model.init();
model.addr = 3;
model.step();
assert(model.untouched == 0x5a && model.row == 0);
model.en = true;
model.swap = true;
model.restore_row = true;
model.data = 0xff;
const auto beforeCancellation = model.perf_counters();
model.step();
const auto afterCancellation = model.perf_counters();
assert(afterCancellation.touchedWriteCount >= beforeCancellation.touchedWriteCount + 5);
assert(afterCancellation.touchedScalarStateCount == beforeCancellation.touchedScalarStateCount);
assert(model.next_plus_one == 1 && model.prior == 0 && model.row == 0 && model.untouched == 0x5a);
model.step();
const auto afterQuietStep = model.perf_counters();
// The clocked DPI owner still runs even when observe is disabled.
assert(afterQuietStep.computeBatchExecCount == afterCancellation.computeBatchExecCount + 1);
assert(afterQuietStep.touchedWriteCount == afterCancellation.touchedWriteCount);

model.init();
model.resettable_en = true;
model.data = 42;
model.reset_addr = 1;
model.step();
assert(model.resettable_out == 42 && model.resettable_row == 42 && model.resettable_untouched == 0);
model.reset = true;
model.step();
assert(model.resettable_out == 0 && model.resettable_row == 0xf2 && model.resettable_untouched == 0);
const auto resetWriteCount = model.perf_counters().touchedScalarStateCount;
model.data = 17;
model.step();
assert(model.resettable_out == 0 && model.perf_counters().touchedScalarStateCount == resetWriteCount);
assert(model.resettable_row == 0xf1 && model.resettable_untouched == 0);
model.reset_addr = 4;
model.data = 19;
model.step();
assert(model.resettable_out == 0 && model.resettable_row == 19 && model.resettable_untouched == 0);
model.reset = false;
model.data = 23;
model.step();
assert(model.resettable_out == 23 && model.resettable_row == 23 && model.resettable_untouched == 0);
)CPP";
    manualCase(fixture.design, fixture.session, "single-clock-next", 16, support, body, false,
               {{"inline-supernodes", "on"}, {"compact-supernode-expressions", "off"},
                {"compact-next-arrays", "off"}, {"compact-compute-dispatch", "off"}}, true);
    manualCase(fixture.design, fixture.session, "single-clock-next-no-inline", 64, support, body, false,
               {{"inline-supernodes", "off"}}, true);
    manualCase(fixture.design, fixture.session, "single-clock-next-grouped", 64, support, body, false,
               {{"inline-supernodes", "off"}, {"compact-next-arrays", "on"},
                {"small-next-array-bytes", "512"}}, true);
    const auto grouped = generatedCpp(artifact("single-clock-next-grouped") / "model");
    require(grouped.find("scalar_next_dirty_") != std::string::npos,
            "Grouped single-clock writes must track their dirty lanes");
    const auto generated = generatedCpp(artifact("single-clock-next") / "model");
    require(generated.find("previous_clock") == std::string::npos,
            "Single-clock model retained clock history");
    require(generated.find("compute_partition_pending_bits = next_active_bits;") != std::string::npos &&
            generated.find("next_array_dirty") == std::string::npos &&
            generated.find("p_commit_scalars();") != std::string::npos,
            "Single-clock Commit must publish staged scalars and hand off the next bitmap");
    const std::regex step(R"REGEX(void GrhSIM_top::step\(\)\s*\{([^}]*)\})REGEX");
    std::smatch wrapper;
    require(std::regex_search(generated, wrapper, step), "Missing generated step body");
    const auto sequence = wrapper[1].str();
    std::size_t position = 0;
    for (const auto* call : {"p_input();", "p_compute();", "p_commit();", "p_output();"}) {
        const auto next = sequence.find(call, position);
        require(next != std::string::npos && sequence.find(call, next + 1) == std::string::npos,
                "Single-clock step must call each phase in order exactly once");
        position = next + 1;
    }
}

void testSingleClockGroupedNextFanout() {
    namespace grh = ::wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    auto& graph = fixture.graph;
    graph.setMetadata("firrtl.version", std::string("3.2.0"));
    const auto clock = fixture.input("clock");
    fixture.input("reset");
    const auto enable = fixture.input("enable");
    const auto first = fixture.input("first", 8), second = fixture.input("second", 8);
    const auto q = fixture.state("first_state", 8), r = fixture.state("second_state", 8);
    const auto writeQ = fixture.write(grh::registerWritePort, q, {enable, first, clock});
    const auto writeR = fixture.write(grh::registerWritePort, r, {enable, second, clock});
    for (const auto writer : {writeQ, writeR})
        graph.setAttr(writer, "firrtl.clockOperand", int64_t{2});
    const auto oldQ = fixture.read(q), oldR = fixture.read(r);
    graph.bindOutputPort("first_current", fixture.read(q));
    graph.bindOutputPort("second_current", fixture.read(r));
    const auto adderInput = fixture.input("adder_input", 8);
    const auto captureEnable = fixture.input("capture_enable");
    std::vector<::wolvrix::lib::core::OperationId> captureWriters;
    for (unsigned i = 0; i < 80; ++i) {
        const auto operand = i == 64 || i == 72 ? oldQ : i == 79 ? oldR : adderInput;
        const auto increment = fixture.input("increment_" + std::to_string(i), 8);
        const auto output = fixture.compute(grh::add, Fixture::type(8), {operand, increment});
        const auto captured = fixture.state("captured_" + std::to_string(i), 8);
        if (i == 79) graph.bindOutputPort("last_captured", fixture.read(captured));
        const auto writer = fixture.write(grh::registerWritePort, captured, {captureEnable, output, clock});
        graph.setAttr(writer, "firrtl.clockOperand", int64_t{2});
        captureWriters.push_back(writer);
    }
    run(fixture.design, "event-exemption", fixture.session);
    fixture.convert();
    run(fixture.design, "event-free-activity-partition", fixture.session);

    // Isolate the three readers in bytes 8, 9, and 10 of the activation
    // bitmap, with the last byte partial. The first two subscribe to q.
    std::vector<std::string> order{"write"};
    for (const auto op : graph.operations()) {
        const auto partition = owner(graph, op);
        if (partition.size() != 3 || partition.front() != "compute") continue;
        graph.setAttr(op, sim::kPartition, Owner{"compute", order.front(), partition.back()});
    }
    for (std::size_t i = 0; i < captureWriters.size(); ++i) {
        order.push_back("read_" + std::to_string(i));
        const auto writer = captureWriters[i];
        const auto sum = graph.valueDef(graph.opOperands(writer).back());
        graph.setAttr(sum, sim::kPartition, Owner{"compute", order.back(), "node"});
        graph.setAttr(writer, sim::kPartition, Owner{"compute", order.back(), "node"});
    }
    setTestComputeOrder(fixture, std::move(order));
    const std::string body = R"CPP(
model.init();
model.enable = true;
model.step();
assert(model.first_current == 0 && model.second_current == 0);
const auto before = model.perf_counters();
model.second = 23;
model.step();
const auto afterWrite = model.perf_counters();
assert(afterWrite.touchedScalarStateCount == before.touchedScalarStateCount + 1);
assert(model.first_current == 0 && model.second_current == 23);
model.step();
assert(model.perf_counters().computeBatchExecCount == afterWrite.computeBatchExecCount + 1);
model.first = 11;
model.step();
const auto afterSecondWrite = model.perf_counters();
assert(afterSecondWrite.touchedScalarStateCount == afterWrite.touchedScalarStateCount + 1);
assert(model.first_current == 11 && model.second_current == 23);
model.step();
assert(model.perf_counters().computeBatchExecCount == afterSecondWrite.computeBatchExecCount + 2);

// The last captured state is in the final, partial word of group flags.
model.capture_enable = true;
model.increment_79 = 2;
model.step();
assert(model.last_captured == 25);
)CPP";
    const std::string label = "single-clock-grouped-next-fanout";
    manualCase(fixture.design, fixture.session, label, 64, "", body, false,
               {{"inline-supernodes", "off"}}, true);
    const auto generated = generatedCpp(artifact(label) / "model");
    require(generated.find("p_commit_scalars();") != std::string::npos &&
            generated.find("activation_masks[]") != std::string::npos &&
            generated.find("activation_targets[]") != std::string::npos,
            "Scalar Commit must read activation masks and targets from tables");
    require(generated.find("copy_next_") == std::string::npos &&
            generated.find("activate_next_word(") == std::string::npos,
            "Scalar Commit retained generated copy or activation calls");
}

void testSingleClockChangeDrivenTasks() {
    namespace core = ::wolvrix::lib::core;
    namespace grh = ::wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    auto& graph = fixture.graph;
    graph.setMetadata("firrtl.version", std::string("6.0.0"));
    const auto clock = fixture.input("clock");
    fixture.input("reset");
    const auto enable = fixture.input("enable"), data = fixture.input("data", 8);
    const auto observed = fixture.compute(grh::add, Fixture::type(8), {data, fixture.constant(8, "8'd1")});
    const auto probe = fixture.input("probe"), arm = fixture.input("arm");
    const auto failure = fixture.compute(grh::bitAnd, Fixture::type(1), {probe, arm});
    const auto literal = [&](std::string value) {
        const auto text = fixture.compute(grh::constant,
            {core::ValueType::String, 1, false, core::LogicDomain::TwoState, {}}, {});
        graph.setAttr(graph.valueDef(text), "constValue", std::move(value));
        return text;
    };
    const auto print = fixture.task("write", {enable, literal("%0d\n"), observed, clock}, {"posedge"});
    graph.setAttr(print, "firrtl.effectKind", std::string("printf"));
    const auto fatal = fixture.task("fatal",
        {failure, fixture.constant(32, "32'd0"), literal("expected failure"), clock}, {"posedge"});
    auto& tree = graph.getOrCreateSemanticTree("source", "top", "top");
    graph.addSemanticNode({0, tree.root(), "conditions_and_tasks",
                           {graph.valueDef(observed), graph.valueDef(failure), print, fatal}, {observed, failure}});

    run(fixture.design, "event-exemption", fixture.session);
    run(fixture.design, "grh-to-grhsim", fixture.session);
    run(fixture.design, "event-free-activity-partition", fixture.session,
        {"-change-driven-system-tasks=1"});
    const auto partition = owner(graph, print).at(1);
    require(owner(graph, graph.valueDef(observed)).at(1) == partition &&
            owner(graph, graph.valueDef(failure)).at(1) == partition && owner(graph, fatal).at(1) == partition,
            "Change-driven tasks and their combinational logic must share a Compute supernode");
    const std::string support = R"CPP(
#include <cstdlib>
#include <sstream>
static bool expectFatal = false;
)CPP";
    const std::string body = R"CPP(
assert(std::atexit([] { if (!expectFatal) std::abort(); }) == 0);
model.init();
std::ostringstream output;
auto* previous = std::cout.rdbuf(output.rdbuf());
model.enable = true;
model.data = 7;
model.step();
assert(output.str() == "8\n");
const auto before = model.perf_counters().computeBatchExecCount;
model.step();
assert(output.str() == "8\n" && model.perf_counters().computeBatchExecCount == before);
model.probe = true;
model.step();
assert(output.str() == "8\n8\n");
model.enable = false;
model.data = 19;
model.step();
assert(output.str() == "8\n8\n");
model.enable = true;
model.step();
assert(output.str() == "8\n8\n20\n");
std::cout.rdbuf(previous);
expectFatal = true;
model.arm = true;
model.step();
std::abort();
)CPP";
    manualCase(fixture.design, fixture.session, "single-clock-change-driven-tasks", 64, support, body, false, {}, true);
}

void testSingleClockNextAfterDpiException() {
    namespace grh = ::wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    auto& graph = fixture.graph;
    graph.setMetadata("firrtl.version", std::string("3.2.0"));
    const auto clock = fixture.input("clock");
    fixture.input("reset");
    const auto writeEnable = fixture.input("write_enable");
    const auto overrideEnable = fixture.input("override_enable");
    const auto captureEnable = fixture.input("capture_enable");
    const auto interrupt = fixture.input("interrupt");
    const auto data = fixture.input("data", 8);
    const auto overrideData = fixture.input("override_data", 8);
    const auto select = fixture.input("select_array");
    const auto addr = fixture.input("address", 10);
    const auto state = fixture.state("staged", 8);
    const auto captured = fixture.state("captured", 8);
    const auto table = fixture.state("staged_table", 8192, {512, 2});
    const auto direct = fixture.state("direct_table", 64, {8});
    const auto capturedTable = fixture.state("captured_table", 8);
    const auto capturedDirect = fixture.state("captured_direct", 8);
    const auto lastCell = fixture.constant(1, "1'b1");
    const auto firstCell = fixture.constant(1, "1'b0");
    const auto current = fixture.read(state);
    const auto write = fixture.write(grh::registerWritePort, state, {writeEnable, data, clock});
    const auto overrideWrite = fixture.write(grh::registerWritePort, state, {overrideEnable, overrideData, clock});
    const auto capture = fixture.write(grh::registerWritePort, captured, {captureEnable, current, clock});
    for (const auto op : {write, overrideWrite, capture}) graph.setAttr(op, "firrtl.clockOperand", int64_t{2});
    const auto writeCell = fixture.write(grh::registerWriteArrayPort, table,
                                         {writeEnable, addr, lastCell, data, clock});
    const auto writeMasked = fixture.write(grh::registerWriteArrayMaskPort, table,
        {writeEnable, addr, firstCell, data, fixture.constant(8, "8'h0f"), clock});
    const auto row6 = fixture.constant(9, "9'd6");
    const auto writeFixedRow = fixture.write(grh::registerWriteArrayPort, table,
        {writeEnable, row6, lastCell, data, clock});
    const auto directEnable = fixture.input("direct_enable");
    const auto directWrite = fixture.write(grh::registerWriteArrayPort, direct, {directEnable, addr, data, clock});
    const auto row4 = fixture.constant(9, "9'd4");
    const auto tableRead = fixture.read(table, {row4, lastCell});
    const auto directRead = fixture.read(direct, {row4});
    const auto captureTable = fixture.write(grh::registerWritePort, capturedTable,
        {captureEnable, tableRead, clock});
    const auto captureDirect = fixture.write(grh::registerWritePort, capturedDirect,
        {captureEnable, directRead, clock});
    for (const auto op : {writeCell, writeMasked, writeFixedRow, directWrite, captureTable, captureDirect})
        graph.setAttr(op, "firrtl.clockOperand", int64_t(graph.opOperands(op).size() - 1));
    graph.bindOutputPort("published", fixture.read(state));
    graph.bindOutputPort("snapshot", fixture.read(captured));
    graph.bindOutputPort("array_cell", fixture.read(table, {addr, lastCell}));
    graph.bindOutputPort("masked_cell", fixture.read(table, {addr, firstCell}));
    graph.bindOutputPort("zero_row", fixture.read(table, {firstCell, lastCell}));
    graph.bindOutputPort("fixed_row", fixture.read(table, {row6, lastCell}));
    graph.bindOutputPort("early_row", tableRead);
    graph.bindOutputPort("direct_row", directRead);
    graph.bindOutputPort("latched_table", fixture.read(capturedTable));
    graph.bindOutputPort("latched_direct", fixture.read(capturedDirect));
    const auto arrayType = Fixture::type(24, {24});
    const auto leftArray = graph.createValue(graph.internSymbol("left_array"), arrayType);
    const auto rightArray = graph.createValue(graph.internSymbol("right_array"), arrayType);
    graph.bindInputPort("left_array", leftArray);
    graph.bindInputPort("right_array", rightArray);
    graph.bindOutputPort("selected", fixture.compute(grh::mux, arrayType, {select, leftArray, rightArray}));

    constexpr auto callback = "interrupt_single_clock_compute";
    const auto imported = graph.createOperation(grh::dpicImport, graph.internSymbol(callback));
    graph.setAttr(imported, "argsName", std::vector<std::string>{});
    graph.setAttr(imported, "argsDirection", std::vector<std::string>{});
    graph.setAttr(imported, "argsWidth", std::vector<int64_t>{});
    graph.setAttr(imported, "argsSigned", std::vector<bool>{});
    graph.setAttr(imported, "hasReturn", false);
    const auto dpi = graph.createOperation(grh::dpicCall);
    graph.addOperand(dpi, interrupt);
    graph.addOperand(dpi, clock);
    graph.setAttr(dpi, "eventEdge", std::vector<std::string>{"posedge"});
    graph.setAttr(dpi, "targetImportSymbol", std::string(callback));

    run(fixture.design, "event-exemption", fixture.session);
    fixture.convert();
    run(fixture.design, "event-free-activity-partition", fixture.session);
    // The table reads precede the writer, but its writes must remain staged
    // because the later callback can interrupt Compute before Commit.
    for (const auto op : graph.operations()) {
        const auto path = owner(graph, op);
        if (path.empty() || path.front() != "compute") continue;
        const auto* partition = "capture";
        if (op == write || op == overrideWrite || op == writeCell || op == writeMasked || op == writeFixedRow)
            partition = "write";
        else if (op == dpi) partition = "callback";
        else if (op == directWrite) partition = "direct_write";
        else if (op == captureTable || op == captureDirect || op == graph.valueDef(tableRead) ||
                 op == graph.valueDef(directRead) || graph.opKind(op) == grh::constant)
            partition = "table_read";
        graph.setAttr(op, sim::kPartition, Owner{"compute", partition, "node"});
    }
    setTestComputeOrder(fixture, {"table_read", "write", "callback", "direct_write", "capture"});

    const std::string support = R"CPP(
struct CallbackError {};
extern "C" void interrupt_single_clock_compute() { throw CallbackError{}; }
)CPP";
    const std::string body = R"CPP(
model.init();
model.capture_enable = true;
model.left_array[0] = true;
model.right_array[23] = true;
model.step();
assert(model.published == 0 && model.snapshot == 0);
assert(!model.selected[0] && model.selected[23]);
model.select_array = true;

model.write_enable = true;
model.interrupt = true;
model.override_data = 117;
for (unsigned value : {17u, 23u, 91u}) {
    model.data = value;
    model.address = value == 17 ? 4 : 5;
    model.override_enable = value == 91;
    try {
        model.step();
        assert(false);
    } catch (const CallbackError&) {
        assert(model.published == 0 && model.snapshot == 0);
        assert(model.array_cell == 0 && model.masked_cell == 0 && model.early_row == 0);
        assert(model.fixed_row == 0);
        assert(model.direct_row == 0 && model.latched_table == 0 && model.latched_direct == 0);
    }
}

model.write_enable = false;
model.override_enable = false;
model.interrupt = false;
model.step();
assert(model.published == 117 && model.snapshot == 0);
assert(model.array_cell == 91 && model.masked_cell == 11 && model.early_row == 17);
assert(model.fixed_row == 91);
assert(model.selected[0] && !model.selected[23]);
model.step();
assert(model.published == 117 && model.snapshot == 117);
assert(model.latched_table == 17);

model.address = 513;
model.write_enable = true;
model.data = 99;
model.step();
assert(model.array_cell == 0 && model.masked_cell == 0 && model.early_row == 17);
assert(model.fixed_row == 99);
model.address = 5;
model.write_enable = false;
model.step();
assert(model.array_cell == 91 && model.masked_cell == 11);

// On the resumed Compute, a writer after the callback publishes a new
// activation. Recovery of earlier staged copies must preserve it.
model.interrupt = true;
model.direct_enable = true;
model.address = 4;
model.data = 73;
try {
    model.step();
    assert(false);
} catch (const CallbackError&) {
    assert(model.direct_row == 0 && model.latched_direct == 0);
}
model.interrupt = false;
model.step();
assert(model.direct_row == 73 && model.latched_direct == 0);
model.direct_enable = false;
model.step();
assert(model.latched_direct == 73);

// Restore the committed scalar with the later writer, clearing its dirty bit.
model.capture_enable = false;
model.write_enable = true;
model.override_enable = true;
model.override_data = model.published;
model.address = 0;
model.data = 0x35;
const auto committed = model.published;
const auto beforeCancellation = model.perf_counters();
model.step();
assert(model.published == committed && model.zero_row == 0x35 && model.masked_cell == 0x05);
assert(model.perf_counters().touchedScalarStateCount == beforeCancellation.touchedScalarStateCount);

model.override_enable = false;
model.address = 512;
model.data = 0xbe;
const auto beforeOutOfBounds = model.perf_counters();
model.step();
assert(model.published == 0xbe && model.array_cell == 0 && model.zero_row == 0x35);
// Only the scalar and fixed-row writer are valid at this address.
assert(model.perf_counters().touchedWriteCount == beforeOutOfBounds.touchedWriteCount + 2);

model.write_enable = false;
model.address = 0;
model.data = 0xff;
const auto beforeDisabled = model.perf_counters();
model.step();
assert(model.published == 0xbe && model.zero_row == 0x35 && model.masked_cell == 0x05);
assert(model.perf_counters().touchedWriteCount == beforeDisabled.touchedWriteCount);
assert(model.perf_counters().touchedScalarStateCount == beforeDisabled.touchedScalarStateCount);

model.init();
model.address = 5;
model.step();
assert(model.array_cell == 0 && model.masked_cell == 0 && model.early_row == 0);
)CPP";
    manualCase(fixture.design, fixture.session, "single-clock-next-after-dpi-exception", 64, support, body, false,
               {{"inline-supernodes", "off"}}, true);
    const std::string label = "single-clock-compact-next-arrays";
    manualCase(fixture.design, fixture.session, label, 64, support, body, false,
               {{"inline-supernodes", "off"}, {"compact-next-arrays", "on"}}, true);
    manualCase(fixture.design, fixture.session, "single-clock-grouped-next-after-dpi-exception", 64, support, body, false,
               {{"compact-next-arrays", "on"}}, true);
    const std::string bitmapLabel = "single-clock-bitmap-next-after-dpi-exception";
    manualCase(fixture.design, fixture.session, bitmapLabel, 64, support, body, false,
               {{"inline-supernodes", "off"}, {"compact-next-arrays", "on"},
                {"small-next-array-bytes", "512"}, {"bitmap-next-array-rows", "on"}}, true);
    const std::string arrayGroupLabel = "single-clock-array-group-after-dpi-exception";
    manualCase(fixture.design, fixture.session, arrayGroupLabel, 64, support, body, false,
               {{"inline-supernodes", "off"}, {"compact-next-arrays", "on"},
                {"small-next-array-bytes", "1024"}}, true);
    const auto stats = readFile(artifact(label) / "model/commit-stats.json");
    require(stats.find("\"in_place_next_arrays\": 1") != std::string::npos &&
            stats.find("\"row_tracked_next_arrays\": 1") != std::string::npos &&
            stats.find("\"direct_small_array_muxes\": 1") != std::string::npos,
            "Single-clock array fixture missed the indexed row or direct mux path");
    const auto bitmapStats = readFile(artifact(bitmapLabel) / "model/commit-stats.json");
    require(bitmapStats.find("\"bitmap_next_array_states\": 1") != std::string::npos &&
            bitmapStats.find("\"constant_array_row_marks\": 1") != std::string::npos,
            "Interrupted array fixture must exercise dynamic and fixed row bitmaps");
    const auto groupedStats = readFile(artifact(arrayGroupLabel) / "model/commit-stats.json");
    require(groupedStats.find("\"grouped_array_next_states\": 1") != std::string::npos &&
            groupedStats.find("\"row_tracked_next_arrays\": 0") != std::string::npos,
            "The byte threshold must include an array of the same size");
}

void testSingleClockFirrtlResetAndDivider() {
    namespace core = ::wolvrix::lib::core;
    namespace grh = ::wolvrix::lib::dialect::grh;
    namespace ingest = ::wolvrix::lib::ingest;
    const auto source = artifact("single-clock-reset-divider.fir");
    std::ofstream(source) << R"FIR(FIRRTL version 6.0.0
circuit top :
  module State :
    input clock : Clock
    input reset : UInt<1>
    input gate : UInt<1>
    input data : UInt<4>
    input wen : UInt<1>
    output async_out : UInt<4>
    output sync_out : UInt<4>
    output local_out : UInt<4>
    output div_out : UInt<1>
    output count_out : UInt<4>
    output mem_out : UInt<4>
    node gated = asClock(and(asUInt(clock), gate))
    reg pipe : UInt<1>, clock
    connect pipe, reset
    regreset async_q : UInt<4>, gated, asAsyncReset(reset), UInt<4>(5)
    connect async_q, data
    regreset sync_q : UInt<4>, gated, pipe, UInt<4>(7)
    connect sync_q, data
    regreset reset_pipe : UInt<1>, clock, asAsyncReset(reset), UInt<1>(1)
    connect reset_pipe, UInt<1>(0)
    regreset local_q : UInt<4>, clock, reset_pipe, UInt<4>(6)
    connect local_q, data
    reg div : UInt<1>, clock
    connect div, not(div)
    reg derived : UInt<4>, asClock(div)
    connect derived, tail(add(derived, UInt<4>(1)), 1)
    mem m :
      data-type => UInt<4>
      depth => 2
      reader => r
      writer => w
      read-latency => 1
      write-latency => 1
      read-under-write => old
    connect m.r.addr, UInt<1>(0)
    connect m.r.clk, clock
    connect m.r.en, UInt<1>(1)
    connect m.w.addr, UInt<1>(0)
    connect m.w.clk, clock
    connect m.w.en, wen
    connect m.w.data, data
    connect m.w.mask, UInt<1>(1)
    connect async_out, async_q
    connect sync_out, sync_q
    connect local_out, local_q
    connect div_out, div
    connect count_out, derived
    connect mem_out, m.r.data
  public module top :
    input clock : Clock
    input reset : UInt<1>
    input gate : UInt<1>
    input data : UInt<4>
    input wen : UInt<1>
    output async_out : UInt<4>
    output sync_out : UInt<4>
    output local_out : UInt<4>
    output div_out : UInt<1>
    output count_out : UInt<4>
    output mem_out : UInt<4>
    inst s of State
    connect s.clock, clock
    connect s.reset, reset
    connect s.gate, gate
    connect s.data, data
    connect s.wen, wen
    connect async_out, s.async_out
    connect sync_out, s.sync_out
    connect local_out, s.local_out
    connect div_out, s.div_out
    connect count_out, s.count_out
    connect mem_out, s.mem_out
)FIR";
    ingest::IngestRequest request;
    request.sources = {{ingest::SourceLanguage::Firrtl, source, "firrtl"}};
    request.tops = {"top"};
    request.firrtl.invalidPolicy = ingest::FirrtlInvalidPolicy::Zero;
    request.firrtl.initPolicy = ingest::FirrtlInitPolicy::Zero;
    auto parsed = ingest::readSources(request);
    if (!parsed.success()) {
        std::string message = "Single-clock FIRRTL fixture ingest failed";
        for (const auto& entry : parsed.diagnostics) message += "\n" + entry.message;
        throw std::runtime_error(message);
    }
    const auto checkAnnotations = [&](const core::Graph& graph) {
        std::size_t plainWriters = 0, asyncWriters = 0, syncResets = 0, pipelineWriters = 0;
        for (const auto op : graph.operations()) {
            if (!grh::isRegisterWritePortKind(graph.opKind(op))) continue;
            const auto args = graph.opOperands(op);
            const auto edges = core::readAttribute<std::vector<std::string>>(graph, op, "eventEdge");
            const auto clock = core::readAttribute<int64_t>(graph, op, "firrtl.clockOperand");
            const auto reset = core::readAttribute<int64_t>(graph, op, "firrtl.asyncResetOperand");
            const auto resetKind = core::readAttribute<std::string>(graph, op, "firrtl.resetWriter");
            require(edges && edges->size() == (reset ? 2 : 1) &&
                    clock == static_cast<int64_t>(args.size() - edges->size()) &&
                    std::ranges::all_of(*edges, [](const auto& edge) { return edge == "posedge"; }),
                    "FIRRTL writer has an incomplete clock/reset event annotation");
            if (reset) {
                ++asyncWriters;
                require(*reset == *clock + 1, "Asynchronous writer lost its reset slot");
            } else if (resetKind == "sync") {
                ++syncResets;
            } else {
                ++plainWriters;
            }
            const auto state = graph.findOperation(*core::readAttribute<std::string>(graph, op, "regSymbol"));
            if (core::readAttribute<bool>(graph, state, "firrtl.memoryPipeline") == true) ++pipelineWriters;
        }
        require(plainWriters >= 5 && asyncWriters == 4 && syncResets == 2 && pipelineWriters >= 1,
                "FIRRTL fixture did not cover its intended annotated writer kinds");
    };
    auto& design = *parsed.design;
    checkAnnotations(*design.findGraph("State"));
    core::SessionStore session;
    run(design, "hier-flatten", session);
    checkAnnotations(*design.findGraph("top"));
    auto general = design.clone();
    core::SessionStore generalSession;
    for (const auto name : {"grh-to-grhsim", "split-event-output", "activity-partition", "split-compute-nba"})
        run(general, name, generalSession);
    run(design, "event-exemption", session);
    run(design, "grh-to-grhsim", session);
    run(design, "event-free-activity-partition", session);
    const auto& partitioned = *design.findGraph("top");
    const auto computeOrder = std::get<std::vector<std::string>>(*partitioned.metadata(sim::kComputePartitionOrder));
    std::unordered_map<core::OperationId, std::size_t, core::OperationIdHash> normalOwners;
    std::vector<std::pair<core::OperationId, std::size_t>> resetOwners;
    for (const auto op : partitioned.operations()) {
        if (!::wolvrix::lib::dialect::grhsim::isWriter(partitioned.opKind(op))) continue;
        const auto state = ::wolvrix::lib::dialect::grhsim::writerTarget(partitioned, op);
        const auto partition = owner(partitioned, op).at(1);
        const auto position = std::ranges::find(computeOrder, partition);
        require(position != computeOrder.end(), "FIRRTL state writer is missing from Compute order");
        const auto ordinal = static_cast<std::size_t>(position - computeOrder.begin());
        if (core::readAttribute<std::string>(partitioned, op, "firrtl.resetWriter")) {
            require(partition.starts_with(sim::kResetPartitionPrefix), "FIRRTL reset did not enter a reset supernode");
            resetOwners.emplace_back(state, ordinal);
        } else {
            require(!partition.starts_with(sim::kResetPartitionPrefix), "Ordinary write entered a reset supernode");
            normalOwners.emplace(state, ordinal);
        }
    }
    require(resetOwners.size() == 4, "Expected four separated FIRRTL reset writers");
    for (const auto& [state, ordinal] : resetOwners)
        require(normalOwners.at(state) < ordinal, "Reset supernode must follow the ordinary writer");
    core::EmitDiagnostics diagnostics;
    core::EmitOptions options;
    const auto pairingOutput = artifact("single-clock-emitter-pairing");
    std::filesystem::remove_all(pairingOutput);
    options.attributes = {{"waveform", "none"}};
    core::EmitDiagnostics expectedRejection;
    emit::GrhSimSingleClockCpuStCpp singleEmitter(&expectedRejection);
    emit::GrhSimCpuStCpp genericEmitter(&diagnostics);
    options.session = &generalSession;
    options.outputDir = (pairingOutput / "general-rejected").string();
    require(!singleEmitter.emit(general, options).success, "General GRHSIM partition entered the single-clock emitter");
    options.outputDir = (pairingOutput / "general").string();
    if (!genericEmitter.emit(general, options).success) {
        std::string message = "General GRHSIM partition could not use the general emitter";
        for (const auto& entry : diagnostics.messages()) message += "\n" + entry.message;
        throw std::runtime_error(message);
    }
    options.session = &session;
    options.outputDir = (pairingOutput / "single-rejected").string();
    require(!genericEmitter.emit(design, options).success,
            "Single-clock GRHSIM partition entered the general emitter");
    const std::string body = R"CPP(
model.init();
unsigned cycle = 0;
const auto step = [&](unsigned asyncValue, unsigned syncValue, unsigned memoryValue) {
    model.step();
    ++cycle;
    assert(model.count_out == cycle && model.div_out == (cycle & 1));
    assert(model.async_out == asyncValue && model.sync_out == syncValue && model.mem_out == memoryValue);
};
model.gate = true; model.wen = true; model.data = 9;
step(9, 9, 0);
model.gate = false; model.wen = false; model.data = 11;
step(9, 9, 9);
model.reset = true;
assert(model.async_out == 9 && model.sync_out == 9);
step(5, 9, 9);
model.gate = true;
step(5, 7, 9);
model.reset = false;
step(11, 7, 9);
step(11, 11, 9);
model.reset = true;
model.reset = false;
step(11, 11, 9);
assert(model.local_out == 11);
model.init();
model.data = 12;
model.reset = true;
model.step();
assert(model.local_out == 6);
model.reset = false;
model.step();
assert(model.local_out == 6);
model.step();
assert(model.local_out == 12);
)CPP";
    manualCase(design, session, "single-clock-reset-divider", 16, "", body, false, {}, true);
}

void testSingleClockMixedWriter() {
    namespace core = ::wolvrix::lib::core;
    namespace grh = ::wolvrix::lib::dialect::grh;
    namespace ingest = ::wolvrix::lib::ingest;
    const auto firrtl = artifact("single-clock-mixed-writer.fir");
    const auto sv = artifact("single-clock-mixed-writer.sv");
    std::ofstream(firrtl) << R"FIR(FIRRTL version 6.0.0
circuit top :
  extmodule SyncRead :
    input clock : Clock
    input en : UInt<1>
    input addr : UInt<8>
    output q : UInt<8>
    defname = SyncRead
  public module top :
    input clock : Clock
    input reset : UInt<1>
    input en : UInt<1>
    input addr : UInt<8>
    output data : UInt<8>
    inst rd of SyncRead
    connect rd.clock, clock
    connect rd.en, en
    connect rd.addr, addr
    connect data, rd.q
)FIR";
    std::ofstream(sv) << R"SV(module ReadModel(input bit clock, input bit en, input bit [7:0] addr,
                                          output bit [7:0] q);
    import "DPI-C" function byte unsigned read_data(input byte unsigned address);
    always @(posedge clock)
        if (en) q <= read_data(addr);
endmodule
)SV";
    ingest::IngestRequest request;
    request.sources = {{ingest::SourceLanguage::Firrtl, firrtl, "firrtl"},
                       {ingest::SourceLanguage::SystemVerilog, sv, "sv"}};
    request.externalBindings.push_back({
        .sourceUnit = "firrtl", .moduleName = "SyncRead",
        .implementation = {ingest::SourceLanguage::SystemVerilog, "sv", "ReadModel", {}}, .ports = {}});
    auto parsed = ingest::readSources(request);
    if (!parsed.success()) {
        std::string message = "Single-clock mixed writer fixture ingest failed";
        for (const auto& entry : parsed.diagnostics) message += "\n" + entry.message;
        throw std::runtime_error(message);
    }
    auto& design = *parsed.design;
    core::SessionStore session;
    run(design, "hier-flatten", session);
    auto& graph = *design.findGraph("top");
    std::size_t writers = 0;
    for (const auto op : graph.operations()) {
        if (!grh::isRegisterWritePortKind(graph.opKind(op))) continue;
        ++writers;
        const auto args = graph.opOperands(op);
        require(core::readAttribute<int64_t>(graph, op, "firrtl.clockOperand") ==
                static_cast<int64_t>(args.size() - 1), "Mixed SV writer lost its clock annotation");
    }
    require(writers == 1, "Mixed writer fixture did not produce the expected SV state write");
    for (const auto name : {"event-exemption", "grh-to-grhsim", "event-free-activity-partition"})
        run(design, name, session);
    const std::string support = R"CPP(
static unsigned calls;
extern "C" std::uint8_t read_data(std::uint8_t address) {
    return address + ++calls;
}
)CPP";
    const std::string body = R"CPP(
model.init();
model.en = true;
model.addr = 32;
model.step();
assert(calls == 1 && model.data == 33);
model.step();
assert(calls == 2 && model.data == 34);
model.en = false;
model.addr = 40;
model.step();
assert(calls == 2 && model.data == 34);
)CPP";
    manualCase(design, session, "single-clock-mixed-writer", 16, support, body, false, {}, true);
}

void testDpiEventSample() {
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto data = fixture.input("data");
    const auto one = fixture.constant(1, "1'b1");
    const auto imported = graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport,
                                                graph.internSymbol("sample_dpi_clock"));
    graph.setAttr(imported, "argsName", std::vector<std::string>{"data"});
    graph.setAttr(imported, "argsDirection", std::vector<std::string>{"input"});
    graph.setAttr(imported, "argsWidth", std::vector<int64_t>{1});
    graph.setAttr(imported, "argsSigned", std::vector<bool>{false});
    graph.setAttr(imported, "hasReturn", true);
    graph.setAttr(imported, "returnWidth", int64_t{1});
    const auto call = fixture.compute(::wolvrix::lib::dialect::grh::op::dpicCall, Fixture::type(1), {one, data});
    graph.setAttr(graph.valueDef(call), "targetImportSymbol", std::string("sample_dpi_clock"));
    const auto captured = fixture.state("captured", 1);
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, captured, {one, one, call});
    graph.bindOutputPort("sample", call);
    graph.bindOutputPort("seen", fixture.read(captured));
    fixture.convert();
    fixture.split();
    partitionEvent(fixture);
    require(count(graph, ::wolvrix::lib::dialect::grhsim::op::dpicCall) == 1, "DPI sample call was duplicated");
    require(::wolvrix::lib::core::readAttribute<bool>(graph, graph.valueDef(call), "grhsim.sampleBoundary") == true,
            "Event did not retain the held DPI sample");
    manualCase(fixture, "dpi-held-event-sample", 16, R"CPP(
static unsigned calls = 0;
extern "C" std::uint8_t sample_dpi_clock(std::uint8_t data) { ++calls; return data; }
)CPP", R"CPP(
model.init();
model.data = true;
model.eval();
assert(calls == 1 && model.sample && !model.seen);
model.eval();
assert(calls == 1 && model.sample && model.seen);
assert(model.perf_counters().totalRoundCount == 3);
model.init();
model.data = true;
model.eval();
assert(calls == 2 && model.sample && !model.seen);
)CPP", false);
}

void testDpiIntegralAliases() {
    Fixture fixture;
    const auto clk = fixture.input("clk"), input = fixture.input("input", 32), io = fixture.input("io", 16);
    const auto signedType = [](int width) { auto type = Fixture::type(width); type.isSigned = true; return type; };
    fixture.graph.setValueLogicalType(io, signedType(16));
    const auto condition = fixture.input("condition", 32);
    const auto imported = fixture.graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport, fixture.graph.internSymbol("test_integral_dpi"));
    fixture.graph.setAttr(imported, "argsName", std::vector<std::string>{"a", "io", "b"});
    fixture.graph.setAttr(imported, "argsDirection", std::vector<std::string>{"input", "inout", "output"});
    fixture.graph.setAttr(imported, "argsWidth", std::vector<int64_t>{32, 16, 8});
    fixture.graph.setAttr(imported, "argsSigned", std::vector<bool>{true, true, true});
    fixture.graph.setAttr(imported, "argsType", std::vector<std::string>{"int", "shortint", "byte"});
    fixture.graph.setAttr(imported, "hasReturn", true);
    fixture.graph.setAttr(imported, "returnType", std::string("longint"));
    fixture.graph.setAttr(imported, "returnWidth", int64_t{64});
    fixture.graph.setAttr(imported, "returnSigned", true);
    const auto call = fixture.graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicCall);
    for (const auto value : {condition, input, io, clk}) fixture.graph.addOperand(call, value);
    fixture.graph.setAttr(call, "targetImportSymbol", std::string("test_integral_dpi"));
    fixture.graph.setAttr(call, "eventEdge", std::vector<std::string>{"posedge"});
    for (const auto& [name, width] : {std::pair{"returned", 64}, {"out", 8}, {"changed", 16}}) {
        const auto value = fixture.graph.createValue(signedType(width));
        fixture.graph.addResult(call, value); fixture.graph.bindOutputPort(name, value);
    }
    fixture.convert(); fixture.split(); partitionEvent(fixture);
    const std::string support = R"CPP(
static unsigned calls = 0;
extern "C" std::int64_t test_integral_dpi(std::int32_t a, std::int16_t *io, std::int8_t *b) {
    ++calls; assert(a == -1234567 && *io == -1234);
    *io = -2345; *b = -123; return -INT64_C(12345678901234);
}
)CPP";
    const std::string body = R"CPP(
for (unsigned epoch = 0; epoch < 3; ++epoch) {
    model.init(); calls = 0;
    model.input = -1234567; model.io = -1234; model.condition = 2;
    model.clk = 0; model.eval(); assert(calls == 0);
    model.clk = 1; model.eval(); assert(calls == 1);
    assert(model.returned == -INT64_C(12345678901234));
    assert(model.out == -123 && model.changed == -2345);
    model.eval(); assert(calls == 1);
    model.clk = 0; model.eval();
    model.condition = 0; model.clk = 1; model.eval(); assert(calls == 1);
}
)CPP";
    for (const auto budget : {16, 1024}) manualCase(fixture, "dpi-aliases-b" + std::to_string(budget), budget, support, body, false);
}

void testDpiMixedTypes() {
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto clk = fixture.input("clk"), enable = fixture.input("enable"), wide = fixture.input("wide", 128);
    const ::wolvrix::lib::core::LogicalType realType{::wolvrix::lib::core::ValueType::Real, 64, false, ::wolvrix::lib::core::LogicDomain::TwoState, {}};
    const ::wolvrix::lib::core::LogicalType stringType{::wolvrix::lib::core::ValueType::String, 0, false, ::wolvrix::lib::core::LogicDomain::TwoState, {}};
    const auto real = graph.createValue(realType), text = graph.createValue(stringType);
    graph.bindInputPort("real", real); graph.bindInputPort("text", text);
    const auto imported = [&](std::string name, std::vector<std::string> directions,
                              std::vector<std::string> kinds, std::vector<int64_t> widths,
                              std::optional<::wolvrix::lib::core::LogicalType> returned) {
        const auto target = graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport, graph.internSymbol(name));
        std::vector<std::string> names;
        for (std::size_t i = 0; i < kinds.size(); ++i) names.push_back("arg" + std::to_string(i));
        graph.setAttr(target, "argsName", names); graph.setAttr(target, "argsDirection", directions);
        graph.setAttr(target, "argsType", kinds); graph.setAttr(target, "argsWidth", widths);
        graph.setAttr(target, "argsSigned", std::vector<bool>(kinds.size(), false));
        graph.setAttr(target, "hasReturn", returned.has_value());
        if (returned) {
            graph.setAttr(target, "returnType", std::string(returned->kind == ::wolvrix::lib::core::ValueType::Real ? "real" : "string"));
            graph.setAttr(target, "returnWidth", int64_t{returned->width});
        }
        const auto call = graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicCall);
        graph.setAttr(call, "targetImportSymbol", name);
        graph.setAttr(call, "eventEdge", std::vector<std::string>{"posedge"});
        graph.addOperand(call, enable);
        return call;
    };
    const auto call = imported("mixed_void", {"output", "input", "inout", "input", "output", "output", "inout", "inout"},
        {"logic", "real", "logic", "string", "real", "string", "real", "string"}, {128, 64, 128, 0, 64, 0, 64, 0}, {});
    for (const auto input : {real, text, wide, real, text, clk}) graph.addOperand(call, input);
    for (const auto& [name, type] : std::vector<std::pair<std::string, ::wolvrix::lib::core::LogicalType>>{
            {"wide_out", Fixture::type(128)}, {"real_out", realType}, {"text_out", stringType},
            {"wide_io", Fixture::type(128)}, {"real_io", realType}, {"text_io", stringType}}) {
        const auto value = graph.createValue(type); graph.addResult(call, value); graph.bindOutputPort(name, value);
    }
    const auto realCall = imported("mixed_real", {"input"}, {"real"}, {64}, realType);
    graph.addOperand(realCall, real); graph.addOperand(realCall, clk);
    const auto realResult = graph.createValue(realType); graph.addResult(realCall, realResult); graph.bindOutputPort("real_return", realResult);
    const auto stringCall = imported("mixed_string", {"input"}, {"string"}, {0}, stringType);
    graph.addOperand(stringCall, text); graph.addOperand(stringCall, clk);
    const auto stringResult = graph.createValue(stringType); graph.addResult(stringCall, stringResult); graph.bindOutputPort("text_return", stringResult);
    fixture.convert(); fixture.split(); partitionEvent(fixture);
    // Preserve the legacy C++ ABI for string returns/output parameters. Input
    // strings are const char*, while output/inout strings use std::string*.
    const std::string support = R"CPP(
static std::string callOrder;
extern "C" void mixed_void(unsigned _BitInt(128)* out, double real, unsigned _BitInt(128)* io,
    const char* text, double* realOut, std::string* textOut, double* realIo, std::string* textIo) {
    callOrder += 'v'; assert(*realIo == real && *textIo == text);
    *out = *io ^ (static_cast<unsigned _BitInt(128)>(1) << 100); *io += 7;
    *realOut = real * 2; *realIo += 0.5; *textOut = std::string(text) + "/out"; *textIo += "/io";
}
extern "C" double mixed_real(double real) { callOrder += 'r'; return real - 0.25; }
extern "C" std::string mixed_string(const char* text) { callOrder += 's'; return std::string(text) + "/return"; }
)CPP";
    const std::string body = R"CPP(
for (unsigned epoch = 0; epoch < 3; ++epoch) {
    model.init(); callOrder.clear();
    model.wide = (static_cast<unsigned _BitInt(128)>(123) << 80) | 19;
    model.real = -2.5; model.text = "mixed"; model.enable = true;
    model.eval(); assert(callOrder.empty());
    model.clk = true; model.eval(); assert(callOrder == "vrs");
    assert(model.wide_out == (model.wide ^ (static_cast<unsigned _BitInt(128)>(1) << 100)));
    assert(model.wide_io == model.wide + 7 && model.real_out == -5.0 && model.real_io == -2.0);
    assert(model.text_out == "mixed/out" && model.text_io == "mixed/io");
    assert(model.real_return == -2.75 && model.text_return == "mixed/return");
    model.eval(); assert(callOrder == "vrs");
    model.clk = false; model.eval(); model.enable = false; model.clk = true; model.eval();
    assert(callOrder == "vrs" && model.text_return == "mixed/return");
}
)CPP";
    for (const auto budget : {16, 1024}) manualCase(fixture, "dpi-mixed-b" + std::to_string(budget), budget, support, body, false);
}

void testWriterPriorityAndDerivedEdges() {
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto clock = fixture.input("ss_clock");
    const auto enableA = fixture.input("ss_enable_a"), enableB = fixture.input("ss_enable_b");
    const auto enableC = fixture.input("ss_enable_c"), address = fixture.input("ss_address", 3);
    const auto dataA = fixture.input("ss_data_a", 8), dataB = fixture.input("ss_data_b", 8);
    const auto dataC = fixture.input("ss_data_c", 8), mask = fixture.input("ss_mask", 8);
    const auto one = fixture.constant(1, "1'b1");
    const auto scalar = fixture.state("small_shadow_scalar", 8);
    const auto whole = fixture.state("small_shadow_whole", 32, {4});
    const auto indexed = fixture.state("small_shadow_indexed", 32, {4});
    const auto gate = fixture.state("small_shadow_gate", 1);
    const auto sampled = fixture.state("small_shadow_sampled", 8), derived = fixture.state("small_shadow_derived", 8);
    const auto lowBit = [&](::wolvrix::lib::core::ValueId value) {
        const auto result = fixture.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, Fixture::type(1), {value});
        graph.setAttr(graph.valueDef(result), "sliceStart", int64_t{0});
        graph.setAttr(graph.valueDef(result), "sliceEnd", int64_t{0});
        return result;
    };
    const std::array<::wolvrix::lib::core::ValueId, 3> enables{enableA, enableB, enableC}, data{dataA, dataB, dataC};
    for (std::size_t i = 0; i < data.size(); ++i) {
        const auto payload = fixture.compute(::wolvrix::lib::dialect::grh::op::arrayCreate, Fixture::type(32, {4}),
            {data[i], data[i], data[i], data[i]});
        fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, whole, {enables[i], payload, clock});
        if (i != 2) {
            fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, scalar, {enables[i], data[i], clock});
            fixture.write(::wolvrix::lib::dialect::grh::op::registerWriteArrayPort, indexed, {enables[i], address, data[i], clock});
            fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, gate, {enables[i], lowBit(data[i]), clock});
        } else {
            fixture.write(::wolvrix::lib::dialect::grh::op::registerWriteMaskPort, scalar, {enables[i], data[i], mask, clock});
            fixture.write(::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort, indexed, {enables[i], address, data[i], mask, clock});
            fixture.write(::wolvrix::lib::dialect::grh::op::registerWriteMaskPort, gate, {enables[i], lowBit(data[i]), lowBit(mask), clock});
        }
    }
    const auto scalarRead = fixture.read(scalar), gateRead = fixture.read(gate);
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, sampled, {one, scalarRead, clock});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, derived, {one, scalarRead, gateRead});
    for (const auto& [name, state] : std::vector<std::pair<std::string, ::wolvrix::lib::core::OperationId>>{
            {"ss_scalar", scalar}, {"ss_whole", whole}, {"ss_indexed", indexed},
            {"ss_gate", gate}, {"ss_sampled", sampled}, {"ss_derived", derived}})
        graph.bindOutputPort(name, fixture.read(state));
    run(fixture.design, "grh-to-grhsim", fixture.session);
    run(fixture.design, "split-event-output", fixture.session);
    partitionEvent(fixture);
    const std::string body = R"CPP(
for (unsigned epoch=0; epoch<3; ++epoch) {
    model.init(); unsigned value=0, whole=0, sampled=0, derived=0;
    std::array<unsigned,4> cells{};
    const auto check = [&] {
        assert(model.ss_scalar==value && model.ss_gate==(value&1));
        assert(model.ss_sampled==sampled && model.ss_derived==derived);
        for (unsigned i=0;i<4;++i) assert(model.ss_whole[i]==whole && model.ss_indexed[i]==cells[i]);
    };
    model.eval(); check();
    const auto pulse = [&](unsigned flags,unsigned a,unsigned b,unsigned c,unsigned bits,unsigned address) {
        model.ss_clock=0; model.ss_enable_a=flags&1; model.ss_enable_b=(flags>>1)&1;
        model.ss_enable_c=(flags>>2)&1; model.ss_data_a=a; model.ss_data_b=b;
        model.ss_data_c=c; model.ss_mask=bits; model.ss_address=address; model.eval(); check();
        const auto old=value; sampled=old;
        if(flags&1) { value=a; whole=a; if(address<4) cells[address]=a; }
        if(flags&2) { value=b; whole=b; if(address<4) cells[address]=b; }
        if(flags&4) {
            value=(value&(~bits&255))|(c&bits); whole=c;
            if(address<4) cells[address]=(cells[address]&(~bits&255))|(c&bits);
        }
        if(!(old&1) && (value&1)) derived=value;
        const auto rounds=model.perf_counters().totalRoundCount;
        model.ss_clock=1; model.eval(); check();
        const auto elapsed=model.perf_counters().totalRoundCount-rounds;
        const auto writes=model.perf_counters().touchedWriteCount;
        model.eval(); check(); assert(model.perf_counters().touchedWriteCount==writes);
        return elapsed;
    };
    assert(pulse(7,0,0,0,0,0)==2); // Same-value valid array writes request another round.
    assert(pulse(7,0,9,0,255,0)==2); // A/B/A restores current without a derived posedge.
    pulse(7,0,7,7,255,0); // A/B/B keeps the pending value and raises the derived gate.
    pulse(4,0,0,99,0,0); // Mask zero preserves scalar, gate and indexed state.
    pulse(7,7,42,7,255,1); // Restoration to current after a different pending value.
    pulse(7,7,40,40,255,2); // Derived gate falls; same-edge sample still sees old 7.
    pulse(7,40,73,73,255,3); // New derived edge observes the committed value 73.
    pulse(4,0,0,162,15,7); // Partial mask; out-of-range indexed write is ignored.
}
)CPP";
    for (const auto budget : {16, 1024})
        manualCase(fixture, "writer-priority-b"+std::to_string(budget), budget, "", body, false);
}

void requireFoldedScalarWriter(const ::wolvrix::lib::core::Graph& graph,
                               ::wolvrix::lib::core::OperationId state) {
    namespace core = ::wolvrix::lib::core;
    namespace grhsim = ::wolvrix::lib::dialect::grhsim;
    namespace grh = ::wolvrix::lib::dialect::grh::op;
    std::vector<core::OperationId> writers;
    for (const auto op : graph.operations()) {
        if (grhsim::isWriter(graph.opKind(op)) && grhsim::writerTarget(graph, op) == state) {
            writers.push_back(op);
        }
    }
    require(writers.size() == 1 && graph.opKind(writers.front()) == grhsim::op::registerWritePort,
            "Folded state must have one unmasked writer");
    const auto writer = writers.front();
    const auto operands = graph.opOperands(writer);
    const auto enableOp = graph.valueDef(operands[1]);
    require(enableOp && graph.opKind(enableOp) == grh::constant,
            "Folded scalar writer must have a constant enable");
    const auto enable = core::readAttribute<std::string>(graph, enableOp, "constValue");
    require(enable == "1'b1" || enable == "1" || enable == "1'h1",
            "Folded scalar writer must have a true enable");
    const auto next = graph.valueDef(operands.back());
    require(next && graph.opKind(next) == grh::mux && owner(graph, next) == owner(graph, writer),
            "Folded next value must remain private to the write supernode");
    require(std::ranges::all_of(graph.valueUsers(operands.back()), [&](const auto& user) {
        return owner(graph, user.operation) == owner(graph, writer);
    }), "Folded next value escaped its write supernode");
}

void testFoldScalarWrites() {
    namespace grh = ::wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto clock = fixture.input("clock");
    const auto first = fixture.input("first"), second = fixture.input("second");
    const auto data = fixture.input("data", 8), replacement = fixture.input("replacement", 8);
    const auto mask = fixture.input("mask", 8);
    const auto q = fixture.state("q", 8), sampled = fixture.state("sampled", 8);
    const auto counter = fixture.state("counter", 8);
    const auto one = fixture.constant(1, "1'b1");
    const auto increment = fixture.constant(8, "8'd1");
    const auto high = fixture.write(grh::registerWriteMaskPort, q, {second, replacement, mask, clock});
    const auto low = fixture.write(grh::registerWritePort, q, {first, data, clock});
    graph.setAttr(high, "writerOrder", int64_t{1});
    graph.setAttr(low, "writerOrder", int64_t{0});
    fixture.write(grh::registerWritePort, sampled, {one, fixture.read(q), clock});
    const auto nextCount = fixture.compute(grh::add, Fixture::type(8), {fixture.read(counter), increment});
    fixture.write(grh::registerWritePort, counter, {one, nextCount, clock});
    fixture.write(grh::registerWritePort, counter, {second, replacement, clock});
    graph.bindOutputPort("q_out", fixture.read(q));
    graph.bindOutputPort("sampled_out", fixture.read(sampled));
    graph.bindOutputPort("counter_out", fixture.read(counter));
    fixture.convert();
    fixture.split();
    run(fixture.design, "activity-partition", fixture.session);
    run(fixture.design, "split-compute-nba", fixture.session, {"-fold-scalar-writes=1"});
    requireFoldedScalarWriter(graph, q);
    requireFoldedScalarWriter(graph, counter);

    manualCase(fixture, "fold-scalar-writes", 1024, "", R"CPP(
for (unsigned epoch = 0; epoch < 2; ++epoch) {
    model.init();
    unsigned value = 0, sampled = 0, counter = 0;
    const auto check = [&] {
        assert(model.q_out == value && model.sampled_out == sampled && model.counter_out == counter);
    };
    const auto pulse = [&](bool first, bool second, unsigned data, unsigned replacement, unsigned mask) {
        model.clock = 0;
        model.first = first;
        model.second = second;
        model.data = data;
        model.replacement = replacement;
        model.mask = mask;
        model.eval();
        check();
        sampled = value;
        if (first) value = data;
        if (second) value = (value & ~mask) | (replacement & mask);
        counter = second ? replacement : (counter + 1) & 255;
        model.clock = 1;
        model.eval();
        check();
        model.eval();
        check();
    };
    pulse(false, false, 0x22, 0x33, 0xff);
    pulse(true, false, 0xaf, 0, 0xff);
    pulse(true, true, 0x7f, 4, 0x0f);
    pulse(false, true, 0, 0xc0, 0xf0);
    pulse(false, true, 0, 0xff, 0);
    pulse(false, false, 0, 0, 0);
    pulse(false, false, 0, 0, 0);
}
)CPP", false);
}

void testFoldFirrtlAsyncReset() {
    namespace core = ::wolvrix::lib::core;
    namespace ingest = ::wolvrix::lib::ingest;
    const auto source = artifact("fold-firrtl-async-reset.fir");
    std::ofstream(source) << R"FIR(FIRRTL version 6.0.0
circuit top :
  public module top :
    input clock : Clock
    input reset : UInt<1>
    input data : UInt<8>
    output q_out : UInt<8>
    regreset q : UInt<8>, clock, asAsyncReset(reset), UInt<8>(37)
    connect q, data
    connect q_out, q
)FIR";
    ingest::IngestRequest request;
    request.sources = {{ingest::SourceLanguage::Firrtl, source, "firrtl"}};
    request.tops = {"top"};
    request.firrtl.invalidPolicy = ingest::FirrtlInvalidPolicy::Zero;
    request.firrtl.initPolicy = ingest::FirrtlInitPolicy::Zero;
    auto parsed = ingest::readSources(request);
    require(parsed.success(), "FIRRTL asynchronous reset fixture ingest failed");
    auto& design = *parsed.design;
    core::SessionStore session;
    for (const auto name : {"hier-flatten", "grh-to-grhsim", "split-event-output", "activity-partition"}) {
        run(design, name, session);
    }
    run(design, "split-compute-nba", session, {"-fold-scalar-writes=1"});
    const auto& graph = *design.findGraph("top");
    requireFoldedScalarWriter(graph, graph.findOperation("q"));
    manualCase(design, session, "fold-firrtl-async-reset", 1024, "", R"CPP(
for (unsigned epoch = 0; epoch < 2; ++epoch) {
    model.init();
    const auto step = [&](bool clock, bool reset, unsigned data, unsigned expected) {
        model.clock = clock;
        model.reset = reset;
        model.data = data;
        model.eval();
        assert(model.q_out == expected);
    };
    step(false, false, 12, 0);
    step(true, false, 12, 12);
    step(true, true, 99, 37);
    step(true, false, 61, 37);
    step(false, false, 61, 37);
    step(true, true, 61, 37);
    step(false, true, 73, 37);
    step(true, true, 73, 37);
    step(false, false, 83, 37);
    step(true, false, 83, 83);
}
)CPP", false, {});
}

void testWritersAcrossEvents() {
    namespace grh = wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    const auto clock = fixture.input("clock"), reset = fixture.input("reset");
    const auto syncReset = fixture.input("sync_reset"), data = fixture.input("data", 8);
    const auto one = fixture.constant(1, "1");
    const auto zero = fixture.constant(8, "0");
    const auto state = fixture.state("state", 8);
    fixture.write(grh::registerWritePort, state, {one, data, clock});
    fixture.write(grh::registerWritePort, state, {syncReset, zero, clock});
    fixture.write(grh::registerWritePort, state, {one, zero, reset});
    fixture.graph.bindOutputPort("out", fixture.read(state));
    fixture.convert(); fixture.split(); partitionEvent(fixture);

    const std::string body = R"CPP(
for (unsigned epoch = 0; epoch < 2; ++epoch) {
    model.init();
    model.data = 23; model.clock = false; model.reset = false; model.sync_reset = false;
    model.eval(); assert(model.out == 0);
    const auto step = [&](bool clock, bool reset, unsigned expected) {
        model.clock = clock; model.reset = reset; model.eval(); assert(model.out == expected);
    };
    step(false, true, 0);
    step(true, false, 23);
    step(false, false, 23);
    const auto before = model.perf_counters().touchedWriteCount;
    step(true, false, 23);
    assert(model.perf_counters().touchedWriteCount == before);
    step(false, true, 0);
    step(true, false, 23);
    model.sync_reset = true;
    step(false, false, 23);
    step(true, false, 0);
    step(false, false, 0);
    step(true, false, 0);
    model.sync_reset = false;
    step(false, false, 0);
    step(true, false, 23);
    model.data = 42;
    step(false, false, 23);
    for (unsigned i = 0; i < 3; ++i) step(false, false, 23);
    step(true, false, 42);
    step(false, false, 42);
    step(true, true, 0);
    step(false, false, 0);
    step(true, false, 42);
}
)CPP";
    manualCase(fixture, "writers-across-events", 1024, "", body, false);
}

void testSharedScalarWrites() {
    namespace grh = wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto clock = fixture.input("clock");
    const auto overrideClock = fixture.input("override_clock");
    const auto enable = fixture.input("enable");
    const auto first = fixture.input("first", 8);
    const auto last = fixture.input("last", 8);
    const auto wordData = fixture.input("word_data", 16);
    const auto bitData = fixture.input("bit_data");
    const auto state = fixture.state("state", 8);
    const auto word = fixture.state("word", 16);
    const auto bit = fixture.state("bit", 1);
    const auto sampled = fixture.state("sampled", 8);
    const auto readsState = fixture.read(state);
    const auto one = fixture.constant(1, "1'b1");
    const auto alternate = fixture.constant(8, "8'h33");
    const auto sampleWrite = fixture.write(grh::registerWritePort, sampled, {one, readsState, clock});
    const auto overrideWrite = fixture.write(grh::registerWritePort, state, {one, alternate, overrideClock});
    const std::array writes{
        fixture.write(grh::registerWritePort, state, {enable, first, clock}),
        fixture.write(grh::registerWritePort, word, {enable, wordData, clock}),
        fixture.write(grh::registerWritePort, bit, {enable, bitData, clock}),
        fixture.write(grh::registerWritePort, state, {enable, last, clock}),
    };
    graph.bindOutputPort("out", readsState);
    graph.bindOutputPort("word_out", fixture.read(word));
    graph.bindOutputPort("bit_out", fixture.read(bit));
    graph.bindOutputPort("sampled_out", fixture.read(sampled));

    fixture.convert();
    fixture.split();
    run(fixture.design, "activity-partition", fixture.session);
    for (const auto op : graph.operations()) {
        const auto path = owner(graph, op);
        if (path.size() == 3 && path[0] == "compute")
            graph.setAttr(op, sim::kPartition, Owner{"compute", "prepare", "node"});
    }
    graph.setAttr(sampleWrite, sim::kPartition, Owner{"compute", "sample", "writer"});
    for (const auto op : writes) graph.setAttr(op, sim::kPartition, Owner{"compute", "group", "writer"});
    graph.setAttr(overrideWrite, sim::kPartition, Owner{"compute", "override", "writer"});
    setTestComputeOrder(fixture, {"prepare", "sample", "override", "group"});
    run(fixture.design, "split-compute-nba", fixture.session, {"-fold-scalar-writes=0"});

    const std::string body = R"CPP(
model.init();
const auto check = [&](unsigned value, unsigned word, bool bit) {
    assert(model.out == value && model.word_out == word && model.bit_out == bit);
};
const auto pulse = [&](bool enabled, unsigned first, unsigned last, unsigned word, bool bit,
                       unsigned groupChanges, unsigned rounds) {
    model.clock = false;
    model.enable = enabled;
    model.first = first;
    model.last = last;
    model.word_data = word;
    model.bit_data = bit;
    model.eval();
    const auto before = model.perf_counters();
    const auto sampled = model.out;
    const auto sampleChanges = unsigned(model.sampled_out != sampled);
    model.clock = true;
    model.eval();
    const auto after = model.perf_counters();
    assert(model.sampled_out == sampled);
    const auto writes = after.touchedWriteCount - before.touchedWriteCount;
    assert(writes >= (enabled ? 4u : 0u));
    assert(after.touchedScalarStateCount - before.touchedScalarStateCount == groupChanges + sampleChanges);
    assert(after.totalRoundCount - before.totalRoundCount == (sampleChanges ? 2 : rounds));
    std::cout << writes << ' ' << after.computeBatchExecCount - before.computeBatchExecCount << '\n';
};
model.eval();
check(0, 0, false);
pulse(false, 7, 12, 450, true, 0, 1);
check(0, 0, false);
pulse(true, 7, 12, 450, true, 4, 2);
check(12, 450, true);
pulse(true, 99, 12, 450, true, 2, 2);
check(12, 450, true);
pulse(true, 12, 12, 450, true, 0, 1);
check(12, 450, true);
model.override_clock = true;
model.eval();
check(0x33, 450, true);
model.override_clock = false;
model.eval();
pulse(true, 14, 17, 65530, false, 4, 2);
check(17, 65530, false);
model.override_clock = true;
model.eval();
check(0x33, 65530, false);
)CPP";
    for (const auto* mode : {"off", "on"}) {
        const bool shared = std::string_view(mode) == "on";
        const auto label = std::string("shared-scalar-writes-") + mode;
        manualCase(fixture, label, 1024, "#include <iostream>", body, false,
                   {{"inline-supernodes", "off"}, {"merge-write-call-guards", "on"},
                    {"shared-scalar-writers", shared ? "all" : ""}});
        const auto cpp = generatedCpp(artifact(label) / "model");
        const bool emittedRun = std::regex_search(cpp, std::regex(R"(write_scalar_run\(0, 4, )"));
        require(emittedRun == shared, "Generated scalar writer disagrees with sharing selection");
    }
    std::ofstream make(artifact("Makefile"), std::ios::app);
    make << "\n.PHONY: compare-shared-scalar-writes\nrun: compare-shared-scalar-writes\n"
         << "compare-shared-scalar-writes: shared-scalar-writes-off shared-scalar-writes-on\n"
         << "\tcmp shared-scalar-writes-off/observations.txt shared-scalar-writes-on/observations.txt\n";
}

void testComputeActivityAcrossBytes() {
    namespace grh = wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    const auto clock = fixture.input("clock");
    const auto enable = fixture.input("enable");
    const auto tailEnable = fixture.input("tail_enable");
    std::vector<wolvrix::lib::core::OperationId> writers;
    for (unsigned index = 0; index < 67; ++index) {
        const auto suffix = std::to_string(index);
        const auto data = fixture.input("d_" + suffix, 8);
        const auto state = fixture.state("state_" + suffix, 8);
        writers.push_back(fixture.write(grh::registerWritePort, state, {index == 66 ? tailEnable : enable, data, clock}));
        fixture.graph.bindOutputPort("q_" + suffix, fixture.read(state));
    }
    fixture.convert(); fixture.split();
    run(fixture.design, "activity-partition", fixture.session);
    for (std::size_t index = 0; index < writers.size(); ++index)
        fixture.graph.setAttr(writers[index], sim::kPartition, Owner{"compute", "writer_" + std::to_string(index), "writer"});
    std::set<std::string> computeOwners;
    for (const auto op : fixture.graph.operations()) {
        const auto path = owner(fixture.graph, op);
        if (path.size() == 3 && path[0] == "compute") computeOwners.emplace(path[1]);
    }
    setTestComputeOrder(fixture, {computeOwners.begin(), computeOwners.end()});
    run(fixture.design, "split-compute-nba", fixture.session);
    const std::string body = R"CPP(
model.init();
model.enable = true;
model.tail_enable = true;
model.eval();
model.clock = true;
model.eval();
const auto first = model.perf_counters().computeBatchExecCount;
assert(first == 67);
model.clock = false;
model.d_0 = 19;
model.d_63 = 37;
model.d_64 = 48;
model.eval();
assert(model.q_0 == 0 && model.q_63 == 0 && model.q_64 == 0);
model.clock = true;
model.eval();
assert(model.q_0 == 19 && model.q_63 == 37 && model.q_64 == 48 && model.q_1 == 0);
assert(model.perf_counters().computeBatchExecCount == first + 3);
model.clock = false;
model.enable = false;
model.d_0 = 97;
model.d_66 = 73;
model.eval();
const auto before_disabled = model.perf_counters();
model.clock = true;
model.eval();
const auto after_disabled = model.perf_counters();
assert(model.q_0 == 19 && model.q_63 == 37 && model.q_64 == 48 && model.q_66 == 73);
assert(after_disabled.computeBatchExecCount == before_disabled.computeBatchExecCount + 67);
// The 66 disabled folded writers select their current values. Only the tail changes.
assert(after_disabled.touchedWriteCount - before_disabled.touchedWriteCount == 67);
assert(after_disabled.touchedScalarStateCount - before_disabled.touchedScalarStateCount == 1);
model.clock = false;
model.enable = true;
model.eval();
model.clock = true;
model.eval();
assert(model.q_0 == 97 && model.q_63 == 37 && model.q_64 == 48);
)CPP";
    manualCase(fixture, "compute-activity-across-bytes", 300, "", body, false);
}

void testLargeWriterGroup() {
    namespace grh = wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    const auto clock = fixture.input("clock");
    const auto reset = fixture.input("reset");
    const auto one = fixture.constant(1, "1");
    const auto zero = fixture.constant(8, "0");
    const auto first = fixture.constant(8, "1");
    const auto second = fixture.constant(8, "2");
    const auto state = fixture.state("state", 8);
    for (unsigned writer = 0; writer < 400; ++writer)
        fixture.write(grh::registerWritePort, state, {one, writer % 2 ? second : first, clock});
    fixture.write(grh::registerWritePort, state, {one, zero, reset});
    fixture.graph.bindOutputPort("out", fixture.read(state));
    fixture.convert(); fixture.split(); partitionEvent(fixture);
    const std::string body = R"CPP(
model.init();
model.eval();
model.clock = true;
model.eval();
assert(model.out == 2);
model.reset = true;
model.eval();
assert(model.out == 0);
model.reset = false;
model.clock = false;
model.eval();
model.clock = true;
model.eval();
assert(model.out == 2);
assert(model.perf_counters().touchedWriteCount == 801);
)CPP";
    for (const auto budget : {32, 1024}) {
        manualCase(fixture, "large-writer-group-b" + std::to_string(budget), budget, "", body, false);
    }
}

void testWriterStateRead() {
    namespace grh = wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto clock = fixture.input("clock"), data = fixture.input("data", 8);
    const auto enable = fixture.input("enable");
    const auto one = fixture.constant(1, "1"), zero = fixture.constant(8, "0");
    const auto source = fixture.state("source", 8), captured = fixture.state("captured", 8);
    ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, source,
        {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'd5"}});
    fixture.write(grh::registerWritePort, source, {enable, data, clock});
    fixture.write(grh::registerWritePort, captured, {enable, zero, clock});
    const auto operand = fixture.read(source);
    fixture.write(grh::registerWritePort, captured, {one, operand, clock});
    graph.bindOutputPort("result", fixture.read(captured));
    run(fixture.design, "grh-to-grhsim", fixture.session);
    fixture.split();
    partitionEvent(fixture);

    const std::string body = R"CPP(
for (unsigned epoch = 0; epoch < 2; ++epoch) {
    model.init();
    model.data = 23;
    model.enable = true;
    model.eval();
    const auto step = [&](bool clock, unsigned expected) {
        model.clock = clock;
        model.eval();
        assert(model.result == expected);
    };
    step(true, 5);
    model.enable = false;
    step(false, 5);
    step(true, 23);
    model.data = 42;
    model.enable = true;
    step(false, 23);
    step(true, 23);
    model.enable = false;
    step(false, 23);
    step(true, 42);
}
)CPP";
    for (const auto budget : {16, 1024})
        manualCase(fixture, "writer-state-read-b" + std::to_string(budget), budget, "", body, false);
}

void testMultipleClockEnables() {
    namespace grh = wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    const auto clock = fixture.input("clock"), otherClock = fixture.input("other_clock");
    const auto first = fixture.input("first_enable"), last = fixture.input("last_enable");
    const auto other = fixture.input("other_enable");
    const auto disabled = fixture.input("disabled"), data = fixture.input("data", 8);
    for (unsigned index = 0; index <= 64; ++index) {
        const auto state = fixture.state("state_" + std::to_string(index), 8);
        const auto enable = index == 0 ? first : index == 64 ? last : disabled;
        fixture.write(grh::registerWritePort, state, {enable, data, clock});
        if (index == 0 || index == 64)
            fixture.graph.bindOutputPort("out_" + std::to_string(index), fixture.read(state));
    }
    const auto state = fixture.state("other_state", 8);
    fixture.write(grh::registerWritePort, state, {other, data, otherClock});
    fixture.graph.bindOutputPort("other_out", fixture.read(state));
    fixture.convert();
    fixture.split();
    partitionEvent(fixture, {"-max-supernode-nodes=1"});

    manualCase(fixture, "multiple-clock-enables", 16, "", R"CPP(
model.init();
model.data = 7;
model.other_enable = true;
model.eval();
const auto check = [&](bool clock, bool otherClock, unsigned rounds, unsigned writes) {
    const auto before = model.perf_counters();
    model.clock = clock;
    model.other_clock = otherClock;
    model.eval();
    const auto after = model.perf_counters();
    assert(after.totalRoundCount - before.totalRoundCount == rounds);
    assert(after.touchedWriteCount - before.touchedWriteCount == writes);
};
// All 65 initially pending writers run on their own clock and retain their old values.
check(true, false, 1, 65);
assert(model.out_0 == 0 && model.out_64 == 0 && model.other_out == 0);
check(false, false, 1, 0);
model.first_enable = true;
check(true, false, 2, 1);
assert(model.out_0 == 7 && model.out_64 == 0 && model.other_out == 0);
check(false, false, 1, 0);
check(true, false, 1, 0);
model.last_enable = true;
check(false, false, 1, 0);
check(true, true, 2, 2);
assert(model.out_0 == 7 && model.out_64 == 7 && model.other_out == 7);
)CPP", false, {{"branchless-publications", "off"}});
}

void testCommitArraySnapshots() {
    namespace grh = wolvrix::lib::dialect::grh;
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto clock = fixture.input("clock");
    const auto fill = fixture.input("fill"), whole = fixture.input("whole");
    const auto enable = fixture.input("enable"), address = fixture.input("address", 3);
    const auto sourceAddress = fixture.constant(2, "2'd1");
    const auto memory = fixture.state("memory", 32, {4});
    grh::setStateInitSpec(graph, memory, {{grh::InitKind::Constant, "32'h12131415"}});
    const auto read = fixture.read(memory, {sourceAddress});
    const auto a = fixture.state("a", 8), b = fixture.state("b", 8);

    // The first writer overwrites the value read by both later writers.
    // Their inputs must still be the shared pre-Commit snapshot.
    fixture.write(grh::op::registerWriteArrayPort, memory,
                  {enable, address, fixture.constant(8, "8'h70"), clock});
    fixture.write(grh::op::registerWritePort, a, {enable, read, clock});
    fixture.write(grh::op::registerWritePort, b, {enable, read, clock});
    fixture.write(grh::op::registerWritePort, memory,
                  {whole, fixture.constant(32, "32'h21222324"), clock});
    fixture.write(grh::op::registerFillPort, memory,
                  {fill, fixture.constant(8, "8'h55", {1}), clock});
    graph.bindOutputPort("memory", fixture.read(memory));
    graph.bindOutputPort("a", fixture.read(a));
    graph.bindOutputPort("b", fixture.read(b));
    fixture.convert();
    fixture.split();
    partitionEvent(fixture);

    const std::string body = R"CPP(
model.init();
model.enable = model.whole = true;
model.address = 1;
model.eval();
const auto check = [&](unsigned writes, unsigned rounds) {
    const auto before = model.perf_counters();
    model.clock = true;
    model.eval();
    const auto after = model.perf_counters();
    assert(after.touchedWriteCount - before.touchedWriteCount == writes);
    assert(after.totalRoundCount - before.totalRoundCount == rounds);
};
check(4, 2);
assert(model.a == 0x14 && model.b == 0x14);
assert((model.memory == std::array<std::uint8_t, 4>{0x24, 0x23, 0x22, 0x21}));
model.clock = false;
model.whole = false;
model.fill = true;
model.eval();
check(4, 2);
assert(model.a == 0x23 && model.b == 0x23);
assert((model.memory == std::array<std::uint8_t, 4>{0x55, 0x55, 0x55, 0x55}));
model.clock = false;
model.enable = model.fill = false;
model.eval();
// The two disabled scalar writers retain their snapshots while the array writers skip.
check(2, 1);
assert(model.a == 0x23 && model.b == 0x23);
assert((model.memory == std::array<std::uint8_t, 4>{0x55, 0x55, 0x55, 0x55}));
)CPP";
    for (const auto budget : {16, 1024})
        manualCase(fixture, "commit-array-snapshots-b" + std::to_string(budget), budget, "", body, false);
}

std::string batchActivityCounterSupport(std::size_t count) {
    return "static const std::array<unsigned,"+std::to_string(count)+"> batchSites{};\n"+R"CPP(
static auto batchCounts(GrhSIM_top& instance) {
    auto* stream=std::fopen("batch-activity-counts.tsv","w+"); assert(stream);
    instance.dump_execution_counts(stream); std::rewind(stream); char line[256];
    assert(std::fgets(line,sizeof(line),stream) && std::fgets(line,sizeof(line),stream));
    std::array<unsigned long long,batchSites.size()> counts{};
    std::array<bool,batchSites.size()> found{};
    while(std::fgets(line,sizeof(line),stream)) {
        unsigned site; unsigned long long count;
        if(std::sscanf(line,"%u\t%llu",&site,&count)!=2) continue;
        for(unsigned i=0;i<counts.size();++i) if(site==batchSites[i]) { counts[i]=count; found[i]=true; }
    }
    std::fclose(stream); for(const auto present : found) assert(present); return counts;
}
)CPP";
}

void bindBatchActivityCounters(const std::string& label, const ::wolvrix::lib::core::Graph& graph,
                              const std::vector<std::pair<::wolvrix::lib::core::OperationId,std::string>>& requested) {
    const auto directory=artifact(label)/"model";
    const auto sites=mappedRecords(readFile(directory/"manifest.json"),"sites");
    std::string declaration="static const std::array<unsigned,"+std::to_string(requested.size())+"> batchSites{";
    for(const auto& [op,category] : requested) {
        std::optional<unsigned> ordinal;
        const auto operation="\"operation\":\""+std::string(graph.symbolText(graph.operationSymbol(op)))+"\"";
        for(unsigned i=0;i<sites.size();++i)
            if(sites[i].find(operation)!=std::string::npos && sites[i].find("\"category\":\""+category+"\"")!=std::string::npos) {
                require(!ordinal,"Batch activity operation has duplicate counter sites"); ordinal=i;
            }
        require(ordinal.has_value(),"Batch activity operation lacks its actual counter site");
        declaration+=std::to_string(*ordinal)+",";
    }
    declaration+="};";
    const auto path=artifact(label)/"driver.cpp"; auto driver=readFile(path);
    const auto placeholder="static const std::array<unsigned,"+std::to_string(requested.size())+"> batchSites{};";
    const auto position=driver.find(placeholder); require(position!=std::string::npos,"Missing batch activity counter declaration");
    driver.replace(position,placeholder.size(),declaration); std::ofstream(path)<<driver;
}

void testSingleClockArrayWriteActivation() {
    namespace grh = ::wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    auto& graph = fixture.graph;
    graph.setMetadata("firrtl.version", std::string("6.0.0"));
    const auto clock = fixture.input("clock");
    const auto reset = fixture.input("reset");
    const auto writeEnable = fixture.input("write_enable");
    const auto row = fixture.input("row_address", 10);
    const auto smallRow = fixture.input("small_address", 3);
    const auto data = fixture.input("data", 8);
    const auto mask = fixture.input("mask", 8);
    const auto lane0 = fixture.constant(1, "0");
    const auto lane1 = fixture.constant(1, "1");
    const auto memory = fixture.state("large_table", 8192, {512, 2});
    const auto array = fixture.state("small_table", 64, {4, 2});
    const auto readMemory = fixture.read(memory, {fixture.constant(9, "2"), lane1});
    const auto readArray = fixture.read(array, {fixture.constant(2, "1"), lane1});
    const auto readUntouched = fixture.read(array, {fixture.constant(2, "2"), lane0});
    const auto sample = [&](std::string_view name, auto read) {
        const auto state = fixture.state(std::string(name) + "_sample", 8);
        graph.bindOutputPort(name, fixture.read(state));
        const auto writer = fixture.write(grh::registerWritePort, state, {lane1, read, clock});
        graph.setAttr(writer, "firrtl.clockOperand", int64_t{2});
        return writer;
    };
    const auto sampleMemory = sample("large_old", readMemory);
    const auto sampleArray = sample("small_old", readArray);
    const auto sampleUntouched = sample("untouched_old", readUntouched);
    const auto directWrite = fixture.write(grh::registerWriteArrayMaskPort, memory,
        {writeEnable, row, lane1, data, mask, clock});
    const auto stagedWrite = fixture.write(grh::registerWriteArrayMaskPort, array,
        {writeEnable, smallRow, lane1, data, mask, clock});
    const auto fill = fixture.write(grh::registerFillPort, array,
        {reset, fixture.constant(8, "8'h5a"), clock});
    for (const auto op : {directWrite, stagedWrite, fill})
        graph.setAttr(op, "firrtl.clockOperand", int64_t(graph.opOperands(op).size() - 1));
    graph.setAttr(fill, "firrtl.resetWriter", std::string("sync"));

    run(fixture.design, "event-exemption", fixture.session);
    fixture.convert();
    run(fixture.design, "event-free-activity-partition", fixture.session);
    const auto resetOwner = owner(graph, fill).at(1);
    graph.setAttr(directWrite, sim::kPartition, Owner{"compute", "write_arrays", "node"});
    graph.setAttr(stagedWrite, sim::kPartition, Owner{"compute", "write_arrays", "node"});
    for (const auto op : {graph.valueDef(readMemory), sampleMemory})
        graph.setAttr(op, sim::kPartition, Owner{"compute", "read_memory", "node"});
    for (const auto op : {graph.valueDef(readArray), graph.valueDef(readUntouched), sampleArray, sampleUntouched})
        graph.setAttr(op, sim::kPartition, Owner{"compute", "read_array", "node"});
    for (const auto op : graph.operations()) {
        const auto path = owner(graph, op);
        if (path.size() == 3 && path.front() == "compute" && graph.opKind(op) == grh::constant)
            graph.setAttr(op, sim::kPartition, Owner{"compute", "read_memory", "node"});
    }
    setTestComputeOrder(fixture, {"read_memory", "write_arrays", "read_array", resetOwner});

    const std::string body = R"CPP(
model.init();
model.row_address = 2;
model.small_address = 1;
model.data = 0xa6;
model.mask = 0xff;
model.step();
assert(model.large_old == 0 && model.small_old == 0 && model.untouched_old == 0);

const auto pulse = [&](bool activateMemory, bool activateArray) {
    model.write_enable = true;
    const auto before = batchCounts(model);
    model.step();
    assert(batchCounts(model) == before);
    model.write_enable = false;
    model.step();
    const auto after = batchCounts(model);
    assert(after[0] == before[0] + activateMemory && after[1] == before[1] + activateArray);
};
pulse(true, true);
assert(model.large_old == 0xa6 && model.small_old == 0xa6 && model.untouched_old == 0);
pulse(true, !compareSmallArray); // Same data always wakes the direct array.
model.mask = 0;
pulse(true, !compareSmallArray); // A valid zero-mask write still counts as a touch.
assert(model.large_old == 0xa6 && model.small_old == 0xa6);

model.row_address = 513;
model.small_address = 4;
model.mask = 0xff;
pulse(false, false);
assert(model.large_old == 0xa6 && model.small_old == 0xa6);

model.reset = true;
model.step();
assert(model.small_old == 0xa6 && model.untouched_old == 0);
model.step();
assert(model.small_old == 0x5a && model.untouched_old == 0x5a);
model.small_address = 1;
model.write_enable = true;
model.data = 0xbe;
model.step();
model.data = 0xce;
model.step();
assert(model.small_old == 0x5a && model.untouched_old == 0x5a); // Asserted reset retains priority.
model.reset = false;
model.data = 0xdf;
model.mask = 0x0f;
model.step();
model.write_enable = false;
model.step();
assert(model.small_old == 0x5f && model.untouched_old == 0x5a);
)CPP";
    const std::string label = "single-clock-array-write-activation";
    const auto counters = batchActivityCounterSupport(2);
    manualCase(fixture.design, fixture.session, label, 64, counters + "\nconstexpr bool compareSmallArray = false;\n",
               body, false, {{"inline-supernodes", "off"}, {"compact-next-arrays", "on"},
               {"execution-counters", "on"}}, true);
    bindBatchActivityCounters(label, graph,
        {{graph.valueDef(readMemory), "operation"}, {graph.valueDef(readArray), "operation"}});
    const auto stats = readFile(artifact(label) / "model/commit-stats.json");
    require(stats.find("\"in_place_next_arrays\": 1") != std::string::npos &&
            stats.find("\"row_tracked_next_arrays\": 1") != std::string::npos &&
            stats.find("\"whole_write_next_arrays\": 1") != std::string::npos,
            "Both read-before-write and buffered row plus fill paths must be exercised");
    const std::string smallLabel = "single-clock-small-array-commit";
    manualCase(fixture.design, fixture.session, smallLabel, 64, counters + "\nconstexpr bool compareSmallArray = true;\n",
               body, false,
               {{"inline-supernodes", "off"}, {"compact-next-arrays", "on"},
                {"small-next-array-bytes", "512"}, {"execution-counters", "on"}}, true);
    bindBatchActivityCounters(smallLabel, graph,
        {{graph.valueDef(readMemory), "operation"}, {graph.valueDef(readArray), "operation"}});
    const auto smallStats = readFile(artifact(smallLabel) / "model/commit-stats.json");
    const auto smallHeader = readFile(artifact(smallLabel) / "model/grhsim_top.hpp");
    require(smallStats.find("\"grouped_array_next_states\": 1") != std::string::npos &&
            smallStats.find("\"row_tracked_next_arrays\": 0") != std::string::npos &&
            smallHeader.find("PendingArrayRows") == std::string::npos,
            "Small arrays should be covered by grouped commits without a row queue");
}


void testComputeClockIsolation() {
    {
        Fixture fixture; auto& graph = fixture.graph;
        const auto clockA = fixture.input("cold_clock_a"), clockB = fixture.input("cold_clock_b");
        const auto enable = fixture.input("cold_enable"), data = fixture.input("cold_data", 8);
        const auto payload = fixture.compute(::wolvrix::lib::dialect::grh::op::add, Fixture::type(8), {data, data});
        const auto inverted = fixture.compute(::wolvrix::lib::dialect::grh::op::logicNot, Fixture::type(1), {clockA});
        const auto call = [&](const std::string& name, ::wolvrix::lib::core::ValueId clock) {
            const auto imported = graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport, graph.internSymbol(name));
            graph.setAttr(imported, "argsName", std::vector<std::string>{"data", "inverted"});
            graph.setAttr(imported, "argsDirection", std::vector<std::string>{"input", "input"});
            graph.setAttr(imported, "argsWidth", std::vector<int64_t>{8, 1});
            graph.setAttr(imported, "argsSigned", std::vector<bool>{false, false});
            graph.setAttr(imported, "hasReturn", false);
            const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicCall);
            graph.setAttr(op, "targetImportSymbol", name);
            graph.setAttr(op, "eventEdge", std::vector<std::string>{"posedge"});
            for (const auto value : {enable, payload, inverted, clock}) graph.addOperand(op, value);
            return op;
        };
        const auto first = call("cold_capture_a", clockA), second = call("cold_capture_b", clockB);
        run(fixture.design, "grh-to-grhsim", fixture.session);
        const auto fireA = graph.opOperands(first)[0], fireB = graph.opOperands(second)[0];
        const auto joined = fixture.compute(::wolvrix::lib::dialect::grh::op::bitOr, Fixture::type(1), {fireA, fireB});
        const auto alias = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(1), {joined});
        graph.replaceOperand(first, 0, alias); graph.replaceOperand(second, 0, alias);
        graph.setAttr(first, "grhsim.effectOrder", int64_t{0});
        graph.setAttr(second, "grhsim.effectOrder", int64_t{1});
        fixture.split();
        partitionEvent(fixture, {"-max-supernode-nodes=1"});
        const auto dataOwner = owner(graph, graph.valueDef(payload)), firstOwner = owner(graph, first),
            secondOwner = owner(graph, second), invertedOwner = owner(graph, graph.valueDef(inverted));
        require(dataOwner.size() == 3 && firstOwner.size() == 3 && secondOwner.size() == 3 && invertedOwner.size() == 3 &&
                    dataOwner[1] != firstOwner[1] && dataOwner[1] != secondOwner[1] && dataOwner[1] != invertedOwner[1],
                "Clock activity still shares an owner with unrelated data");
        unsigned adds = 0;
        for (const auto op : graph.operations()) adds += graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::add;
        require(adds == 1, "Cold data was cloned into a clock owner");
        const std::string support = batchActivityCounterSupport(1) + R"CPP(
static unsigned coldCallsA, coldCallsB, coldLastData, coldLastInvert;
static bool coldThrow;
static std::vector<unsigned> coldOrder;
extern "C" void cold_capture_a(std::uint8_t data,std::uint8_t inverted) {
    ++coldCallsA; coldLastData=data; coldLastInvert=inverted; coldOrder.push_back(1);
    if (coldThrow) { coldThrow=false; throw std::runtime_error("cold test interruption"); }
}
extern "C" void cold_capture_b(std::uint8_t data,std::uint8_t inverted) {
    ++coldCallsB; coldLastData=data; coldLastInvert=inverted; coldOrder.push_back(2);
}
)CPP";
        const std::string body = R"CPP(
model.init(); model.cold_enable=true; model.cold_data=5; model.eval();
auto count=batchCounts(model)[0]; assert(count==1 && coldCallsA==0 && coldCallsB==0);
const auto evaluate = [&](unsigned clocks,unsigned dataWork,bool fires,unsigned value) {
    const auto before=batchCounts(model)[0]; const auto a=coldCallsA, b=coldCallsB;
    coldOrder.clear(); model.cold_clock_a=clocks&1; model.cold_clock_b=(clocks>>1)&1; model.eval();
    assert(batchCounts(model)[0]==before+dataWork);
    assert(coldCallsA==a+unsigned(fires) && coldCallsB==b+unsigned(fires));
    if (fires) {
        assert((coldOrder==std::vector<unsigned>{1,2}));
        assert(coldLastData==value && coldLastInvert==unsigned(!(clocks&1)));
    } else assert(coldOrder.empty());
    model.eval(); assert(batchCounts(model)[0]==before+dataWork && coldCallsA==a+unsigned(fires) && coldCallsB==b+unsigned(fires));
};
evaluate(1,0,true,10); evaluate(0,0,false,0);
evaluate(2,0,true,10); evaluate(0,0,false,0);
evaluate(3,0,true,10); evaluate(0,0,false,0);
model.cold_data=9; evaluate(0,1,false,0); evaluate(3,0,true,18);
model.cold_enable=false; evaluate(0,0,false,0); evaluate(1,0,false,0);
model.cold_enable=true; evaluate(1,0,false,0); evaluate(0,0,false,0);
const auto a=coldCallsA, b=coldCallsB; const auto stable=batchCounts(model)[0];
coldThrow=true; model.cold_clock_b=true;
bool interrupted=false; try { model.eval(); } catch (const std::runtime_error&) { interrupted=true; }
assert(interrupted && coldCallsA==a+1 && coldCallsB==b && batchCounts(model)[0]==stable);
model.eval(); assert(coldCallsA==a+1 && coldCallsB==b && batchCounts(model)[0]==stable);
evaluate(0,0,false,0); evaluate(3,0,true,18);
model.init(); model.cold_enable=true; model.cold_data=9; model.eval();
assert(batchCounts(model)[0]==1); evaluate(1,0,true,18);
)CPP";
        for (const unsigned budget : {16u, 1024u}) {
            const auto label = "compute-clock-isolation-b" + std::to_string(budget);
            manualCase(fixture, label, budget, support, body, false, {{"execution-counters", "on"}});
            bindBatchActivityCounters(label, graph, {{graph.valueDef(payload), "operation"}});
        }
    }
}

void testArrayViewsAndWide() {
    Fixture fixture;
    const auto clk = fixture.input("clk"), enable = fixture.input("enable"), x = fixture.input("x", 11);
    const auto i = fixture.input("i", 3), j = fixture.input("j", 3), k = fixture.input("k", 3);
    const auto a = fixture.state("a", 88, {2, 2, 2}), b = fixture.state("b", 88, {8});
    const auto wide = fixture.state("wide", 260, {2});
    ::wolvrix::lib::dialect::grh::setStateInitSpec(fixture.graph, a, {{::wolvrix::lib::dialect::grh::InitKind::Fill, "11'h4b3"}});
    ::wolvrix::lib::dialect::grh::setStateInitSpec(fixture.graph, b, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "88'h1234567890abcdefabcdef"}});
    ::wolvrix::lib::dialect::grh::setStateInitSpec(fixture.graph, wide, {{::wolvrix::lib::dialect::grh::InitKind::Fill, "130'h2abcdef0123456789abcdef00123456789"}});
    const auto whole = fixture.read(a), bRead = fixture.read(b);
    const auto assembled = fixture.compute(::wolvrix::lib::dialect::grh::op::arrayCreate, Fixture::type(176, {2, 2, 2, 2}), {whole, whole});
    const auto flat = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(176), {assembled});
    const auto regroup = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(176, {4, 4}), {flat});
    const auto one = fixture.compute(::wolvrix::lib::dialect::grh::op::sliceArray, Fixture::type(11), {whole, i, j, k});
    const auto partial = fixture.compute(::wolvrix::lib::dialect::grh::op::sliceArray, Fixture::type(44, {2, 2}), {whole, i});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWriteArrayPort, a, {enable, i, j, k, x, clk});
    // Swap views whose source state will be overwritten by another writer in
    // the same LargeSink round; both must observe General snapshots.
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, b, {enable, whole, clk});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, a, {enable, bRead, clk});
    auto wideType = Fixture::type(130); wideType.isSigned = true;
    const auto replicated = fixture.compute(::wolvrix::lib::dialect::grh::op::replicate, Fixture::type(132), {x});
    fixture.graph.setAttr(fixture.graph.valueDef(replicated), "rep", int64_t{12});
    const auto d130 = fixture.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, wideType, {replicated});
    fixture.graph.setAttr(fixture.graph.valueDef(d130), "sliceStart", int64_t{0});
    fixture.graph.setAttr(fixture.graph.valueDef(d130), "sliceEnd", int64_t{129});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWriteArrayPort, wide, {enable, i, d130, clk});
    fixture.graph.bindOutputPort("a", whole); fixture.graph.bindOutputPort("b", bRead);
    fixture.graph.bindOutputPort("flat", flat); fixture.graph.bindOutputPort("regroup", regroup);
    fixture.graph.bindOutputPort("one", one); fixture.graph.bindOutputPort("partial", partial);
    fixture.graph.bindOutputPort("wide", fixture.read(wide));
    fixture.graph.bindOutputPort("wideRead", fixture.read(wide, {i}));
    const auto singleton = fixture.compute(::wolvrix::lib::dialect::grh::op::arrayCreate, Fixture::type(11, {1}), {x});
    fixture.graph.bindOutputPort("singleton", singleton);
    fixture.convert(); const auto reference = fixture.design.clone();
    checkpoint(fixture.design, "arrays-before-split");
    fixture.split(); partitionEvent(fixture);
    std::vector<std::map<std::string, uint64_t>> inputs;
    for (unsigned step = 0; step < 24; ++step) inputs.push_back({{"clk", step & 1}, {"enable", step % 4 != 0},
        {"i", step / 2 % 5}, {"j", step / 3 % 5}, {"k", step / 5 % 5}, {"x", step * 193 & 2047}});
    for (const auto budget : {16, 1024}) {
        const auto label = "arrays-b" + std::to_string(budget);
        writeCase(fixture, reference, inputs, label, budget, 4096);
        std::ofstream make(artifact("Makefile"), std::ios::app);
        make << "\n.PHONY: " << label << "\nrun: " << label << '\n' << label << ":\n\t$(MAKE) -C " << label << " -f run.mk run\n";
    }
}

void testCombArrayUpdate() {
    Fixture fixture;
    namespace grh = wolvrix::lib::dialect::grh;
    auto& graph = fixture.graph;
    const auto arrayType = Fixture::type(48, {2, 3});
    const auto rowType = Fixture::type(24, {3});
    const auto base = graph.createValue(graph.internSymbol("base"), arrayType);
    const auto replacement = graph.createValue(graph.internSymbol("replacement"), arrayType);
    const auto row = graph.createValue(graph.internSymbol("row"), rowType);
    graph.bindInputPort("base", base);
    graph.bindInputPort("replacement", replacement);
    graph.bindInputPort("row", row);
    const auto replace = fixture.input("replace");
    const auto writeRow = fixture.input("write_row");
    const auto writeLeaf = fixture.input("write_leaf");
    const auto i = fixture.input("i", 3);
    const auto j = fixture.input("j", 3);
    const auto k = fixture.input("k", 3);
    const auto leaf = fixture.input("leaf", 8);
    const std::array rowIndices{i};
    const std::array leafIndices{k, j};
    const std::array updates{
        grh::CombArrayUpdateEntry{replace, {}, replacement},
        grh::CombArrayUpdateEntry{writeRow, rowIndices, row},
        grh::CombArrayUpdateEntry{writeLeaf, leafIndices, leaf},
    };
    const auto updated = grh::createCombArrayUpdate(graph, base, updates);
    graph.bindOutputPort("value", updated);
    graph.bindOutputPort("original", base);
    fixture.convert();
    fixture.split();
    partitionEvent(fixture);
    manualCase(fixture, "comb-array-update", 16, "", R"CPP(
model.init();
model.base = {{{1, 2, 3}, {4, 5, 6}}};
model.replacement = {{{7, 8, 9}, {10, 11, 12}}};
model.row = {21, 22, 23};
model.leaf = 31;
model.eval();
assert(model.value == model.base && model.original == model.base);
model.replace = model.write_row = model.write_leaf = 1;
model.i = model.k = 1;
model.j = 2;
model.eval();
assert((model.value[0] == std::array<std::uint8_t, 3>{7, 8, 9}));
assert((model.value[1] == std::array<std::uint8_t, 3>{21, 22, 31}));
assert(model.original == model.base);
model.i = 2;
model.j = 3;
model.eval();
assert(model.value == model.replacement);
model.replace = 0;
model.k = 0;
model.j = 0;
model.eval();
assert((model.value[0] == std::array<std::uint8_t, 3>{31, 2, 3}));
assert(model.value[1] == model.base[1]);
)CPP", false);
}

void testContiguousArrayImages() {
    Fixture fixture;
    std::string prepare, verify;
    for (const auto width : {8, 16, 32, 64, 128}) {
        const auto suffix = std::to_string(width);
        const auto input = fixture.graph.createValue(fixture.graph.internSymbol("input" + suffix), Fixture::type(width * 6, {2, 3}));
        fixture.graph.bindInputPort("input" + suffix, input);
        const auto flat = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(width * 6), {input});
        fixture.graph.bindOutputPort("flat" + suffix, flat);
        fixture.graph.bindOutputPort("shaped" + suffix,
            fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(width * 6, {3, 2}), {flat}));
        fixture.graph.bindOutputPort("reshaped" + suffix,
            fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(width * 6, {3, 2}), {input}));
        const auto cell = "model.input" + suffix + "[i/3][i%3]";
        prepare += "for (unsigned i=0;i<6;++i) { const auto word=static_cast<unsigned _BitInt(128)>((epoch+1)*193+step*37+i*51); "
            + cell + "=static_cast<std::remove_reference_t<decltype(" + cell + ")>>((word<<64)|word); }\n";
        verify += "{ decltype(model.flat" + suffix + ") expected=0; for (unsigned i=0;i<6;++i) { "
            "expected |= static_cast<decltype(expected)>(" + cell + ") << (i*" + suffix + "); "
            "assert(model.shaped" + suffix + "[i/2][i%2]==" + cell + "); "
            "assert(model.reshaped" + suffix + "[i/2][i%2]==" + cell + "); } "
            "assert(model.flat" + suffix + "==expected); }\n";
    }
    const auto bytes = fixture.graph.createValue(fixture.graph.internSymbol("bytes"), Fixture::type(8192, {128, 8}));
    fixture.graph.bindInputPort("bytes", bytes);
    const auto flat = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(8192), {bytes});
    fixture.graph.bindOutputPort("flatBytes", flat);
    fixture.graph.bindOutputPort("shapedBytes",
        fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(8192, {32, 32}), {flat}));
    prepare += "for (unsigned i=0;i<1024;++i) model.bytes[i/8][i%8]=static_cast<std::uint8_t>(epoch*197+step*39+i*17);\n";
    verify += "for (unsigned i=0;i<1024;++i) { assert(model.shapedBytes[i/32][i%32]==model.bytes[i/8][i%8]); "
        "assert(static_cast<std::uint8_t>(model.flatBytes>>(i*8))==model.bytes[i/8][i%8]); }\n";
    // Keep the equal-width views in the graph: this is an emitter/layout test.
    run(fixture.design, "grh-to-grhsim", fixture.session);
    fixture.split(); partitionEvent(fixture);
    for (const auto budget : {16, 1024})
        manualCase(fixture, "contiguous-arrays-b" + std::to_string(budget), budget, "#include <type_traits>",
            "for (unsigned epoch=0;epoch<3;++epoch) { model.init(); for (unsigned step=0;step<8;++step) {\n" +
            prepare + "model.eval();\n" + verify + "} }", false);
}

void testPackedBoolUnpack() {
    Fixture fixture;
    struct UnpackCase {
        std::string name;
        int32_t sourceWidth, width;
        std::vector<int64_t> shape;
        int64_t offset = 0;
        bool complement = false;
    };
    const std::array<UnpackCase, 7> cases{{
        {"w65", 65, 65, {5, 13}},
        {"w127", 127, 127, {127}},
        {"w128", 128, 128, {2, 8, 8}},
        {"w129", 129, 129, {3, 43}},
        {"w4096", 4096, 4096, {4, 16, 64}},
        {"window", 257, 129, {3, 43}, 63},
        {"inverted", 129, 129, {3, 43}, 0, true}
    }};
    std::string prepare, verify;
    for (std::size_t index = 0; index < cases.size(); ++index) {
        const auto& item = cases[index];
        const auto input = fixture.input("packed_" + item.name, item.sourceWidth);
        const auto type = Fixture::type(item.width, item.shape);
        ::wolvrix::lib::core::ValueId result;
        if (item.sourceWidth != item.width) {
            // Assign requires equal widths. A wider source is sliced before
            // the expression-result unpack materializes its bool leaves.
            result = fixture.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, type, {input});
            fixture.graph.setAttr(fixture.graph.valueDef(result), "sliceStart", item.offset);
            fixture.graph.setAttr(fixture.graph.valueDef(result), "sliceEnd", item.offset + item.width - 1);
        } else result = fixture.compute(item.complement ? ::wolvrix::lib::dialect::grh::op::bitNot : ::wolvrix::lib::dialect::grh::op::assign, type, {input});
        fixture.graph.bindOutputPort("bits_" + item.name, result);

        const auto words = "words_" + item.name;
        const auto wordCount = (item.sourceWidth + 63) / 64;
        const auto member = "candidate.packed_" + item.name;
        prepare += "std::array<std::uint64_t," + std::to_string(wordCount) + "> " + words + "{};\n"
            "for (unsigned word=0;word<" + std::to_string(wordCount) + ";++word) " + words +
            "[word]=unpackPatternWord(epoch,step,stream+" + std::to_string(index) + ",word);\n";
        prepare += member + "=0;\n";
        // Construct packed inputs from independent words with constant shifts;
        // neither input construction nor the oracle shifts a wide value by i.
        for (int32_t word = 0; word < wordCount; ++word)
            prepare += member + " |= static_cast<decltype(" + member + ")>(" + words + "[" +
                std::to_string(word) + "])" + (word ? " << " + std::to_string(word * 64) : "") + ";\n";
        std::string leaf = "candidate.bits_" + item.name;
        int64_t stride = item.width;
        for (const auto size : item.shape) {
            stride /= size;
            leaf += "[(i" + (stride > 1 ? "/" + std::to_string(stride) : "") + ")%" + std::to_string(size) + "]";
        }
        verify += "for (unsigned i=0;i<" + std::to_string(item.width) + ";++i) { const bool expected=" +
            std::string(item.complement ? "!" : "") + "unpackExpectedBit(" + words + ".data(),i+" +
            std::to_string(item.offset) + "); assert(" + leaf + "==expected); }\n";
    }
    fixture.convert(); fixture.split(); partitionEvent(fixture);
    const std::string support = R"CPP(
static std::uint64_t unpackPatternWord(unsigned epoch, unsigned step, unsigned stream, unsigned word) {
    if (step == 0) return 0;
    if (step == 1) return UINT64_MAX;
    if (step == 2) return UINT64_C(0xaaaaaaaaaaaaaaaa);
    if (step == 3) return UINT64_C(0x5555555555555555);
    constexpr unsigned boundaries[]{0,1,7,8,63,64,65,126,127,128,129,191,255,256,4095};
    if (step < 4 + std::size(boundaries)) {
        const auto bit = boundaries[step - 4];
        return word == bit / 64 ? UINT64_C(1) << (bit % 64) : 0;
    }
    std::uint64_t value = UINT64_C(0x9e3779b97f4a7c15) * (1 + word + stream * 67 + epoch * 257 + step * 8191);
    value ^= value << 13; value ^= value >> 7; value ^= value << 17;
    return value;
}
static bool unpackExpectedBit(const std::uint64_t* words, unsigned bit) {
    return ((words[bit / 64] >> (bit % 64)) & UINT64_C(1)) != 0;
}
)CPP";
    const std::string body = "auto exercise=[&](GrhSIM_top& candidate,unsigned epoch,unsigned step,unsigned stream) {\n" +
        prepare + "candidate.eval();\n" + verify + "candidate.eval();\n" + verify + R"CPP(
};
GrhSIM_top other;
for (unsigned epoch=0;epoch<3;++epoch) {
    model.init(); other.init();
    for (unsigned step=0;step<26;++step) {
        exercise(model,epoch,step,0);
        exercise(other,epoch,25-step,23);
        exercise(model,epoch,step,0);
    }
    const auto saved = model.bits_w4096;
    other.init();
    assert(model.bits_w4096 == saved);
    exercise(other,epoch,23,41);
    exercise(model,epoch,25,0);
}
)CPP";
    for (const auto budget : {16, 1024})
        manualCase(fixture, "packed-bool-unpack-b" + std::to_string(budget), budget, "#include <iterator>\n" + support, body, false);
}

void testPackedArrayConstants() {
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto choose = fixture.input("choose");
    struct ConstantCase { std::string name; ::wolvrix::lib::core::LogicalType type; std::string text; };
    auto signed3 = Fixture::type(72, {2, 3, 4}); signed3.isSigned = true;
    auto signed8 = Fixture::type(8, {2, 4}); signed8.isSigned = true;
    auto signed16 = Fixture::type(16, {2, 8}); signed16.isSigned = true;
    const std::array<ConstantCase, 7> cases{{
        {"zero", Fixture::type(1024, {4, 256}), "'0"},
        {"ones", Fixture::type(300, {3, 100}), "'1"},
        {"signed_three", signed3, "72'hd792e4a3b65c1987af"},
        {"signed_ones", signed3, "'1"},
        {"signed_eight", signed8, "'1"},
        {"signed_sixteen", signed16, "'1"},
        {"bytes", Fixture::type(128, {2, 4}), "128'h0123456789abcdefa569c3f00f965ab4"}
    }};
    std::vector<::wolvrix::lib::core::ValueId> constants;
    for (const auto& item : cases) {
        const auto value = fixture.compute(::wolvrix::lib::dialect::grh::op::constant, item.type, {});
        graph.setAttr(graph.valueDef(value), "constValue", item.text);
        graph.setValueSymbol(value, graph.internSymbol("packed_constant_" + item.name));
        graph.addDeclaredSymbol(graph.valueSymbol(value));
        constants.push_back(value);
        const auto data = fixture.input("data_" + item.name, item.type.width);
        const auto source = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, item.type, {data});
        graph.bindOutputPort(item.name + "_mux", fixture.compute(::wolvrix::lib::dialect::grh::op::mux, item.type, {choose, source, value}));
        graph.bindOutputPort(item.name + "_whole", value);
        graph.bindOutputPort(item.name + "_and", fixture.compute(::wolvrix::lib::dialect::grh::op::reduceAnd, Fixture::type(1), {value}));
        graph.bindOutputPort(item.name + "_or", fixture.compute(::wolvrix::lib::dialect::grh::op::reduceOr, Fixture::type(1), {value}));
        graph.bindOutputPort(item.name + "_xor", fixture.compute(::wolvrix::lib::dialect::grh::op::reduceXor, Fixture::type(1), {value}));
    }
    run(fixture.design, "grh-to-grhsim", fixture.session);
    const auto reference = fixture.design.clone();
    fixture.split(); partitionEvent(fixture);
    std::vector<std::map<std::string, uint64_t>> inputs;
    for (const auto value : {uint64_t{0}, UINT64_MAX, UINT64_C(0x8ac739e12d654b0f), UINT64_C(0x13579bdf2468ace0)})
        for (const unsigned selected : {0u, 1u, 0u}) {
            std::map<std::string, uint64_t> values{{"choose", selected}};
            for (const auto& item : cases)
                values.emplace("data_" + item.name, item.type.width < 64 ? value & ((uint64_t{1} << item.type.width) - 1) : value);
            inputs.push_back(std::move(values));
        }
    for (const auto budget : {16, 1024}) {
        const auto label = "packed-array-constants-b" + std::to_string(budget);
        writeCase(fixture, reference, inputs, label, budget, 4096);
        std::string generated;
        for (const auto& entry : std::filesystem::directory_iterator(artifact(label) / "model"))
            if (entry.path().extension() == ".cpp" || entry.path().extension() == ".hpp") generated += readFile(entry.path());
        for (const auto value : constants)
            require(generated.find(mappedPackedPrefix(artifact(label) / "model", value)) == std::string::npos,
                "A shaped constant was repacked from its initialized array");
        std::ofstream make(artifact("Makefile"), std::ios::app);
        make << "\n.PHONY: " << label << "\nrun: " << label << '\n' << label
             << ":\n\t$(MAKE) -C " << label << " -f run.mk run\n";
    }
}

void testStaticArrayWindows() {
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto clock = fixture.input("clock"), enable = fixture.input("enable");
    const auto low = fixture.input("low", 64), middle = fixture.input("middle", 64);
    const auto high = fixture.input("high", 64), top = fixture.input("top", 64);
    const auto slice = [&](::wolvrix::lib::core::ValueId source, int64_t first, ::wolvrix::lib::core::LogicalType type) {
        const auto value = fixture.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, type, {source});
        graph.setAttr(graph.valueDef(value), "sliceStart", first);
        graph.setAttr(graph.valueDef(value), "sliceEnd", first + type.width - 1);
        return value;
    };
    const auto flat192 = fixture.compute(::wolvrix::lib::dialect::grh::op::concat, Fixture::type(192), {high, middle, low});
    const auto flat256 = fixture.compute(::wolvrix::lib::dialect::grh::op::concat, Fixture::type(256), {top, high, middle, low});
    const auto flat144 = slice(flat192, 0, Fixture::type(144));
    const auto flat96 = slice(flat192, 0, Fixture::type(96));
    auto signed3 = Fixture::type(144, {2, 3, 8}); signed3.isSigned = true;
    auto signed6 = Fixture::type(96, {2, 8}); signed6.isSigned = true;
    auto signed64 = Fixture::type(256, {2, 2}); signed64.isSigned = true;
    const auto saved = [&](std::string name, const ::wolvrix::lib::core::LogicalType& type, ::wolvrix::lib::core::ValueId flat) {
        const auto value = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, type, {flat});
        graph.setValueSymbol(value, graph.internSymbol(name));
        graph.addDeclaredSymbol(graph.valueSymbol(value));
        return value;
    };
    const auto flags = saved("saved_static_flags", Fixture::type(192, {2, 3, 32}), flat192);
    const auto flagsFallback = saved("saved_static_flags_fallback", Fixture::type(192, {2, 3, 32}), flat192);
    const auto three = saved("saved_static_three", signed3, flat144);
    const auto six = saved("saved_static_six", signed6, flat96);
    const auto words = saved("saved_static_words", signed64, flat256);
    const auto output = [&](std::string name, ::wolvrix::lib::core::ValueId source, int64_t first, ::wolvrix::lib::core::LogicalType type) {
        graph.bindOutputPort(name, slice(source, first, type));
    };
    output("bool_first", flags, 0, Fixture::type(1));
    output("bool_last", flags, 191, Fixture::type(1));
    output("bool_cross", flags, 17, Fixture::type(13));
    output("bool_max_window", flags, 31, Fixture::type(32));
    output("bool_end", flags, 167, Fixture::type(25));
    output("bool_wide_fallback", flagsFallback, 57, Fixture::type(80));
    output("bool_end_fallback", flagsFallback, 117, Fixture::type(75));
    output("three_cross", three, 2, Fixture::type(8));
    output("three_middle", three, 14, Fixture::type(33));
    output("three_wide", three, 5, Fixture::type(79));
    auto signed9 = Fixture::type(9); signed9.isSigned = true;
    output("three_signed", three, 1, signed9);
    output("three_shaped", three, 126, Fixture::type(18, {2, 3}));
    // The ROB-shaped case reads eight or nine 6-bit leaves, not all sixteen.
    output("six_aligned", six, 0, Fixture::type(48));
    output("six_cross", six, 1, Fixture::type(48));
    output("six_wide", six, 29, Fixture::type(65));
    output("six_end", six, 79, Fixture::type(17));
    output("words_aligned", words, 64, Fixture::type(64));
    output("words_cross", words, 60, Fixture::type(80));
    output("words_middle", words, 127, Fixture::type(65));
    output("words_end", words, 193, Fixture::type(63));
    output("words_wide", words, 63, Fixture::type(193));
    auto signedResult64 = Fixture::type(64); signedResult64.isSigned = true;
    output("words_signed", words, 63, signedResult64);
    const auto localFlags = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(192, {2, 3, 32}), {flat192});
    const auto localSix = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, signed6, {flat96});
    output("local_bool_cross", localFlags, 31, Fixture::type(9));
    output("local_six_cross", localSix, 5, Fixture::type(48));
    const auto arrayState = fixture.state("static_snapshot_array", 96, {2, 8});
    ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, arrayState, signed6);
    const auto capture48 = fixture.state("static_capture48", 48);
    const auto capture65 = fixture.state("static_capture65", 65);
    const auto stateSample = fixture.read(arrayState);
    graph.setValueSymbol(stateSample, graph.internSymbol("saved_static_state"));
    graph.addDeclaredSymbol(graph.valueSymbol(stateSample));
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, arrayState, {enable, six, clock});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, capture48,
        {enable, slice(stateSample, 1, Fixture::type(48)), clock});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, capture65,
        {enable, slice(stateSample, 29, Fixture::type(65)), clock});
    graph.bindOutputPort("captured48", fixture.read(capture48));
    graph.bindOutputPort("captured65", fixture.read(capture65));
    output("current48", stateSample, 1, Fixture::type(48));
    output("current65", stateSample, 29, Fixture::type(65));
    run(fixture.design, "grh-to-grhsim", fixture.session);
    const auto reference = fixture.design.clone();
    run(fixture.design, "split-event-output", fixture.session);
    partitionEvent(fixture);
    std::vector<std::map<std::string, uint64_t>> inputs;
    uint64_t random = UINT64_C(0x967a3c5921e4bf08);
    for (unsigned step = 0; step < 36; ++step) {
        random ^= random << 13; random ^= random >> 7; random ^= random << 17;
        const auto first = step < 2 ? uint64_t{0} : step < 4 ? UINT64_MAX :
            step < 12 ? uint64_t{1} << (std::array<unsigned, 8>{0, 1, 2, 5, 31, 32, 62, 63}[step - 4]) : random;
        inputs.push_back({{"clock", step & 1}, {"enable", step % 7 != 0}, {"low", first},
            {"middle", step < 4 ? first : (random << 17) ^ (random >> 11)},
            {"high", step < 4 ? first : ~random}, {"top", step < 4 ? first : random ^ (random >> 23)}});
    }
    for (const auto budget : {16, 1024}) {
        const auto label = "static-array-windows-b" + std::to_string(budget);
        writeCase(fixture, reference, inputs, label, budget, 4096);
        std::string generated;
        for (const auto& entry : std::filesystem::directory_iterator(artifact(label) / "model"))
            if (entry.path().extension() == ".cpp" || entry.path().extension() == ".hpp") generated += readFile(entry.path());
        for (const auto value : {flags, three, six, words, localFlags, localSix, stateSample})
            require(generated.find(mappedPackedPrefix(artifact(label) / "model", value)) == std::string::npos,
                "Static window extraction packed its entire source array");
        require(generated.find("compute_boundary_value." + mappedValue(artifact(label) / "model", stateSample)) != std::string::npos,
            "Static window regression did not retain its saved state snapshot");
        require(generated.find(mappedPackedPrefix(artifact(label) / "model", flagsFallback)) != std::string::npos,
            "Large static window lost its compact packing fallback");
        std::ofstream make(artifact("Makefile"), std::ios::app);
        make << "\n.PHONY: " << label << "\nrun: " << label << '\n' << label
             << ":\n\t$(MAKE) -C " << label << " -f run.mk run\n";
    }
}

void testDynamicArrayBits() {
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto clock = fixture.input("clock"), enable = fixture.input("enable");
    const auto flags = fixture.input("flags", 64), bits3 = fixture.input("bits3", 36);
    const auto index = fixture.input("index", 10), signedIndex = fixture.input("signed_index", 10);
    auto signedIndexType = Fixture::type(10); signedIndexType.isSigned = true;
    graph.setValueLogicalType(signedIndex, signedIndexType);
    const auto high = fixture.input("index_high", 64), low = fixture.input("index_low", 64);
    const auto wideIndex = fixture.compute(::wolvrix::lib::dialect::grh::op::concat, Fixture::type(128), {high, low});
    auto signedWideType = Fixture::type(128); signedWideType.isSigned = true;
    const auto signedWideIndex = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, signedWideType, {wideIndex});
    const auto repeated = fixture.compute(::wolvrix::lib::dialect::grh::op::replicate, Fixture::type(384), {flags});
    graph.setAttr(graph.valueDef(repeated), "rep", int64_t{6});
    const auto packed = fixture.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, Fixture::type(352), {repeated});
    graph.setAttr(graph.valueDef(packed), "sliceStart", int64_t{0});
    graph.setAttr(graph.valueDef(packed), "sliceEnd", int64_t{351});
    const auto controls = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(352, {2, 176}), {packed});
    auto signed3 = Fixture::type(36, {2, 2, 3}); signed3.isSigned = true;
    const auto leaves3 = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, signed3, {bits3});
    const auto savedControls = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(352, {2, 176}), {controls});
    const auto savedLeaves3 = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, signed3, {leaves3});
    graph.setValueSymbol(savedControls, graph.internSymbol("saved_dynamic_controls"));
    graph.setValueSymbol(savedLeaves3, graph.internSymbol("saved_dynamic_leaves"));
    graph.addDeclaredSymbol(graph.valueSymbol(savedControls));
    graph.addDeclaredSymbol(graph.valueSymbol(savedLeaves3));
    const auto bit = [&](::wolvrix::lib::core::ValueId source, ::wolvrix::lib::core::ValueId offset) {
        return fixture.compute(::wolvrix::lib::dialect::grh::op::sliceDynamic, Fixture::type(1), {source, offset});
    };
    const auto localControls = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(352, {2, 176}), {packed});
    const auto localLeaves3 = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, signed3, {bits3});
    graph.bindOutputPort("local_bool", bit(localControls, index));
    graph.bindOutputPort("saved_bool", bit(savedControls, index));
    graph.bindOutputPort("signed_index_bool", bit(controls, signedIndex));
    graph.bindOutputPort("wide_index_bool", bit(controls, wideIndex));
    graph.bindOutputPort("signed_wide_index_bool", bit(savedControls, signedWideIndex));
    graph.bindOutputPort("local_three", bit(localLeaves3, index));
    graph.bindOutputPort("saved_three", bit(savedLeaves3, signedIndex));
    graph.bindOutputPort("wide_index_three", bit(savedLeaves3, wideIndex));
    // More than one result bit retains the existing cross-leaf path.
    const auto fallback = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, signed3, {bits3});
    graph.bindOutputPort("cross_leaf", fixture.compute(::wolvrix::lib::dialect::grh::op::sliceDynamic, Fixture::type(4), {fallback, index}));
    const auto arrayState = fixture.state("snapshot_array", 352, {2, 176});
    const auto capturedState = fixture.state("snapshot_bit", 1);
    const auto stateSample = fixture.read(arrayState);
    graph.setValueSymbol(stateSample, graph.internSymbol("saved_dynamic_state"));
    graph.addDeclaredSymbol(graph.valueSymbol(stateSample));
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, arrayState, {enable, controls, clock});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, capturedState, {enable, bit(stateSample, index), clock});
    graph.bindOutputPort("captured", fixture.read(capturedState));
    graph.bindOutputPort("state_bit", bit(stateSample, index));
    run(fixture.design, "grh-to-grhsim", fixture.session);
    const auto reference = fixture.design.clone();
    run(fixture.design, "split-event-output", fixture.session);
    partitionEvent(fixture);
    std::vector<std::map<std::string, uint64_t>> inputs;
    const std::array<unsigned, 23> offsets{0, 1, 2, 3, 31, 32, 34, 35, 36, 63, 64, 127, 175, 176, 255, 350, 351, 352, 353, 383, 384, 511, 1023};
    uint64_t random = UINT64_C(0x98e37bac470156d2);
    for (unsigned step = 0; step < offsets.size() * 2; ++step) {
        random ^= random << 13; random ^= random >> 7; random ^= random << 17;
        const auto offset = offsets[step / 2];
        inputs.push_back({{"clock", step & 1}, {"enable", step % 7 != 0},
            {"flags", step < 2 ? UINT64_MAX : random}, {"bits3", random & UINT64_C(0xfffffffff)},
            {"index", offset}, {"signed_index", step % 5 == 0 ? 1023 : offset},
            {"index_high", step % 4 == 0 ? 1 : step % 4 == 1 ? UINT64_C(1) << 63 : 0},
            {"index_low", step % 6 == 0 ? UINT64_MAX : offset}});
    }
    for (const auto budget : {16, 1024}) {
        const auto label = "dynamic-array-bits-b" + std::to_string(budget);
        writeCase(fixture, reference, inputs, label, budget, 4096);
        std::string generated;
        for (const auto& entry : std::filesystem::directory_iterator(artifact(label) / "model"))
            if (entry.path().extension() == ".cpp" || entry.path().extension() == ".hpp") generated += readFile(entry.path());
        for (const auto value : {controls, savedControls, leaves3, savedLeaves3, stateSample, localControls, localLeaves3})
            require(generated.find(mappedPackedPrefix(artifact(label) / "model", value)) == std::string::npos,
                "Dynamic bit extraction packed its entire source array");
        for (const auto value : {localControls, localLeaves3})
            require(generated.find("compute_boundary_value." + mappedValue(artifact(label) / "model", value)) == std::string::npos,
                "Dynamic bit regression did not retain its private local array");
        require(generated.find("compute_boundary_value." + mappedValue(artifact(label) / "model", stateSample)) != std::string::npos,
            "Dynamic bit regression did not retain its saved state snapshot");
        require(generated.find(mappedPackedPrefix(artifact(label) / "model", fallback)) != std::string::npos,
            "Multi-bit dynamic extraction lost its cross-leaf fallback");
        std::ofstream make(artifact("Makefile"), std::ios::app);
        make << "\n.PHONY: " << label << "\nrun: " << label << '\n' << label
             << ":\n\t$(MAKE) -C " << label << " -f run.mk run\n";
    }
}

void testMaskedViewBits() {
    Fixture fixture;
    const auto flags = fixture.input("flags", 64), bits3 = fixture.input("bits3", 36);
    const auto bits5 = fixture.input("bits5", 60), bits56 = fixture.input("bits56", 56);
    const auto slice = [&](::wolvrix::lib::core::ValueId source, int64_t first, const ::wolvrix::lib::core::LogicalType& type) {
        const auto result = fixture.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, type, {source});
        fixture.graph.setAttr(fixture.graph.valueDef(result), "sliceStart", first);
        fixture.graph.setAttr(fixture.graph.valueDef(result), "sliceEnd", first + type.width - 1);
        return result;
    };
    const auto repeatedFlags = fixture.compute(::wolvrix::lib::dialect::grh::op::replicate, Fixture::type(384), {flags});
    fixture.graph.setAttr(fixture.graph.valueDef(repeatedFlags), "rep", int64_t{6});
    const auto scalarControl = slice(repeatedFlags, 0, Fixture::type(352));
    const auto controls = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(352, {2, 176}), {scalarControl});
    auto signed3 = Fixture::type(36, {2, 2, 3}); signed3.isSigned = true;
    auto signed56 = Fixture::type(336, {2, 3}); signed56.isSigned = true;
    const auto data3 = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, signed3, {bits3});
    const auto data5 = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(60, {3, 4}), {bits5});
    std::array<::wolvrix::lib::core::ValueId, 6> leaves;
    for (unsigned i = 0; i < leaves.size(); ++i) {
        const auto delta = fixture.constant(56, "56'd" + std::to_string(UINT64_C(0x125a53e7951b) * i));
        leaves[i] = fixture.compute(::wolvrix::lib::dialect::grh::op::bitXor, Fixture::type(56), {bits56, delta});
    }
    const auto flat56 = fixture.compute(::wolvrix::lib::dialect::grh::op::concat, Fixture::type(336),
        {leaves[5], leaves[4], leaves[3], leaves[2], leaves[1], leaves[0]});
    const auto data56 = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, signed56, {flat56});
    const std::array sources{controls, scalarControl, data3, data5, data56, bits56};
    struct Term {
        std::size_t maskOperand;
        int64_t maskBit;
        std::size_t dataOperand;
        int64_t dataLow;
    };
    const auto masked = [&](std::string name, const ::wolvrix::lib::core::LogicalType& type,
                            std::initializer_list<Term> terms) {
        const auto termType = Fixture::type(type.width);
        const auto zero = fixture.constant(type.width, std::to_string(type.width) + "'h0");
        auto result = zero;
        for (const auto& term : terms) {
            const auto selected = slice(sources[term.maskOperand], term.maskBit, Fixture::type(1));
            const auto data = slice(sources[term.dataOperand], term.dataLow, termType);
            const auto value = fixture.compute(::wolvrix::lib::dialect::grh::op::mux, termType, {selected, data, zero});
            result = fixture.compute(::wolvrix::lib::dialect::grh::op::bitOr, termType, {result, value});
        }
        if (!type.shape.empty())
            result = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, type, {result});
        fixture.graph.bindOutputPort(name, result);
    };
    masked("selectedBits", Fixture::type(1), {
        {0, 0, 2, 2}, {0, 63, 2, 3}, {0, 64, 3, 4}, {0, 175, 3, 59},
        {0, 350, 4, 335}, {0, 351, 4, 55}, {1, 351, 5, 55}});
    masked("selected3", Fixture::type(3), {
        {0, 63, 2, 3}, {0, 64, 2, 33}, {0, 128, 3, 6},
        {0, 175, 4, 79}, {0, 351, 4, 333}, {1, 350, 5, 53}});
    // Include both one-leaf and cross-leaf static windows.
    masked("selectedArray", Fixture::type(6, {2, 3}), {
        {0, 127, 4, 57}, {0, 128, 3, 4}, {0, 255, 2, 2}, {1, 351, 5, 17}});
    masked("selectedWideArray", Fixture::type(48, {2, 3}), {
        {0, 1, 4, 8}, {0, 65, 4, 64}, {0, 129, 4, 119}, {0, 351, 4, 40}});
    masked("selected56", Fixture::type(56), {
        {0, 63, 4, 56}, {0, 175, 4, 280}, {1, 351, 5, 0}});
    fixture.graph.bindOutputPort("slice3", slice(data3, 33, Fixture::type(3)));
    fixture.graph.bindOutputPort("slice5", slice(data5, 55, Fixture::type(5)));
    fixture.graph.bindOutputPort("sliceArray", slice(data56, 58, Fixture::type(6, {2, 3})));
    fixture.graph.bindOutputPort("sliceLast", slice(data56, 331, Fixture::type(5)));
    fixture.graph.bindOutputPort("sliceCross", slice(data3, 2, Fixture::type(4)));
    fixture.convert();
    const auto reference = fixture.design.clone();
    fixture.split(); partitionEvent(fixture);
    std::vector<std::map<std::string, uint64_t>> inputs;
    uint64_t random = UINT64_C(0xa45c3e2970b681df);
    for (unsigned step = 0; step < 32; ++step) {
        random ^= random << 13; random ^= random >> 7; random ^= random << 17;
        const auto control = step == 0 ? uint64_t{0} : step == 1 ? UINT64_MAX :
            step < 10 ? uint64_t{1} << (std::array<unsigned, 8>{0, 1, 31, 46, 47, 63, 62, 32}[step - 2]) : random;
        inputs.push_back({{"flags", control}, {"bits3", (random ^ (random >> 21)) & UINT64_C(0xfffffffff)},
            {"bits5", (random ^ (random << 11)) & UINT64_C(0xfffffffffffffff)},
            {"bits56", (random ^ (random >> 9)) & UINT64_C(0xffffffffffffff)}});
    }
    for (const auto budget : {16, 1024}) {
        const auto label = "masked-view-bits-b" + std::to_string(budget);
        writeCase(fixture, reference, inputs, label, budget, 4096);
        std::string generated;
        for (const auto& entry : std::filesystem::directory_iterator(artifact(label) / "model"))
            if (entry.path().extension() == ".cpp" || entry.path().extension() == ".hpp") generated += readFile(entry.path());
        require(generated.find(mappedPackedPrefix(artifact(label) / "model", controls)) == std::string::npos,
                "Static masked views packed the entire 352-bit control array");
        require(generated.find(mappedPackedPrefix(artifact(label) / "model", data3)) == std::string::npos,
                "Cross-leaf static extraction packed its entire source array");
        std::ofstream make(artifact("Makefile"), std::ios::app);
        make << "\n.PHONY: " << label << "\nrun: " << label << '\n' << label << ":\n\t$(MAKE) -C " << label << " -f run.mk run\n";
    }
}

void testLargeConcatExpressions() {
    Fixture fixture;
    const auto bit = fixture.input("bit");
    const auto byte = fixture.input("byte", 8);
    std::vector<::wolvrix::lib::core::ValueId> operands;
    int32_t width = 0;
    for (unsigned i = 0; i < 1217; ++i) {
        operands.push_back(i % 3 ? bit : byte);
        width += i % 3 ? 1 : 8;
    }
    const auto concat = fixture.graph.createOperation(::wolvrix::lib::dialect::grh::op::concat);
    for (const auto operand : operands) fixture.graph.addOperand(concat, operand);
    const auto joined = fixture.graph.createValue(Fixture::type(width));
    fixture.graph.addResult(concat, joined);
    fixture.graph.bindOutputPort("joined", joined);
    const auto repeated = fixture.compute(::wolvrix::lib::dialect::grh::op::replicate, Fixture::type(8 * 1217), {byte});
    fixture.graph.setAttr(fixture.graph.valueDef(repeated), "rep", int64_t(1217));
    fixture.graph.bindOutputPort("repeated", repeated);
    run(fixture.design, "grh-to-grhsim", fixture.session);
    fixture.split(); partitionEvent(fixture);
    for (const auto budget : {16, 1024})
        manualCase(fixture, "large-concat-b" + std::to_string(budget), budget, "", R"CPP(
for (unsigned epoch=0;epoch<3;++epoch) {
    model.init();
    for (unsigned step=0;step<4;++step) {
        model.bit=step&1; model.byte=0xa7^step; model.eval();
        decltype(model.joined) joined=0;
        decltype(model.repeated) repeated=0;
        for (unsigned i=0;i<1217;++i) {
            if (i%3) joined=(joined<<1)|model.bit;
            else joined=(joined<<8)|model.byte;
            repeated=(repeated<<8)|model.byte;
        }
        assert(model.joined==joined); assert(model.repeated==repeated);
    }
}
)CPP", false);
}

void testArrayViewElision() {
    Fixture fixture;
    std::string prepare, verify;
    const auto scalarSource = fixture.input("scalar_source", 48);
    const auto localShape = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(48, {2, 4}), {scalarSource});
    const auto localFlat = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(48), {localShape});
    const auto localView = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(48, {4, 2}), {localFlat});
    fixture.graph.bindOutputPort("local_view", localView);
    prepare += "model.scalar_source=UINT64_C(0x123456789abc)^step;\n";
    verify += "for(unsigned i=0;i<8;++i) assert(model.local_view[i/2][i%2]==((model.scalar_source>>(i*6))&63));\n";
    // Value::users() belongs to its snapshot. Force heap-backed use storage
    // so iterating a span from a destroyed temporary cannot pass accidentally.
    const auto shared = fixture.graph.createValue(fixture.graph.internSymbol("shared"), Fixture::type(48, {2, 4}));
    fixture.graph.bindInputPort("shared", shared);
    const auto packedShared = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(48), {shared});
    for (unsigned index = 0; index < 96; ++index) {
        const auto name = "sharedView" + std::to_string(index);
        const auto reshaped = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(48, {4, 2}), {packedShared});
        fixture.graph.bindOutputPort(name, reshaped);
        verify += "for (unsigned i=0;i<8;++i) assert(model." + name + "[i/2][i%2]==model.shared[i/4][i%4]);\n";
    }
    prepare += "for (unsigned i=0;i<8;++i) model.shared[i/4][i%4]=(step*17+i*5)&63;\n";
    for (const auto width : {1, 6, 9, 11, 31, 63, 65, 130}) {
        const auto suffix = std::to_string(width);
        const auto input = fixture.graph.createValue(fixture.graph.internSymbol("input" + suffix), Fixture::type(width * 12, {2, 2, 3}));
        fixture.graph.bindInputPort("input" + suffix, input);
        const auto flattened = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(width * 12), {input});
        const auto scalarAlias = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(width * 12), {flattened});
        const auto reshaped = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(width * 12, {3, 4}), {scalarAlias});
        fixture.graph.bindOutputPort("view" + suffix, reshaped);
        // This sibling must retain a real packed value for a scalar consumer.
        const auto packed = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(width * 12), {input});
        fixture.graph.bindOutputPort("packed" + suffix, packed);
        fixture.graph.bindOutputPort("zero" + suffix,
            fixture.compute(::wolvrix::lib::dialect::grh::op::logicNot, Fixture::type(1), {packed}));
        const auto cell = "model.input" + suffix + "[i/6][(i/3)%2][i%3]";
        prepare += "for (unsigned i=0;i<12;++i) { unsigned _BitInt(" + std::to_string(std::max(width, 64)) + ") word="
            "(epoch*197+step*37+i*17); ";
        if (width > 64) prepare += "word |= word << 64; ";
        if (width > 128) prepare += "word |= word << 128; ";
        prepare += cell + "=static_cast<std::remove_reference_t<decltype(" + cell + ")>>(step==0 ? 0 : word & " +
            (width <= 64 ? "(UINT64_MAX >> " + std::to_string(64 - width) + ")" : "(~decltype(word)(0) >> " + std::to_string(std::max(width, 64) - width) + ")") + "); }\n";
        verify += "{ decltype(model.packed" + suffix + ") expected=0; for (unsigned i=0;i<12;++i) { "
            "expected |= static_cast<decltype(expected)>(" + cell + ") << (i*" + suffix + "); "
            "assert(model.view" + suffix + "[i/4][i%4]==" + cell + "); } "
            "assert(model.packed" + suffix + "==expected); assert(model.zero" + suffix + "==(expected==0)); }\n";
    }
    run(fixture.design, "grh-to-grhsim", fixture.session);
    fixture.split(); partitionEvent(fixture);
    for (const auto budget : {16, 1024}) {
        const auto label = "array-views-b" + std::to_string(budget);
        manualCase(fixture, label, budget, "#include <type_traits>",
            "for (unsigned epoch=0;epoch<3;++epoch) { model.init(); for (unsigned step=0;step<8;++step) {\n" +
            prepare + "model.eval();\n" + verify + "} }", false);
        const auto manifest = readFile(artifact(label) / "model/manifest.json");
        require(manifest.find("\"array_view_elisions\": 18") != std::string::npos,
                "Expected private scalar views, including the shared high-fanout view, to avoid materialization");
    }
}

void testReadmemAndRandomInit() {
    Fixture fixture;
    const auto memory = fixture.state("memory", 44, {2, 2}), other = fixture.state("other", 32, {4});
    const auto random = fixture.state("random", 130);
    const auto file = artifact("init.hex");
    { std::ofstream out(file); out << "// duplicate absolute addresses and partial overlay\n@1 123 456 @1 789\n"; }
    ::wolvrix::lib::dialect::grh::InitStep fill{::wolvrix::lib::dialect::grh::InitKind::Fill, "11'h55"}, readmem{::wolvrix::lib::dialect::grh::InitKind::Readmem};
    readmem.file = file.string(); readmem.format = "hex"; readmem.start = 1; readmem.count = 2;
    ::wolvrix::lib::dialect::grh::setStateInitSpec(fixture.graph, memory, {fill, readmem});
    ::wolvrix::lib::dialect::grh::InitStep local{::wolvrix::lib::dialect::grh::InitKind::Fill}; local.random = true; local.seed = 53;
    ::wolvrix::lib::dialect::grh::setStateInitSpec(fixture.graph, other, {local});
    ::wolvrix::lib::dialect::grh::setStateInitSpec(fixture.graph, random, {{::wolvrix::lib::dialect::grh::InitKind::Random}});
    fixture.graph.bindOutputPort("memory", fixture.read(memory));
    fixture.graph.bindOutputPort("other", fixture.read(other)); fixture.graph.bindOutputPort("random", fixture.read(random));
    fixture.convert(); fixture.split(); partitionEvent(fixture);
    const std::string support = R"CPP(
static std::uint64_t next(std::uint64_t& state) {
    auto z = (state += UINT64_C(0x9e3779b97f4a7c15));
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    return z ^ (z >> 31);
}
)CPP";
    const std::string body = R"CPP(
for (unsigned epoch = 0; epoch < 3; ++epoch) {
    model.init(); model.eval();
    assert(model.memory[0][0] == 0x55 && model.memory[0][1] == 0x789);
    assert(model.memory[1][0] == 0x456 && model.memory[1][1] == 0x55);
    std::uint64_t local = 53, shared = UINT64_C(0x6a09e667f3bcc909);
    for (auto cell : model.other) assert(cell == static_cast<std::uint8_t>(next(local)));
    const auto low = next(shared), mid = next(shared), high = next(shared) & 3;
    assert(static_cast<std::uint64_t>(model.random) == low);
    assert(static_cast<std::uint64_t>(model.random >> 64) == mid);
    assert(static_cast<std::uint64_t>(model.random >> 128) == high);
}
)CPP";
    for (const auto budget : {16, 1024}) manualCase(fixture, "init-b" + std::to_string(budget), budget, support, body, false);
}

void testNonconvergence() {
    Fixture fixture;
    const auto one = fixture.constant(1, "1'b1");
    const auto state = fixture.state("oscillating", 1);
    fixture.graph.setOpKind(state, ::wolvrix::lib::dialect::grh::op::latch);
    const auto value = fixture.read(state);
    const auto inverted = fixture.compute(::wolvrix::lib::dialect::grh::op::bitNot, Fixture::type(1), {value});
    fixture.write(::wolvrix::lib::dialect::grh::op::latchWritePort, state, {one, inverted, one});
    fixture.graph.bindOutputPort("value", value);
    fixture.convert(); fixture.split(); partitionEvent(fixture);
    for (const auto budget : {16, 1024}) manualCase(fixture, "nonconvergence-b" + std::to_string(budget), budget, "", R"CPP(
for (unsigned epoch=0; epoch<3; ++epoch) {
    model.init(); bool rejected=false;
    try { model.eval(); }
    catch (const std::runtime_error& error) { rejected=std::string(error.what()).find("fixed-point round limit exceeded") != std::string::npos; }
    assert(rejected);
}
)CPP", false, {{"max-round", "4"}});
}

void testMemoryActivationAndCancellation() {
    Fixture fixture;
    const auto clock = fixture.input("clock"), enable = fixture.input("enable"), address = fixture.input("address", 5);
    const auto high = fixture.constant(8, "8'hff"), low = fixture.constant(8, "8'h0");
    const auto state = fixture.state("memory", 128, {16});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWriteArrayPort, state, {enable, address, high, clock});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWriteArrayPort, state, {enable, address, low, clock});
    fixture.graph.bindOutputPort("memory", fixture.read(state));
    run(fixture.design, "grh-to-grhsim", fixture.session);
    run(fixture.design, "split-event-output", fixture.session);
    partitionEvent(fixture);
    for (const auto budget : {16, 1024}) {
        const auto label = "memory-on-write-b" + std::to_string(budget);
        const std::string body = R"CPP(
for(unsigned epoch=0;epoch<3;++epoch) {
    model.init(); model.enable=1;
    for(unsigned address : {0,15,31}) {
        model.clock=0; model.address=address; model.eval();
        const auto before=model.perf_counters();
        model.clock=1; model.eval(); const auto after=model.perf_counters();
        for (auto cell : model.memory) assert(cell==0);
        assert(after.totalRoundCount-before.totalRoundCount==(address<16?2:1));
        assert(after.touchedWriteCount-before.touchedWriteCount==(address<16?2:0));
        const auto settled=model.perf_counters(); model.eval();
        assert(model.perf_counters().touchedWriteCount==settled.touchedWriteCount);
    }
}
)CPP";
        manualCase(fixture, label, budget, "", body, false);
    }
}

void testSystemVerilogMonitor() {
    namespace ingest = wolvrix::lib::ingest;
    const auto source = artifact("system-verilog-monitor.sv");
    {
        std::ofstream output(source);
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output << R"SV(module top(input bit clk, input bit [7:0] data, output bit [7:0] q);
    initial begin
        q = 0;
        $display("boot");
        $monitor("Q=%0d", q);
    end
    always @(posedge clk) begin
        q <= data;
        $strobe("S=%0d", q);
    end
endmodule
)SV";
    }
    ingest::IngestRequest request;
    request.sources = {{ingest::SourceLanguage::SystemVerilog, source, "sv"}};
    request.tops = {"top"};
    request.logLevel = wolvrix::lib::core::LogLevel::Off;
    request.pipeline = ingest::IngestPipeline::GrhPreFlatten;
    auto parsed = ingest::readSources(request);
    if (!parsed.success()) {
        std::string message = "SV monitor fixture ingest failed";
        for (const auto& entry : parsed.diagnostics) message += "\n" + entry.message;
        throw std::runtime_error(message);
    }
    ::wolvrix::lib::core::SessionStore session;
    auto& design = *parsed.design;
    run(design, "hier-flatten", session);
    run(design, "grh-to-grhsim", session);
    run(design, "split-event-output", session);
    run(design, "activity-partition", session);
    run(design, "split-compute-nba", session);
    manualCase(design, session, "system-verilog-monitor", 16, "#include <sstream>", R"CPP(
std::ostringstream output;
auto* previous = std::cout.rdbuf(output.rdbuf());
model.init();
model.eval();
model.eval();
model.data = 17;
model.clk = true;
model.eval();
model.eval();
std::cout.rdbuf(previous);
assert(model.q == 17);
assert(output.str() == "boot\nQ=0\nQ=17\nS=17\n");
)CPP", false, {});
}

void testUnclockedTaskActivation() {
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto data = fixture.input("data", 8);
    const auto one = fixture.constant(1, "1'b1");
    const auto random = fixture.compute(::wolvrix::lib::dialect::grh::op::systemFunction, Fixture::type(32), {});
    graph.setAttr(graph.valueDef(random), "name", std::string("random"));
    graph.bindOutputPort("random", random);
    const auto monitor = fixture.task("monitor", {one, data});
    fixture.convert();
    fixture.split();
    partitionEvent(fixture);
    require(owner(graph, monitor)[1] != owner(graph, graph.valueDef(random))[1],
            "Unclocked task was merged with a separately sampled call");
    manualCase(fixture, "unclocked-task-activation", 16, "#include <sstream>", R"CPP(
std::ostringstream output;
auto* previous = std::cout.rdbuf(output.rdbuf());
model.init();
model.eval();
model.eval();
model.data = 17;
model.eval();
model.eval();
std::cout.rdbuf(previous);
assert(output.str() == "0\n17\n");
)CPP", false);
}

void testDeferredTasks() {
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto clk = fixture.input("clk"), enable = fixture.input("enable");
    const auto moveMonitor = fixture.input("move_monitor"), update = fixture.input("update");
    const auto extra = fixture.input("extra", 8);
    const auto one = fixture.constant(1, "1'b1");
    const auto five = fixture.constant(8, "8'd5"), nine = fixture.constant(8, "8'd9");
    const auto seven = fixture.constant(8, "8'd7"), eleven = fixture.constant(8, "8'd11");
    const auto q = fixture.state("q", 8), triggered = fixture.state("triggered", 1);
    const auto displayed = fixture.state("displayed", 8);
    ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, q,
        {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'd5"}});
    const auto readQ = fixture.read(q), readTriggered = fixture.read(triggered);
    const auto readDisplayed = fixture.read(displayed);
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, q, {enable, nine, clk});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, q, {enable, five, clk});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, triggered, {one, one, clk});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, displayed, {enable, five, clk});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, displayed, {one, seven, readTriggered});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, displayed, {one, eleven, update});
    graph.bindOutputPort("q_out", readQ);
    graph.bindOutputPort("shown", readDisplayed);
    const auto format = [&](std::string text) {
        const ::wolvrix::lib::core::LogicalType type{::wolvrix::lib::core::ValueType::String, 0, false,
            ::wolvrix::lib::core::LogicDomain::TwoState, {}};
        const auto value = fixture.compute(::wolvrix::lib::dialect::grh::op::constant, type, {});
        graph.setAttr(graph.valueDef(value), "constValue", std::move(text));
        return value;
    };
    const auto random = fixture.compute(::wolvrix::lib::dialect::grh::op::systemFunction, Fixture::type(32), {});
    graph.setAttr(graph.valueDef(random), "name", std::string("random"));
    graph.bindOutputPort("random", random);
    const auto initial = fixture.task("monitor", {one, format("M=%0d"), readDisplayed});
    graph.setAttr(initial, "procKind", std::string("initial"));
    fixture.task("monitor", {one, format("D=%0d E=%0d"), readDisplayed, extra, moveMonitor}, {"posedge"});
    fixture.task("strobe", {enable, format("S=%0d"), readDisplayed, clk, readTriggered}, {"posedge", "posedge"});
    fixture.task("strobe", {enable, format("T=%0d"), readDisplayed, clk}, {"posedge"});
    const auto boot = fixture.task("display", {one, format("boot")});
    graph.setAttr(boot, "procKind", std::string("initial"));
    fixture.convert();
    fixture.split();
    // Put the random sample and the monitored read in one active partition.
    // Each Commit change to displayed re-enters that same partition.
    run(fixture.design, "activity-partition", fixture.session, {"-max-supernode-nodes=1"});
    const auto readOp = graph.valueDef(readDisplayed);
    const auto readOwner = owner(graph, readOp);
    const auto randomOwner = owner(graph, graph.valueDef(random));
    auto order = std::get<std::vector<std::string>>(*graph.metadata(sim::kComputePartitionOrder));
    require(std::erase(order, readOwner[1]) == 1, "Sample test did not remove exactly one partition");
    graph.setAttr(readOp, sim::kPartition, randomOwner);
    setTestComputeOrder(fixture, std::move(order));
    run(fixture.design, "split-compute-nba", fixture.session);
    const std::string support = R"CPP(
#include <iostream>
#include <sstream>
static std::uint32_t next(std::uint64_t& state) {
    auto z = (state += UINT64_C(0x9e3779b97f4a7c15));
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    return static_cast<std::uint32_t>(z ^ (z >> 31));
}
)CPP";
    const std::string body = R"CPP(
const auto evaluate = [](GrhSIM_top& instance) {
    std::ostringstream out;
    auto* saved = std::cout.rdbuf(out.rdbuf());
    instance.eval();
    std::cout.rdbuf(saved);
    return out.str();
};
model.init(); model.enable = true;
constexpr auto seed = UINT64_C(0x6a09e667f3bcc909);
std::uint64_t rng = seed;
assert(evaluate(model) == "boot\nM=0\n");
assert(model.random == next(rng));
assert(evaluate(model).empty());
assert(model.random == next(rng));
model.clk = true;
const auto before = model.perf_counters().totalRoundCount;
assert(evaluate(model) == "M=7\nS=7\nT=7\nS=7\n");
assert(model.perf_counters().totalRoundCount - before == 3);
assert(model.q_out == 5 && model.shown == 7);
assert(model.random == next(rng));
assert(evaluate(model).empty());
assert(model.random == next(rng));
model.extra = 2;
assert(evaluate(model).empty());
assert(model.random == next(rng));
model.move_monitor = true;
assert(evaluate(model) == "D=7 E=2\n");
assert(model.random == next(rng));
assert(evaluate(model).empty());
assert(model.random == next(rng));
model.extra = 3;
assert(evaluate(model) == "D=7 E=3\n");
assert(model.random == next(rng));
GrhSIM_top other;
other.init();
std::uint64_t otherRng = seed;
assert(evaluate(other) == "boot\nM=0\n");
assert(other.random == next(otherRng));
model.update = true;
assert(evaluate(model) == "D=11 E=3\n");
assert(model.random == next(rng));
assert(evaluate(other).empty());
assert(other.random == next(otherRng));
model.init();
assert(evaluate(model) == "boot\nM=0\n");
rng = seed;
assert(model.random == next(rng));
)CPP";
    for (const auto budget : {16, 1024})
        manualCase(fixture, "deferred-tasks-b" + std::to_string(budget), budget, support, body, false);
}

void testScalarCancellation() {
    Fixture cancel;
    namespace grh = wolvrix::lib::dialect::grh;
    const auto cancelClk = cancel.input("clk"), enabled = cancel.input("enable");
    const auto readerClk = cancel.input("reader_clk");
    const auto cancelOne = cancel.constant(1, "1'b1");
    const auto five = cancel.constant(8, "8'd5");
    const auto target = cancel.state("target", 8);
    grh::setStateInitSpec(cancel.graph, target, {{grh::InitKind::Constant, "8'd5"}});
    cancel.write(grh::op::registerWritePort, target, {enabled, cancel.constant(8, "8'd9"), cancelClk});
    cancel.write(grh::op::registerWritePort, target, {enabled, five, cancelClk});
    const auto targetRead = cancel.read(target);
    const auto capturedValue = cancel.compute(grh::op::bitXor, Fixture::type(8),
                                               {targetRead, cancel.constant(8, "8'd3")});
    const auto reader = cancel.graph.valueDef(capturedValue);
    cancel.graph.setOpSymbol(reader, cancel.graph.internSymbol("cancel_reader"));
    const auto captured = cancel.state("captured", 8);
    cancel.write(grh::op::registerWritePort, captured, {cancelOne, capturedValue, readerClk});
    // Both clock domains share this reader, so it remains scheduled independently.
    const auto sharedCaptured = cancel.state("shared_captured", 8);
    const auto sharedClk = cancel.input("shared_clk");
    cancel.write(grh::op::registerWritePort, sharedCaptured, {cancelOne, capturedValue, sharedClk});
    // Bit 3 rises in the intermediate value 9 and is clear in the settled value 5.
    const auto derived = cancel.compute(grh::op::sliceStatic, Fixture::type(1), {targetRead});
    cancel.graph.setAttr(cancel.graph.valueDef(derived), "sliceStart", int64_t{3});
    cancel.graph.setAttr(cancel.graph.valueDef(derived), "sliceEnd", int64_t{3});
    const auto derivedSeen = cancel.state("derived_seen", 1);
    cancel.write(grh::op::registerWritePort, derivedSeen, {cancelOne, cancelOne, derived});
    cancel.graph.bindOutputPort("result", targetRead);
    cancel.graph.bindOutputPort("captured", cancel.read(captured));
    cancel.graph.bindOutputPort("derived_seen", cancel.read(derivedSeen));
    cancel.convert();
    cancel.split();
    partitionEvent(cancel);
    manualCase(cancel, "scalar-cancellation", 16, batchActivityCounterSupport(1), R"CPP(
model.init(); model.enable = true; model.eval();
const auto before = model.perf_counters();
const auto reads = batchCounts(model)[0];
model.clk = true; model.eval();
const auto after = model.perf_counters();
assert(model.result == 5 && !model.derived_seen);
// The folded writer publishes the final value directly without activating the reader.
assert(after.totalRoundCount - before.totalRoundCount == 1);
assert(after.touchedWriteCount - before.touchedWriteCount == 1);
assert(after.touchedScalarStateCount == before.touchedScalarStateCount);
assert(batchCounts(model)[0] == reads);
model.reader_clk = true;
model.eval();
assert(model.captured == (5 ^ 3) && !model.derived_seen);
)CPP", false, {{"execution-counters", "on"}});
    bindBatchActivityCounters("scalar-cancellation", cancel.graph, {{reader, "operation"}});
}

void testWholeArrayWriteActivation() {
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto clock = fixture.input("whole_clock"), enable = fixture.input("whole_enable");
    const auto zero = fixture.constant(8, "8'h00"), one = fixture.constant(8, "8'h01");
    const auto makeArray = [&](::wolvrix::lib::core::ValueId element) {
        const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::arrayCreate);
        for (unsigned i = 0; i < 1024; ++i) graph.addOperand(op, element);
        const auto value = graph.createValue(Fixture::type(8192, {1024}));
        graph.addResult(op, value);
        return value;
    };
    const auto ones = makeArray(one), zeros = makeArray(zero);
    const auto state = fixture.state("whole_memory", 8192, {1024});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, state, {enable, ones, clock});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, state, {enable, zeros, clock});
    graph.bindOutputPort("whole", fixture.read(state));
    fixture.convert(); fixture.split();
    partitionEvent(fixture);
    const std::string body = R"CPP(
for (unsigned epoch = 0; epoch < 3; ++epoch) {
    model.init(); model.whole_enable = true; model.whole_clock = false; model.eval();
    const auto before = model.perf_counters();
    model.whole_clock = true; model.eval();
    const auto after = model.perf_counters();
    for (auto cell : model.whole) assert(cell == 0);
    assert(after.totalRoundCount - before.totalRoundCount == 2);
    assert(after.touchedWriteCount - before.touchedWriteCount == 2);
}
)CPP";
    for (const auto budget : {16u, 1024u})
        manualCase(fixture, "whole-array-on-write-b" + std::to_string(budget), budget, "", body, false);
}

void testWaveformContents() {
    Fixture fixture;
    const auto clock = fixture.input("clock"), data = fixture.input("data", 8), wide = fixture.input("wide", 130);
    const auto enable = fixture.input("enable");
    fixture.graph.addDeclaredSymbol(fixture.graph.valueSymbol(wide));
    const auto one = fixture.constant(1, "1'b1");
    const auto state = fixture.state("memory", 16, {2});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerFillPort, state, {one, data, clock});
    const auto inverse = fixture.compute(::wolvrix::lib::dialect::grh::op::bitNot, Fixture::type(8), {data});
    fixture.graph.setValueSymbol(inverse, fixture.graph.internSymbol("child$inverse"));
    fixture.graph.addDeclaredSymbol(fixture.graph.valueSymbol(inverse));
    fixture.graph.bindOutputPort("inverse", inverse);
    fixture.graph.bindOutputPort("memory", fixture.read(state));
    const auto held = fixture.state("held", 8);
    const auto payload = fixture.compute(::wolvrix::lib::dialect::grh::op::add, Fixture::type(8), {data, fixture.constant(8, "8'd7")});
    fixture.graph.setValueSymbol(payload, fixture.graph.internSymbol("writer_payload"));
    fixture.graph.addDeclaredSymbol(fixture.graph.valueSymbol(payload));
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, held, {enable, payload, clock});
    fixture.graph.bindOutputPort("held", fixture.read(held));
    fixture.convert(); fixture.split();
    partitionEvent(fixture);
    require(owner(fixture.graph, fixture.graph.valueDef(payload)).front() == "compute",
            "Observed writer payload must be evaluated in Compute");
    const std::string support = R"CPP(
#include "fstapi.h"
#include <map>
struct WaveValues {
    std::map<fstHandle,std::string> names;
    std::map<std::string,std::map<std::uint64_t,std::string>> values;
    static void change(void *user, std::uint64_t time, fstHandle handle, const unsigned char *bits) {
        auto& self=*static_cast<WaveValues*>(user);
        self.values[self.names.at(handle)][time]=reinterpret_cast<const char*>(bits);
    }
    std::string at(const std::string& name, std::uint64_t time) const {
        const auto& series=values.at(name); auto it=series.upper_bound(time);
        assert(it != series.begin()); return std::prev(it)->second;
    }
};
static std::string bits8(unsigned value) {
    std::string result(8,'0'); for(unsigned i=0;i<8;++i) result[7-i]='0'+((value>>i)&1); return result;
}
static void checkWave(const char *path) {
    auto *reader=fstReaderOpen(path); assert(reader);
    WaveValues wave;
    while (auto *hier=fstReaderIterateHier(reader)) if(hier->htyp==FST_HT_VAR)
        assert(wave.names.emplace(hier->u.var.handle,hier->u.var.name).second);
    fstReaderSetFacProcessMaskAll(reader);
    assert(fstReaderIterBlocks2(reader,WaveValues::change,nullptr,&wave,nullptr));
    for(unsigned step=0;step<4;++step) {
        const unsigned data=3+step*2, expected=step==0?0:step<3?5:9;
        assert(wave.at("memory[0]",step)==bits8(expected));
        assert(wave.at("memory[1]",step)==bits8(expected));
        assert(wave.at("child$inverse",step)==bits8((~data)&255));
        assert(wave.at("writer_payload",step)==bits8(data+7));
        assert(wave.at("held",step)==bits8(0));
        const auto wide=wave.at("wide",step); assert(wide.size()==130 && wide.front()=='1');
        assert(wide.substr(122)==bits8(step));
    }
    fstReaderClose(reader);
}
)CPP";
    for (const auto budget : {16, 1024}) manualCase(fixture, "waveform-b" + std::to_string(budget), budget, support, R"CPP(
for(unsigned epoch=0;epoch<3;++epoch) {
    const auto path="epoch"+std::to_string(epoch)+".fst";
    model.configure_waveform(true,path.c_str()); model.init();
    assert(model.waveform_enabled());
    for(unsigned step=0;step<4;++step) {
        model.clock=step&1; model.enable=0; model.data=3+step*2;
        model.wide=(static_cast<unsigned _BitInt(130)>(1)<<129)|step; model.eval();
    }
    model.configure_waveform(false); assert(!model.waveform_enabled()); checkWave(path.c_str());
}
)CPP");
}

// Recreate the frozen observations as ordinary GRH, without reading a legacy
// model. The separate comparison target supplies the frozen stimulus/ABI code.
void testInoutPhases() {
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto input = graph.createValue(graph.internSymbol("bus_read"), Fixture::type(8));
    const auto drive = fixture.input("drive", 8), enable = fixture.input("drive_enable");
    const auto clock = fixture.input("clock");
    const auto state = fixture.state("sample", 8);
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, state, {enable, input, clock});
    const auto busOutput = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(8), {drive});
    const auto busEnable = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(1), {enable});
    graph.bindInoutPort("bus", input, busOutput, busEnable);
    graph.bindOutputPort("sampled", fixture.read(state));
    fixture.convert();
    fixture.split();
    partitionEvent(fixture);
    const std::string body = R"CPP(
model.init();
model.bus_in = 42;
model.drive = 7;
model.eval();
assert(model.bus_out == 7 && !model.bus_oe && model.sampled == 0);
model.drive_enable = true;
model.clock = true;
model.eval();
assert(model.bus_out == 7 && model.bus_oe && model.sampled == 42);
model.bus_in = 52;
model.drive = 11;
model.eval();
assert(model.bus_out == 11 && model.bus_oe && model.sampled == 42);
)CPP";
    for (const auto budget : {16, 1024})
        manualCase(fixture, "inout-phases-b" + std::to_string(budget), budget, "", body, false);
}

void generateObservationModels() {
    testInoutPhases();
    for (const std::string label : {"dpi_smoke", "dpi_smoke_tu", "dpi_bit_abi", "random_function",
                                    "random_function_tu", "monitor_free", "monitor_event", "monitor_event_tu"}) {
        Fixture fixture;
        auto& graph = fixture.graph;
        const auto one = fixture.constant(1, "1'b1");
        const auto imported = [&](std::string name, const std::vector<std::string>& directions,
                                   const std::vector<int64_t>& widths, int64_t resultWidth) {
            const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport, graph.internSymbol(name));
            graph.setAttr(op, "argsDirection", directions); graph.setAttr(op, "argsWidth", widths);
            graph.setAttr(op, "argsSigned", std::vector<bool>(widths.size(), false));
            std::vector<std::string> names;
            for (std::size_t i = 0; i < widths.size(); ++i) names.push_back("arg" + std::to_string(i));
            graph.setAttr(op, "argsName", names);
            graph.setAttr(op, "hasReturn", true); graph.setAttr(op, "returnWidth", resultWidth);
            return op;
        };
        const auto call = [&](::wolvrix::lib::core::OperationId target, std::initializer_list<::wolvrix::lib::core::ValueId> args,
                               const std::vector<int32_t>& widths, bool event = false) {
            const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicCall);
            graph.setAttr(op, "targetImportSymbol", std::string(graph.getOperation(target).symbolText()));
            if (event) graph.setAttr(op, "eventEdge", std::vector<std::string>{"posedge"});
            for (const auto value : args) graph.addOperand(op, value);
            std::vector<::wolvrix::lib::core::ValueId> results;
            for (const auto width : widths) {
                results.push_back(graph.createValue(Fixture::type(width))); graph.addResult(op, results.back());
            }
            return results;
        };
        if (label.starts_with("dpi_smoke")) {
            const auto clk = fixture.input("clk"), a = fixture.input("a", 8), d = fixture.input("d", 8);
            const auto inc = imported("cpu_test_inc", {"input"}, {8}, 8);
            const auto dbl = imported("cpu_test_dbl", {"input"}, {8}, 8);
            const auto y = call(inc, {one, a}, {8})[0], z = call(dbl, {one, d, clk}, {8}, true)[0];
            const auto mask = fixture.constant(8, "8'hff");
            const auto q = fixture.state("q", 8), q2 = fixture.state("q2", 8);
            graph.setOpKind(q, ::wolvrix::lib::dialect::grh::op::latch); graph.setOpKind(q2, ::wolvrix::lib::dialect::grh::op::latch);
            fixture.write(::wolvrix::lib::dialect::grh::op::latchWritePort, q, {one, y, mask});
            fixture.write(::wolvrix::lib::dialect::grh::op::latchWritePort, q2, {one, z, mask});
            graph.bindOutputPort("o", fixture.read(q)); graph.bindOutputPort("o2", fixture.read(q2));
        } else if (label == "dpi_bit_abi") {
            const auto input = fixture.input("input");
            const auto target = imported("cpu_test_bit_abi", {"output", "input"}, {1, 1}, 1);
            const auto results = call(target, {one, input}, {1, 1});
            graph.bindOutputPort("returned", results[0]); graph.bindOutputPort("output", results[1]);
        } else if (label.starts_with("random_function")) {
            graph.bindOutputPort("echo", fixture.input("input"));
            const auto result = fixture.compute(::wolvrix::lib::dialect::grh::op::systemFunction, Fixture::type(32), {});
            graph.setAttr(graph.valueDef(result), "name", std::string("random"));
            graph.setAttr(graph.valueDef(result), "hasSideEffects", true);
            graph.bindOutputPort("o", result);
            graph.bindOutputPort("samples", fixture.compute(::wolvrix::lib::dialect::grh::op::arrayCreate,
                Fixture::type(128, {4}), {result, result, result, result}));
        } else if (label == "monitor_free") {
            const auto a = fixture.input("a"), b = fixture.input("b");
            const auto op = fixture.task("monitor", {one, a, b});
            graph.setAttr(op, "procKind", std::string("always")); graph.setAttr(op, "hasTiming", false);
        } else {
            const auto clk = fixture.input("clk"), a = fixture.input("a");
            const auto op = fixture.task("strobe", {one, a, clk}, {"posedge"});
            graph.setAttr(op, "procKind", std::string("always")); graph.setAttr(op, "hasTiming", false);
        }
        fixture.convert(); fixture.split(); partitionEvent(fixture);
        const auto path = artifact("observations") / label;
        std::filesystem::remove_all(path); std::filesystem::create_directories(path);
        { std::ofstream out(path / "graph.json"); out << json(fixture.design); }
        ::wolvrix::lib::core::EmitDiagnostics diagnostics; emit::GrhSimCpuStCpp emitter(&diagnostics);
        ::wolvrix::lib::core::EmitOptions options;
        options.outputDir = (path / "model").string(); options.session = &fixture.session;
        const bool split = label.ends_with("_tu");
        options.attributes = {{"max-function-lines", split ? "16" : "1024"},
                              {"max-tu-bytes", split ? "4096" : "1048576"}};
        if (!emitter.emit(fixture.design, options).success) {
            std::string text;
            for (const auto& entry : diagnostics.messages()) text += entry.message + '\n';
            throw std::runtime_error(label + ": " + text);
        }
        inspectFunctions(path / "model", split ? 16 : 1024);
    }
}
}

namespace {
void testSnapshotIdentityViews() {
    Fixture fixture; auto& graph = fixture.graph;
    const auto clock = fixture.input("identity_clock"), enable = fixture.input("identity_enable"), select = fixture.input("identity_select");
    const auto next = graph.createValue(graph.internSymbol("identity_next"), Fixture::type(512, {8}));
    graph.bindInputPort("identity_next", next);
    const auto source = fixture.state("identity_source", 512, {8});
    const auto saved = fixture.read(source); graph.bindOutputPort("identity_source_out", saved);
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, source, {enable, next, clock});
    const auto assemble = [&](bool reverse, std::string role) {
        std::vector<::wolvrix::lib::core::ValueId> parts;
        for (int64_t i = 0; i < 8; ++i) {
            const auto part = fixture.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, Fixture::type(64), {saved});
            graph.setAttr(graph.valueDef(part), "sliceStart", i * 64);
            graph.setAttr(graph.valueDef(part), "sliceEnd", i * 64 + 63); parts.push_back(part);
        }
        const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::arrayCreate, graph.internSymbol("identity_create_" + role));
        for (unsigned i = 0; i < 8; ++i) graph.addOperand(op, parts[reverse ? 7 - i : i]);
        const auto value = graph.createValue(Fixture::type(512, {8})); graph.addResult(op, value); return value;
    };
    const auto identity = assemble(false, "identity"), reordered = assemble(true, "reordered");
    const auto observed = assemble(false, "observed"); graph.bindOutputPort("identity_observed", observed);
    const auto flat = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(512), {identity});
    const auto shaped = fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(512, {8}), {flat});
    const auto payload = fixture.compute(::wolvrix::lib::dialect::grh::op::mux, Fixture::type(512), {select, shaped, fixture.constant(512, "0")});
    const auto target = fixture.state("identity_target", 512, {8}), reverseTarget = fixture.state("identity_reverse", 512, {8});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, target, {enable, payload, clock});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, reverseTarget, {enable, reordered, clock});
    graph.bindOutputPort("identity_target_out", fixture.read(target));
    graph.bindOutputPort("identity_reverse_out", fixture.read(reverseTarget));
    run(fixture.design, "grh-to-grhsim", fixture.session); fixture.split(); partitionEvent(fixture);
    for (const auto budget : {16, 1024}) {
        const auto label = "snapshot-identity-b" + std::to_string(budget);
        manualCase(fixture, label, budget, "", R"CPP(
for(unsigned epoch=0;epoch<3;++epoch) {
    model.init(); std::array<std::uint64_t,8> saved{}, target{}, reversed{};
    for(unsigned step=0;step<12;++step) {
        model.identity_clock=0; model.identity_enable=step%4!=2; model.identity_select=step%3!=0;
        for(unsigned i=0;i<8;++i) model.identity_next[i]=UINT64_C(0x123456789abcdef0)^(epoch*101+step*37+i*19);
        model.eval(); model.identity_clock=1; model.eval();
        if(model.identity_enable) {
            for(unsigned i=0;i<8;++i) { target[i]=model.identity_select?saved[i]:0; reversed[i]=saved[7-i]; }
            saved=model.identity_next;
        }
        assert(model.identity_source_out==saved && model.identity_observed==saved);
        assert(model.identity_target_out==target && model.identity_reverse_out==reversed);
        model.eval(); assert(model.identity_target_out==target && model.identity_reverse_out==reversed);
    }
}
)CPP", true, {{"execution-counters", "on"}});
        const auto manifest = readFile(artifact(label) / "model/manifest.json");
        const auto elided = manifest.substr(manifest.find("\"elided_operations\""));
        bool observedSite = false;
        for (const auto op : graph.operations()) {
            const auto name = std::string(graph.getOperation(op).symbolText());
            if (name.find("identity_create_") == std::string::npos) continue;
            const bool removed = elided.find("\"" + name + "\"") != std::string::npos;
            if (name.find("identity_create_reordered") != std::string::npos) require(!removed, "Reordered ArrayCreate was identity-elided");
            if (name.find("identity_create_observed") != std::string::npos && !removed)
                observedSite |= manifest.find("\"operation\":\"" + name + "\"") != std::string::npos;
        }
        require(observedSite, "Observed ArrayCreate lost its execution counter");
    }
}

void testLeafAssemblyViews() {
    Fixture fixture; auto& graph = fixture.graph;
    const auto clock = fixture.input("leaf_clock"), enableA = fixture.input("leaf_enable_a");
    const auto enableB = fixture.input("leaf_enable_b"), index = fixture.input("leaf_index", 8);
    const auto next = graph.createValue(graph.internSymbol("leaf_next"), Fixture::type(1344, {224, 3}));
    graph.bindInputPort("leaf_next", next);
    const auto source = fixture.state("leaf_source", 1344, {224, 3});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, source, {enableA, next, clock});
    graph.bindOutputPort("leaf_source_out", fixture.read(source));
    std::map<std::string, std::vector<std::string>> sites;
    const auto tag = [&](::wolvrix::lib::core::ValueId value, const std::string& role) {
        const auto name = "leaf_" + role;
        graph.setOpSymbol(graph.valueDef(value), graph.internSymbol(name)); sites[role].push_back(name); return value;
    };
    // sn4296: 224 rows of three 2-bit leaves, with one selected row
    // repeated 32 times above the complete old-state snapshot.
    const auto assemble = [&](const std::string& role) {
        const auto row = fixture.read(source, {index});
        const auto flat = tag(fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(6), {row}), role + "_row");
        const auto repeat = tag(fixture.compute(::wolvrix::lib::dialect::grh::op::replicate, Fixture::type(192), {flat}), role + "_repeat");
        graph.setAttr(graph.valueDef(repeat), "rep", int64_t{32});
        const auto whole = tag(fixture.read(source), role + "_snapshot");
        const auto concat = tag(fixture.compute(::wolvrix::lib::dialect::grh::op::concat, Fixture::type(1536), {repeat, whole}), role + "_concat");
        return tag(fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(1536, {256, 3}), {concat}), role + "_result");
    };
    graph.bindOutputPort("leaf_live", assemble("live"));
    std::vector<::wolvrix::lib::core::OperationId> writers;
    for (unsigned i = 0; i < 3; ++i) {
        const auto target = fixture.state("leaf_target" + std::to_string(i), 1536, {256, 3});
        const auto payload = assemble("target" + std::to_string(i));
        writers.push_back(fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, target, {i == 1 ? enableB : enableA, payload, clock}));
        graph.bindOutputPort("leaf_target" + std::to_string(i), fixture.read(target));
    }
    run(fixture.design, "grh-to-grhsim", fixture.session);
    run(fixture.design, "split-event-output", fixture.session);
    partitionEvent(fixture);
    require(std::all_of(writers.begin(), writers.end(), [&](const auto writer) {
        return owner(graph, writer).front() == "compute";
    }), "Independent leaf assembly writers must stay in Compute");
    for (const auto& [role, names] : sites) for (const auto& name : names)
        require(bool(graph.findOperation(name)), "Leaf assembly fixture lost operation: " + role);
    const std::string body = R"CPP(
for (unsigned epoch = 0; epoch < 3; ++epoch) {
    model.init();
    std::array<std::array<std::uint8_t,3>,224> saved{};
    std::array<std::array<std::array<std::uint8_t,3>,256>,3> expected{};
    const auto assemble = [&](const auto& data, unsigned index) {
        std::array<std::array<std::uint8_t,3>,256> result{};
        for (unsigned row = 0; row < 224; ++row) result[row] = data[row];
        if (index < 224) for (unsigned row = 224; row < 256; ++row) result[row] = data[index];
        return result;
    };
    for (unsigned step = 0; step < 16; ++step) {
        model.leaf_clock = 0; model.leaf_enable_a = step % 4 != 1; model.leaf_enable_b = step % 3 == 1;
        model.leaf_index = step % 4 == 3 ? 255 : (step * 37 + epoch * 13) % 224;
        for (unsigned row = 0; row < 224; ++row) for (unsigned col = 0; col < 3; ++col)
            model.leaf_next[row][col] = (row + col * 3 + step * 2 + epoch) & 3;
        model.eval(); const auto old = assemble(saved, model.leaf_index);
        assert(model.leaf_live == old);
        model.leaf_clock = 1; model.eval();
        if (model.leaf_enable_a) { expected[0] = old; expected[2] = old; saved = model.leaf_next; }
        if (model.leaf_enable_b) expected[1] = old;
        assert(model.leaf_source_out == saved && model.leaf_live == assemble(saved, model.leaf_index));
        assert(model.leaf_target0 == expected[0] && model.leaf_target1 == expected[1] && model.leaf_target2 == expected[2]);
        model.eval();
        assert(model.leaf_target0 == expected[0] && model.leaf_target1 == expected[1] && model.leaf_target2 == expected[2]);
    }
}
)CPP";
    for (const auto budget : {16, 1024}) {
        const auto label = "leaf-assembly-b" + std::to_string(budget);
        manualCase(fixture, label, budget, "", body, false, {{"execution-counters", "on"}});
        const auto manifest = readFile(artifact(label) / "model/manifest.json");
        const auto elided = manifest.substr(manifest.find("\"elided_operations\""));
        for (const auto& [role, names] : sites) for (const auto& name : names) {
            if (role.ends_with("_repeat") || role.ends_with("_concat"))
                require(elided.find("\"" + name + "\"") != std::string::npos, "Private leaf assembly scalar was materialized: " + role);
            if (role.ends_with("_snapshot"))
                require(elided.find("\"" + name + "\"") == std::string::npos &&
                            manifest.find("\"operation\":\"" + name + "\"") != std::string::npos,
                        "Leaf assembly removed a RegisterRead snapshot");
        }
        std::string generated;
        for (const auto& entry : std::filesystem::directory_iterator(artifact(label) / "model"))
            if (entry.path().extension() == ".cpp" || entry.path().extension() == ".hpp") generated += readFile(entry.path());
        require(generated.find("_BitInt(1344)") == std::string::npos && generated.find("_BitInt(1536)") == std::string::npos,
                "Leaf assembly retained a whole-array wide scalar pack");
    }
}


void testLeafAssemblyEdges() {
    Fixture edges; auto& edgeGraph = edges.graph;
    std::map<std::string, std::vector<std::string>> edgeSites;
    const auto edgeInput = [&](std::string_view name, const ::wolvrix::lib::core::LogicalType& type) {
        const auto value = edgeGraph.createValue(edgeGraph.internSymbol(name), type);
        edgeGraph.bindInputPort(name, value); return value;
    };
    const auto edgeTag = [&](::wolvrix::lib::core::ValueId value, const std::string& role) {
        const auto name = "leaf_edge_" + role;
        edgeGraph.setOpSymbol(edgeGraph.valueDef(value), edgeGraph.internSymbol(name)); edgeSites[role].push_back(name); return value;
    };
    const auto edgeClock = edges.input("edge_clock"), edgeEnable = edges.input("edge_enable");
    const auto secondClock = edges.input("edge_second_clock");
    const auto select = edges.input("edge_select"), nibble = edges.input("edge_nibble", 4);
    auto signedLeaves = Fixture::type(64, {2, 8}); signedLeaves.isSigned = true;
    const auto signedData = edgeInput("edge_signed", signedLeaves);
    const auto tiny = edgeInput("edge_tiny", Fixture::type(16, {2, 2}));
    const auto repeated = edgeTag(edges.compute(::wolvrix::lib::dialect::grh::op::replicate, Fixture::type(16), {nibble}), "signed_repeat");
    edgeGraph.setAttr(edgeGraph.valueDef(repeated), "rep", int64_t{4});
    auto signedNibbleType = Fixture::type(4); signedNibbleType.isSigned = true;
    const auto signedNibble = edgeTag(edges.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, signedNibbleType, {signedData}), "single_signed");
    edgeGraph.setAttr(edgeGraph.valueDef(signedNibble), "sliceStart", int64_t{0});
    edgeGraph.setAttr(edgeGraph.valueDef(signedNibble), "sliceEnd", int64_t{3});
    const auto lowNibbles = edges.compute(::wolvrix::lib::dialect::grh::op::replicate, Fixture::type(124), {nibble});
    edgeGraph.setAttr(edgeGraph.valueDef(lowNibbles), "rep", int64_t{31});
    const auto singleSignedConcat = edges.compute(::wolvrix::lib::dialect::grh::op::concat, Fixture::type(128), {signedNibble, lowNibbles});
    edgeGraph.bindOutputPort("edge_single_signed", edges.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(128, {32}), {singleSignedConcat}));
    const auto forward = edgeTag(edges.compute(::wolvrix::lib::dialect::grh::op::concat, Fixture::type(96), {tiny, repeated, signedData}), "signed_forward");
    const auto reverse = edgeTag(edges.compute(::wolvrix::lib::dialect::grh::op::concat, Fixture::type(96), {signedData, repeated, tiny}), "signed_reverse");
    const auto chosen = edgeTag(edges.compute(::wolvrix::lib::dialect::grh::op::mux, Fixture::type(96), {select, forward, reverse}), "signed_mux");
    auto signedResult = Fixture::type(96, {2, 3, 4}); signedResult.isSigned = true;
    edgeGraph.bindOutputPort("edge_signed_result", edges.compute(::wolvrix::lib::dialect::grh::op::assign, signedResult, {chosen}));
    edgeGraph.bindOutputPort("edge_shaped_mux", edgeTag(edges.compute(::wolvrix::lib::dialect::grh::op::mux, signedResult,
        {select, forward, reverse}), "root_shaped_mux"));
    const auto five = edges.input("edge_five", 5), low70 = edgeInput("edge_low70", Fixture::type(70, {14}));
    const auto bad = edgeTag(edges.compute(::wolvrix::lib::dialect::grh::op::concat, Fixture::type(75), {five, low70}), "misaligned");
    edgeGraph.bindOutputPort("edge_misaligned", edges.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(75, {25}), {bad}));
    const auto stopData = edgeInput("edge_stop_data", Fixture::type(64, {8}));
    const auto wideScalar = [&](const std::string& role) {
        return edgeTag(edges.compute(::wolvrix::lib::dialect::grh::op::concat, Fixture::type(128), {stopData, stopData}), role);
    };
    const auto stored = wideScalar("stored");
    edgeGraph.setValueSymbol(stored, edgeGraph.internSymbol("edge_stored_value"));
    edgeGraph.addDeclaredSymbol(edgeGraph.valueSymbol(stored));
    const auto observed = wideScalar("observed");
    edgeGraph.setValueSymbol(observed, edgeGraph.internSymbol("edge_observed_value"));
    edgeGraph.addDeclaredSymbol(edgeGraph.valueSymbol(observed));
    edgeGraph.bindOutputPort("edge_stored", edges.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(128, {16}), {stored}));
    edgeGraph.bindOutputPort("edge_observed", edges.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(128, {16}), {observed}));
    const auto cross = wideScalar("cross_owner");
    edgeGraph.bindOutputPort("edge_cross_live", edges.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(128, {16}), {cross}));
    const auto crossTarget = edges.state("edge_cross_target", 128, {16});
    const auto crossPayload = edges.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(128, {16}), {cross});
    edges.write(::wolvrix::lib::dialect::grh::op::registerWritePort, crossTarget,
                {edgeEnable, crossPayload, edgeClock});
    edgeGraph.bindOutputPort("edge_cross_saved", edges.read(crossTarget));
    const auto crossSecond = edges.state("edge_cross_second", 128, {16});
    const auto secondPayload = edges.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(128, {16}), {cross});
    edges.write(::wolvrix::lib::dialect::grh::op::registerWritePort, crossSecond,
                {edgeEnable, secondPayload, secondClock});
    edgeGraph.bindOutputPort("edge_cross_second", edges.read(crossSecond));

    // One 64-bit intermediate can be a terminal for 32-bit leaves and an
    // expandable concat for 1-bit leaves. The first plan still needs its value.
    const auto high3 = edges.input("edge_high3", 3), low61 = edges.input("edge_low61", 61);
    const auto mixed = edgeTag(edges.compute(::wolvrix::lib::dialect::grh::op::concat, Fixture::type(64), {high3, low61}), "mixed_terminal");
    const auto mixedConcat = edges.compute(::wolvrix::lib::dialect::grh::op::concat, Fixture::type(128), {mixed, mixed});
    const auto mixedWords = edges.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(128, {4}), {mixedConcat});
    const auto mixedBits = edges.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(128, {128}), {mixedConcat});
    edgeGraph.bindOutputPort("edge_mixed_words", mixedWords);
    edgeGraph.bindOutputPort("edge_mixed_bits", mixedBits);
    const auto control = edgeTag(edges.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(1), {select}), "mux_control");
    const auto controlRepeat = edges.compute(::wolvrix::lib::dialect::grh::op::replicate, Fixture::type(128), {control});
    edgeGraph.setAttr(edgeGraph.valueDef(controlRepeat), "rep", int64_t{128});
    const auto controlMux = edges.compute(::wolvrix::lib::dialect::grh::op::mux, Fixture::type(128), {control, controlRepeat, mixedConcat});
    edgeGraph.bindOutputPort("edge_control_bits", edges.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(128, {128}), {controlMux}));

    run(edges.design, "grh-to-grhsim", edges.session); edges.split(); partitionEvent(edges);
    require(owner(edgeGraph, edgeGraph.valueDef(mixed)) == owner(edgeGraph, edgeGraph.valueDef(mixedWords)) &&
                owner(edgeGraph, edgeGraph.valueDef(mixed)) == owner(edgeGraph, edgeGraph.valueDef(mixedBits)),
            "Mixed-leaf terminal fixture unexpectedly crossed an execution owner");
    for (const auto value : {cross, crossPayload, secondPayload}) {
        const auto path = owner(edgeGraph, edgeGraph.valueDef(value));
        require(path.size() == 3 && path.front() == "compute",
                "Shared writer payload was lost from Compute");
    }
    for (const auto& [role, names] : edgeSites) for (const auto& name : names)
        require(bool(edgeGraph.findOperation(name)), "Leaf assembly edge fixture lost operation: " + role);
    const std::string edgeBody = R"CPP(
for (unsigned epoch = 0; epoch < 3; ++epoch) {
    model.init(); std::array<std::uint8_t,16> saved{};
    for (unsigned step = 0; step < 16; ++step) {
        model.edge_clock = 0; model.edge_second_clock = 0; model.edge_enable = step % 3 != 0; model.edge_select = step % 2;
        model.edge_nibble = (step * 3 + epoch) & 15; model.edge_five = (step * 7 + epoch) & 31;
        model.edge_high3 = (step + epoch) & 7;
        model.edge_low61 = (UINT64_C(0x123456789abcdef) * (step + 1) + epoch) & ((UINT64_C(1) << 61) - 1);
        for (unsigned i = 0; i < 16; ++i) model.edge_signed[i / 8][i % 8] = static_cast<std::int8_t>(((i * 7 + step * 5 + epoch) & 15) - 8);
        for (unsigned i = 0; i < 4; ++i) model.edge_tiny[i / 2][i % 2] = (step * 3 + i * 7 + epoch) & 15;
        for (unsigned i = 0; i < 14; ++i) model.edge_low70[i] = (step * 11 + i * 7 + epoch) & 31;
        for (unsigned i = 0; i < 8; ++i) model.edge_stop_data[i] = (step * 13 + i * 29 + epoch) & 255;
        model.eval();
        const unsigned repeat = model.edge_nibble * 0x1111;
        for (unsigned i = 0; i < 32; ++i)
            assert(model.edge_single_signed[i] == (i == 31 ? (unsigned(model.edge_signed[0][0]) & 15) : model.edge_nibble));
        unsigned __int128 source = 0; unsigned tiny = 0;
        for (unsigned i = 0; i < 16; ++i) source |= static_cast<unsigned __int128>(unsigned(model.edge_signed[i / 8][i % 8]) & 15) << (i * 4);
        for (unsigned i = 0; i < 4; ++i) tiny |= unsigned(model.edge_tiny[i / 2][i % 2]) << (i * 4);
        const unsigned __int128 signedExpected = model.edge_select ? source | (static_cast<unsigned __int128>(repeat) << 64) |
            (static_cast<unsigned __int128>(tiny) << 80) : tiny | (static_cast<unsigned __int128>(repeat) << 16) | (source << 32);
        for (unsigned i = 0; i < 24; ++i)
            assert(unsigned(model.edge_signed_result[i / 12][i / 4 % 3][i % 4]) == ((signedExpected >> (i * 4)) & 15));
        assert(model.edge_shaped_mux == model.edge_signed_result);
        unsigned __int128 misaligned = static_cast<unsigned __int128>(model.edge_five) << 70;
        for (unsigned i = 0; i < 14; ++i) misaligned |= static_cast<unsigned __int128>(model.edge_low70[i]) << (i * 5);
        for (unsigned i = 0; i < 25; ++i) assert(model.edge_misaligned[i] == ((misaligned >> (i * 3)) & 7));
        for (unsigned i = 0; i < 16; ++i) {
            const auto value = model.edge_stop_data[i % 8];
            assert(model.edge_stored[i] == value && model.edge_observed[i] == value && model.edge_cross_live[i] == value);
        }
        const std::uint64_t mixed = (std::uint64_t(model.edge_high3) << 61) | model.edge_low61;
        for (unsigned i = 0; i < 4; ++i) assert(model.edge_mixed_words[i] == std::uint32_t(mixed >> (32 * (i % 2))));
        for (unsigned i = 0; i < 128; ++i) {
            const bool bit = (mixed >> (i % 64)) & 1;
            assert(model.edge_mixed_bits[i] == bit && model.edge_control_bits[i] == (model.edge_select ? true : bit));
        }
        model.edge_clock = 1; model.edge_second_clock = 1; model.eval();
        if (model.edge_enable) for (unsigned i = 0; i < 16; ++i) saved[i] = model.edge_stop_data[i % 8];
        assert(model.edge_cross_saved == saved && model.edge_cross_second == saved);
    }
}
)CPP";
    for (const auto budget : {16, 1024}) {
        const auto label = "leaf-assembly-edges-b" + std::to_string(budget);
        manualCase(edges, label, budget, "", edgeBody, true, {{"execution-counters", "on"}});
        const auto manifest = readFile(artifact(label) / "model/manifest.json");
        const auto elided = manifest.substr(manifest.find("\"elided_operations\""));
        for (const auto& [role, names] : edgeSites) for (const auto& name : names) {
            const bool removed = elided.find("\"" + name + "\"") != std::string::npos;
            if (role.starts_with("signed_") || role == "cross_owner")
                require(removed, "Private leaf assembly scalar did not elide: " + role);
            else require(!removed && manifest.find("\"operation\":\"" + name + "\"") != std::string::npos,
                         "Required leaf assembly terminal lost materialization or counters: " + role);
        }
    }
}

void testLeafAssemblyConstants() {
    Fixture fixture; auto& graph = fixture.graph;
    std::vector<std::pair<::wolvrix::lib::core::OperationId, std::string>> placements;
    std::map<std::string, ::wolvrix::lib::core::OperationId> sites;
    const auto place = [&](::wolvrix::lib::core::ValueId value, const std::string& role, const std::string& key = "main") {
        const auto op = graph.valueDef(value);
        graph.setOpSymbol(op, graph.internSymbol("leaf_constant_" + role));
        placements.emplace_back(op, key); sites.emplace(role, op); return value;
    };
    const auto constant = [&](const std::string& role, const std::string& text, int width = 80,
                              const std::string& key = "main") {
        auto type = Fixture::type(width); type.isSigned = true;
        const auto value = place(fixture.compute(::wolvrix::lib::dialect::grh::op::constant, type, {}), role, key);
        graph.setAttr(graph.valueDef(value), "constValue", text); return value;
    };
    const auto select = fixture.input("leaf_constant_select");
    std::vector<::wolvrix::lib::core::ValueId> inputs;
    std::string prepare;
    for (unsigned i = 0; i < 16; ++i) {
        const auto name = "leaf_constant_input" + std::to_string(i);
        inputs.push_back(fixture.input(name));
        prepare += "m." + name + "=((step*13+epoch*7) >> " + std::to_string(i % 5) + ")&1; "
            "low|=unsigned(m." + name + ")<<" + std::to_string(i) + ";\n";
    }
    const auto lowOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::concat);
    const auto low = graph.createValue(Fixture::type(16));
    for (auto i = inputs.rbegin(); i != inputs.rend(); ++i) graph.addOperand(lowOp, *i);
    graph.addResult(lowOp, low); place(low, "low");
    // The low 17 bits are zero, the next 23 are one, and the high 40 alternate.
    // A signed source also checks that leaf extraction uses packed bits.
    const std::string image = "80'sh" "aaaa" "aaaaaafffffe0000";
    const std::string inverse = "80'sh" "5555" "555555000001ffff";
    const auto a = constant("private_a", image), b = constant("private_b", inverse);
    const auto direct = place(fixture.compute(::wolvrix::lib::dialect::grh::op::concat, Fixture::type(96), {a, low}), "direct_concat");
    graph.bindOutputPort("leaf_constant_bits", place(fixture.compute(::wolvrix::lib::dialect::grh::op::assign,
        Fixture::type(96, {96}), {direct}), "direct_result"));
    auto duplicate = place(fixture.compute(::wolvrix::lib::dialect::grh::op::concat, Fixture::type(160), {a, a}), "private_duplicate_concat");
    for (unsigned i = 0; i < 24; ++i)
        duplicate = place(fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(160), {duplicate}),
            "private_chain" + std::to_string(i));
    graph.bindOutputPort("leaf_constant_duplicate", place(fixture.compute(::wolvrix::lib::dialect::grh::op::assign,
        Fixture::type(160, {160}), {duplicate}), "duplicate_result"));
    const auto chosen = place(fixture.compute(::wolvrix::lib::dialect::grh::op::mux, Fixture::type(80), {select, a, b}), "private_mux");
    const auto assembled = place(fixture.compute(::wolvrix::lib::dialect::grh::op::concat, Fixture::type(96), {chosen, low}), "private_concat");
    std::string verify;
    for (const int width : {1, 2, 4, 8}) {
        auto type = Fixture::type(96, {2, 48 / width}); type.isSigned = true;
        const auto role = "signed" + std::to_string(width);
        graph.bindOutputPort("leaf_constant_" + role,
            place(fixture.compute(::wolvrix::lib::dialect::grh::op::assign, type, {assembled}), role + "_result"));
        verify += "for(unsigned i=0;i<" + std::to_string(96 / width) + ";++i) assert((unsigned(m.leaf_constant_" + role +
            "[i/" + std::to_string(48 / width) + "][i%" + std::to_string(48 / width) + "])&" +
            std::to_string((1u << width) - 1) + ")==leafConstantExpected(low,i*" + std::to_string(width) + ',' +
            std::to_string(width) + ",!m.leaf_constant_select));\n";
    }
    // Long equal runs must become bounded loops, including explicit zero writes.
    const auto pressure = constant("private_pressure", "4096'h" + std::string(512, 'a') +
        std::string(256, 'f') + std::string(256, '0'), 4096);
    const auto pressureConcat = place(fixture.compute(::wolvrix::lib::dialect::grh::op::concat, Fixture::type(4112),
        {pressure, low}), "pressure_concat");
    graph.bindOutputPort("leaf_constant_pressure", place(fixture.compute(::wolvrix::lib::dialect::grh::op::assign,
        Fixture::type(4112, {4112}), {pressureConcat}), "pressure_result"));

    const auto preserved = [&](const std::string& role, const std::string& sourceOwner = "main",
                               const std::string& resultOwner = "main") {
        const auto value = constant(role + "_constant", image, 80, sourceOwner);
        const auto concat = place(fixture.compute(::wolvrix::lib::dialect::grh::op::concat, Fixture::type(96),
            {value, low}), role + "_concat", sourceOwner);
        graph.bindOutputPort("leaf_constant_" + role, place(fixture.compute(::wolvrix::lib::dialect::grh::op::assign,
            Fixture::type(96, {96}), {concat}), role + "_result", resultOwner));
        return std::pair{value, concat};
    };
    const auto [live, liveConcat] = preserved("live");
    const auto mask = place(fixture.compute(::wolvrix::lib::dialect::grh::op::replicate, Fixture::type(96), {select}), "packed_mask");
    graph.setAttr(graph.valueDef(mask), "rep", int64_t{96});
    graph.bindOutputPort("leaf_constant_packed", place(fixture.compute(::wolvrix::lib::dialect::grh::op::bitXor,
        Fixture::type(96), {liveConcat, mask}), "packed_result"));
    // A live scalar constant consumer separately pins the old literal operation.
    graph.bindOutputPort("leaf_constant_scalar", place(fixture.compute(::wolvrix::lib::dialect::grh::op::bitXor,
        Fixture::type(80), {live, low}), "scalar_result"));
    const auto [cross, crossConcat] = preserved("cross", "cross_source", "cross_remote");
    graph.bindOutputPort("leaf_constant_cross_local", place(fixture.compute(::wolvrix::lib::dialect::grh::op::assign,
        Fixture::type(96, {96}), {crossConcat}), "cross_local_result", "cross_source"));
    const auto [observed, observedConcat] = preserved("observed");
    for (const auto value : {observed, observedConcat}) {
        graph.setValueSymbol(value, graph.internSymbol(value == observed ?
            "leaf_constant_observed_value" : "leaf_constant_observed_concat_value"));
        graph.addDeclaredSymbol(graph.valueSymbol(value));
    }
    const auto [stored, storedConcat] = preserved("stored");
    const auto [output, outputConcat] = preserved("output");
    graph.bindOutputPort("leaf_constant_output_scalar", output);
    (void)cross; (void)storedConcat; (void)outputConcat;

    const auto clock = fixture.input("leaf_constant_clock"), enable = fixture.input("leaf_constant_enable");
    const auto saved = fixture.state("leaf_constant_saved", 96, {96});
    const auto sinkTag = [&](::wolvrix::lib::core::ValueId value, const std::string& role) {
        return place(value, role, "commit_payload");
    };
    const auto sinkA = sinkTag(fixture.constant(80, image), "sink_private_a");
    const auto sinkB = sinkTag(fixture.constant(80, inverse), "sink_private_b");
    const auto sinkMux = sinkTag(fixture.compute(::wolvrix::lib::dialect::grh::op::mux, Fixture::type(80),
        {select, sinkA, sinkB}), "sink_private_mux");
    const auto sinkConcat = sinkTag(fixture.compute(::wolvrix::lib::dialect::grh::op::concat, Fixture::type(96),
        {sinkMux, low}), "sink_private_concat");
    const auto sinkPayload = sinkTag(fixture.compute(::wolvrix::lib::dialect::grh::op::assign, Fixture::type(96, {96}),
        {sinkConcat}), "sink_payload");
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, saved, {enable, sinkPayload, clock});
    graph.bindOutputPort("leaf_constant_saved", place(fixture.read(saved), "saved_read", "commit_payload"));

    // Anchor each original output cone in Compute with a scalar DPI consumer.
    // Array probes select one leaf without adding a pressure-width packed ABI.
    std::vector<::wolvrix::lib::core::ValueId> arguments;
    std::vector<std::string> argumentNames;
    std::vector<int64_t> argumentWidths;
    std::vector<bool> argumentSigns;
    std::string anchorSupport = "extern \"C\" std::uint8_t leaf_constant_anchor(";
    for (const auto& port : graph.outputPorts()) {
        auto value = port.value;
        if (!graph.valueShape(value).empty()) {
            value = place(fixture.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, Fixture::type(1), {value}),
                "probe_" + port.name, "audit");
            graph.setAttr(graph.valueDef(value), "sliceStart", int64_t{0});
            graph.setAttr(graph.valueDef(value), "sliceEnd", int64_t{0});
        }
        const auto type = graph.valueLogicalType(value);
        if (!arguments.empty()) anchorSupport += ',';
        anchorSupport += type.width > 64 ? "const unsigned _BitInt(128)&" : "std::uint8_t";
        anchorSupport += " p" + std::to_string(arguments.size());
        argumentNames.push_back("p" + std::to_string(arguments.size()));
        argumentWidths.push_back(type.width); argumentSigns.push_back(type.isSigned); arguments.push_back(value);
    }
    // A real crossing retains an unobserved boundary store for the pure constant.
    anchorSupport += ",const unsigned _BitInt(128)& p" + std::to_string(arguments.size());
    argumentNames.push_back("p" + std::to_string(arguments.size()));
    argumentWidths.push_back(80); argumentSigns.push_back(true); arguments.push_back(stored);
    anchorSupport += ") { return 0; }\n";
    const auto imported = graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport, graph.internSymbol("leaf_constant_anchor"));
    graph.setAttr(imported, "argsName", argumentNames);
    graph.setAttr(imported, "argsDirection", std::vector<std::string>(arguments.size(), "input"));
    graph.setAttr(imported, "argsWidth", argumentWidths); graph.setAttr(imported, "argsSigned", argumentSigns);
    graph.setAttr(imported, "hasReturn", true); graph.setAttr(imported, "returnWidth", int64_t{8});
    const auto call = graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicCall);
    graph.setAttr(call, "targetImportSymbol", std::string("leaf_constant_anchor")); graph.addOperand(call, select);
    for (const auto value : arguments) graph.addOperand(call, value);
    const auto called = graph.createValue(Fixture::type(8)); graph.addResult(call, called); place(called, "anchor_result", "audit");
    graph.bindOutputPort("leaf_constant_anchor_result", called);

    run(fixture.design, "grh-to-grhsim", fixture.session); fixture.split();
    run(fixture.design, "activity-partition", fixture.session);
    using namespace wolvrix::lib::core;
    const std::unordered_map<OperationId, std::string, OperationIdHash> placementByOp(
        placements.begin(), placements.end());
    for (const auto op : graph.operations()) {
        const auto path = owner(graph, op);
        if (path.size() != 3 || path.front() != "compute") continue;
        const auto placement = placementByOp.find(op);
        // Conversion adds the unconditional fire and DPI argument views.
        const std::string key = wolvrix::lib::dialect::grhsim::isWriter(graph.opKind(op)) ? "writers" :
            placement == placementByOp.end() ? "audit" : placement->second;
        graph.setAttr(op, sim::kPartition, Owner{"compute", "leaf_constants_" + key, "node_" + key});
    }
    setTestComputeOrder(fixture, {
        "leaf_constants_main", "leaf_constants_commit_payload", "leaf_constants_cross_source",
        "leaf_constants_cross_remote", "leaf_constants_writers", "leaf_constants_audit"
    });
    run(fixture.design, "split-compute-nba", fixture.session);
    require(owner(graph, graph.valueDef(a)) == owner(graph, graph.valueDef(direct)) &&
                owner(graph, graph.valueDef(crossConcat)) != owner(graph, sites.at("cross_result")),
            "Constant leaf fixture lost its private or crossing consumer");
    require(owner(graph, graph.valueDef(sinkPayload)).front() == "compute" &&
                owner(graph, graph.valueDef(sinkA)).front() == "compute" &&
                owner(graph, graph.valueDef(sinkB)).front() == "compute",
            "Commit payloads must be produced in Compute");
    const std::string support = anchorSupport + R"CPP(
static unsigned leafConstantExpected(unsigned low,unsigned first,unsigned width,bool inverse=false) {
    constexpr std::array<std::uint64_t,2> words{UINT64_C(0xaaaaaafffffe0000),UINT64_C(0xaaaa)};
    unsigned result=0;
    for(unsigned i=0;i<width;++i) {
        const unsigned bit=first+i;
        const bool value=bit<16 ? (low>>bit)&1 : bool((words[(bit-16)/64]>>((bit-16)%64))&1)^inverse;
        result|=unsigned(value)<<i;
    }
    return result;
}
)CPP";
    const std::string body = R"CPP(
model.configure_waveform(true,"leaf-constants.fst");
GrhSIM_top peer;
for(unsigned epoch=0;epoch<3;++epoch) {
    model.init(); peer.init();
    std::array<bool,96> saved{},peerSaved{};
    const auto exercise=[&](GrhSIM_top& m,unsigned step,std::array<bool,96>& expectedSaved) {
        unsigned low=0; m.leaf_constant_select=step&1;
        m.leaf_constant_clock=0; m.leaf_constant_enable=step%3!=1;
)CPP" + prepare + R"CPP(
        m.eval();
        for(unsigned i=0;i<96;++i) {
            const bool expected=leafConstantExpected(low,i,1);
            assert(m.leaf_constant_bits[i]==expected && m.leaf_constant_live[i]==expected);
            assert(m.leaf_constant_cross[i]==expected && m.leaf_constant_cross_local[i]==expected);
            assert(m.leaf_constant_observed[i]==expected && m.leaf_constant_stored[i]==expected && m.leaf_constant_output[i]==expected);
            assert(bool((m.leaf_constant_packed>>i)&1)==(expected^bool(m.leaf_constant_select)));
        }
        for(unsigned i=0;i<80;++i) {
            assert(bool((m.leaf_constant_output_scalar>>i)&1)==bool(leafConstantExpected(0,i+16,1)));
            const bool expected=bool(leafConstantExpected(0,i+16,1))^(i<16 && bool((low>>i)&1));
            assert(bool((m.leaf_constant_scalar>>i)&1)==expected);
        }
        for(unsigned i=0;i<160;++i)
            assert(m.leaf_constant_duplicate[i]==bool(leafConstantExpected(0,i%80+16,1)));
        std::array<std::uint64_t,64> pressureWords{};
        for(unsigned i=16;i<64;++i) pressureWords[i]=i<32 ? UINT64_MAX : UINT64_C(0xaaaaaaaaaaaaaaaa);
        for(unsigned i=0;i<4112;++i) {
            const bool expected=i<16 ? (low>>i)&1 : (pressureWords[(i-16)/64]>>((i-16)%64))&1;
            assert(m.leaf_constant_pressure[i]==expected);
        }
)CPP" + verify + R"CPP(
        m.eval();
        for(unsigned i=0;i<96;++i) assert(m.leaf_constant_bits[i]==bool(leafConstantExpected(low,i,1)));
        assert(m.leaf_constant_saved==expectedSaved);
        m.leaf_constant_clock=1; m.eval();
        if(m.leaf_constant_enable) for(unsigned i=0;i<96;++i)
            expectedSaved[i]=leafConstantExpected(low,i,1,!m.leaf_constant_select);
        assert(m.leaf_constant_saved==expectedSaved);
        m.eval(); assert(m.leaf_constant_saved==expectedSaved);
    };
    for(unsigned step=0;step<12;++step) { exercise(model,step,saved); exercise(peer,step+19,peerSaved); }
}
)CPP";
    for (const auto budget : {16, 1024}) {
        const auto label = "leaf-constants-b" + std::to_string(budget);
        manualCase(fixture, label, budget, support, body, true,
            {{"execution-counters", "on"}, {"compact-boundaries", "off"}});
        const auto directory = artifact(label) / "model";
        const auto manifest = readFile(directory / "manifest.json");
        const auto elided = manifest.substr(manifest.find("\"elided_operations\""));
        const auto map = readFile(directory / "code-map.json");
        const auto records = mappedRecords(map, "operations");
        for (const auto& [role, op] : sites) {
            const auto name = std::string(graph.getOperation(op).symbolText());
            const bool removed = elided.find("\"" + name + "\"") != std::string::npos;
            const bool expected = role.starts_with("private_") || role.starts_with("sink_private_") ||
                role == "direct_concat" || role == "pressure_concat";
            require(removed == expected, "Constant leaf materialization mismatch: " + role);
            const bool counted = manifest.find("\"operation\":\"" + name + "\"") != std::string::npos;
            require(counted != removed, "Constant leaf changed surviving-operation counter semantics: " + role);
            const auto prefix = "{\"operation_id\":\"o" + std::to_string(op.index) + "\",";
            bool mapped = false;
            for (const auto& record : records) if (record.starts_with(prefix)) {
                mapped = record.find(std::string("\"elided\":") + (removed ? "true" : "false")) != std::string::npos;
                break;
            }
            require(mapped, "Constant leaf lost its operation/source-map record: " + role);
        }
        const auto storedPrefix = "{\"value_id\":\"v" + std::to_string(stored.index) + "\",";
        bool storedBoundary = false;
        for (const auto& record : mappedRecords(map, "values")) if (record.starts_with(storedPrefix))
            storedBoundary = record.find("\"role\":\"primary\"") != std::string::npos;
        require(storedBoundary, "Stored constant fixture lost its ordinary crossing boundary");
        const auto cpp = generatedCpp(directory);
        require(cpp.find("_BitInt(4096)") == std::string::npos && cpp.find("_BitInt(4160)") == std::string::npos,
                "Constant pressure plan retained a runtime wide temporary");
        require(cpp.find("wave_register(\"leaf_constant_observed_value\"") != std::string::npos &&
                    cpp.find("wave_register(\"leaf_constant_observed_concat_value\"") != std::string::npos,
                "Constant leaf plan removed a declared waveform observer");
    }
}

void indexedWakeSites(const std::string& label, const std::vector<std::string>& names) {
    const auto manifest = readFile(artifact(label) / "model/manifest.json");
    const std::regex entries(R"REGEX(\{"operation":"([^"]+)","category":"([^"]+)","function":"[^"]+"\})REGEX");
    std::map<std::string, unsigned> sites; unsigned index = 0;
    for (std::sregex_iterator it(manifest.begin(), manifest.end(), entries), end; it != end; ++it, ++index)
        if ((*it)[2] == "operation") sites.emplace((*it)[1], index);
    std::string declaration = "static const std::array<unsigned," + std::to_string(names.size()) + "> indexedWakeSites{";
    for (const auto& name : names) {
        require(sites.contains(name), "Indexed wake read lost its execution site: " + name);
        declaration += std::to_string(sites.at(name)) + ',';
    }
    declaration += "};\n";
    const auto path = artifact(label) / "driver.cpp";
    auto driver = readFile(path); driver.insert(driver.find("static std::vector<unsigned long long> indexedWakeCounts"), declaration);
    std::ofstream(path) << driver;
}

const std::string indexedWakeSupport = R"CPP(
#include <cassert>
#include <vector>
static std::vector<unsigned long long> indexedWakeCounts(GrhSIM_top& model) {
    auto* stream = std::fopen("indexed-wake-counts.tsv", "w+");
    assert(stream); model.dump_execution_counts(stream); std::rewind(stream);
    char line[256]; assert(std::fgets(line,sizeof(line),stream) && std::fgets(line,sizeof(line),stream));
    std::vector<unsigned long long> counts;
    while (std::fgets(line,sizeof(line),stream)) {
        unsigned site; unsigned long long count;
        if (std::sscanf(line,"%u\t%llu",&site,&count)!=2) break;
        assert(site==counts.size()); counts.push_back(count);
    }
    std::fclose(stream); std::vector<unsigned long long> result;
    for (const auto site : indexedWakeSites) result.push_back(counts.at(site));
    return result;
}
)CPP";

void testIndexedMemoryWake() {
    namespace grh = wolvrix::lib::dialect::grh::op;
    Fixture fixture; auto& graph = fixture.graph;
    const auto clock = fixture.input("iw_clock"), sampleClock=fixture.input("iw_sample_clock");
    const auto sampleEnable=fixture.input("iw_sample_enable");
    const auto enable = fixture.input("iw_enable"), middle = fixture.input("iw_middle"), last = fixture.input("iw_last");
    const auto wholeEnable = fixture.input("iw_whole"), rowEnable = fixture.input("iw_row_write");
    const auto fixedEnable = fixture.input("iw_fixed_write"), fixedRowEnable = fixture.input("iw_fixed_row_write");
    const auto writeRow = fixture.input("iw_write_row", 4), writeCol = fixture.input("iw_write_col", 4);
    const auto data = fixture.input("iw_data", 8), middleData = fixture.input("iw_middle_data", 8);
    const auto lastData = fixture.input("iw_last_data", 8), mask = fixture.input("iw_mask", 8);
    const auto aRow = fixture.input("iw_a_row", 128), aCol = fixture.input("iw_a_col", 4);
    const auto bRow = fixture.input("iw_b_row", 8), bCol = fixture.input("iw_b_col", 4);
    auto signedIndex = Fixture::type(8); signedIndex.isSigned = true; graph.setValueLogicalType(bRow, signedIndex);
    const auto readRow = fixture.input("iw_read_row", 4), extra = fixture.input("iw_extra", 8);
    const auto shapedInput = [&](const std::string& name, int width, std::vector<int64_t> shape) {
        const auto value = graph.createValue(graph.internSymbol(name), Fixture::type(width, std::move(shape)));
        graph.bindInputPort(name, value); return value;
    };
    const auto wholeData = shapedInput("iw_whole_data", 768, {8,12}), rowData = shapedInput("iw_row_data", 96, {12});
    const auto memory = fixture.state("indexed_memory", 768, {8,12});
    const auto tag = [&](::wolvrix::lib::core::ValueId value, const std::string& name) {
        graph.setOpSymbol(graph.valueDef(value), graph.internSymbol(name)); return value;
    };
    const auto a = tag(fixture.read(memory, {aRow, aCol}), "indexed_wake_read_a");
    const auto b = tag(fixture.read(memory, {bRow, bCol}), "indexed_wake_read_b");
    const auto row = tag(fixture.read(memory, {readRow}), "indexed_wake_read_row");
    const auto one = fixture.constant(4, "1"), two = fixture.constant(4, "2");
    const auto three = fixture.constant(4, "3"), six = fixture.constant(4, "6");
    const auto fixedLeaf = tag(fixture.read(memory, {one, one}), "indexed_wake_fixed_leaf");
    const auto fixedRow = tag(fixture.read(memory, {two}), "indexed_wake_fixed_row");
    const auto rowWithDynamicColumn = tag(fixture.read(memory, {two, bCol}), "indexed_wake_dynamic_column");
    const auto fixedColumn = tag(fixture.read(memory, {bRow, three}), "indexed_wake_fixed_column");
    const auto otherColumn = tag(fixture.read(memory, {bRow, one}), "indexed_wake_other_column");
    const auto sharedFirst = tag(fixture.read(memory, {three, six}), "indexed_wake_shared_first");
    const auto sharedSecond = tag(fixture.read(memory, {six, three}), "indexed_wake_shared_second");
    const auto all = tag(fixture.read(memory), "indexed_wake_all");
    const auto extraResult = tag(fixture.compute(::wolvrix::lib::dialect::grh::op::bitNot,
        Fixture::type(8), {extra}), "indexed_wake_extra_fanout");
    const auto unrelated = fixture.state("indexed_wake_unrelated", 8);
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, unrelated, {sampleEnable, extraResult, sampleClock});
    graph.bindOutputPort("iw_a", a);
    graph.bindOutputPort("iw_b", b); graph.bindOutputPort("iw_row", row);
    graph.bindOutputPort("iw_fixed_leaf", fixedLeaf); graph.bindOutputPort("iw_fixed_row", fixedRow);
    graph.bindOutputPort("iw_dynamic_column", rowWithDynamicColumn);
    graph.bindOutputPort("iw_fixed_column", fixedColumn); graph.bindOutputPort("iw_other_column", otherColumn);
    graph.bindOutputPort("iw_shared_first", sharedFirst); graph.bindOutputPort("iw_shared_second", sharedSecond);
    graph.bindOutputPort("iw_all", all);
    for (const auto& [name,value] : std::vector<std::pair<std::string,::wolvrix::lib::core::ValueId>>{{"a",a},{"b",b},{"row",row}}) {
        const auto type=graph.valueLogicalType(value);
        const auto first=fixture.state("indexed_capture_"+name+"_a",type.width,type.shape);
        const auto second=fixture.state("indexed_capture_"+name+"_b",type.width,type.shape);
        fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort,first,{sampleEnable,value,clock});
        fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort,second,{sampleEnable,value,sampleClock});
    }
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort, memory, {enable, writeRow, writeCol, data, mask, clock});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWriteArrayPort, memory, {middle, writeRow, writeCol, middleData, clock});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort, memory, {last, writeRow, writeCol, lastData, mask, clock});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWriteArrayPort, memory, {rowEnable, writeRow, rowData, clock});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, memory, {wholeEnable, wholeData, clock});
    fixture.write(grh::registerWriteArrayMaskPort, memory, {fixedEnable, six, three, data, mask, clock});
    fixture.write(grh::registerWriteArrayPort, memory, {fixedRowEnable, two, rowData, clock});

    const auto captured = fixture.state("indexed_wake_captured", 8);
    fixture.write(grh::registerWritePort, captured, {sampleEnable, sharedSecond, clock});
    graph.bindOutputPort("iw_captured", fixture.read(captured));
    for (const auto value : {fixedLeaf, fixedRow, rowWithDynamicColumn, fixedColumn, otherColumn, sharedFirst, sharedSecond, all}) {
        // Keep a Compute copy of each read alongside the independent Output copy.
        const auto type = graph.valueLogicalType(value);
        const auto name = std::string(graph.getOperation(graph.valueDef(value)).symbolText());
        const auto sink = fixture.state(name + "_sink", type.width, type.shape);
        fixture.write(grh::registerWritePort, sink, {sampleEnable, value, sampleClock});
    }
    run(fixture.design, "grh-to-grhsim", fixture.session);
    run(fixture.design, "split-event-output", fixture.session);
    run(fixture.design, "activity-partition", fixture.session, {"-max-supernode-nodes=1"});
    // Each reader has its own owner except for the two reads that exercise
    // unioning the addresses of a single SuperNode.
    std::vector<std::string> order{"iw_constants"};
    std::set<std::string> writerOwners;
    for (const auto op : graph.operations()) {
        const auto path = owner(graph, op);
        if (path.size() != 3 || path.front() != "compute") continue;
        const auto kind = graph.opKind(op);
        if (wolvrix::lib::dialect::grhsim::isWriter(kind)) {
            writerOwners.insert(path[1]);
            continue;
        }
        const bool constant = kind == grh::constant;
        const auto shared = op == graph.valueDef(sharedFirst) || op == graph.valueDef(sharedSecond);
        const auto name = constant ? std::string("iw_constants") :
            shared ? std::string("iw_shared") : "iw_operation_" + std::to_string(op.index);
        graph.setAttr(op, sim::kPartition, Owner{"compute", name, path[2]});
        if (!constant && std::ranges::find(order, name) == order.end()) order.push_back(name);
    }
    const auto oldOrder = std::get<std::vector<std::string>>(graph.metadata(sim::kComputePartitionOrder).value());
    for (const auto& name : oldOrder) if (writerOwners.contains(name)) order.push_back(name);
    setTestComputeOrder(fixture, std::move(order));
    run(fixture.design, "split-compute-nba", fixture.session);
    std::set<Owner> readers;
    for (const auto value : {a,b,row}) {
        const auto path = owner(graph, graph.valueDef(value));
        require(path.size() == 3 && path.front() == "compute",
                "Indexed wake fixture read is not executable in Compute");
        readers.insert({path[0], path[1]});
    }
    require(readers.size()==3, "Indexed wake fixture merged independent read owners");
    const auto extraOwner = owner(graph, graph.valueDef(extraResult));
    require(extraOwner.size() == 3 && extraOwner.front() == "compute" &&
                !readers.contains({extraOwner[0], extraOwner[1]}),
            "Unrelated input operation shares an array reader owner");
    const std::string body = R"CPP(
for (unsigned epoch=0; epoch<3; ++epoch) {
    model.init(); std::array<unsigned,96> expected{};
    unsigned captured = 0;
    model.iw_clock=0; model.iw_sample_clock=0; model.iw_sample_enable=0;
    model.iw_a_row=1; model.iw_a_col=1; model.iw_b_row=2; model.iw_b_col=2;
    model.iw_read_row=5; model.iw_extra=0; model.iw_enable=0; model.iw_middle=0; model.iw_last=0;
    model.iw_whole=0; model.iw_row_write=0; model.iw_fixed_write=0; model.iw_fixed_row_write=0;
    for (unsigned i=0;i<96;++i) model.iw_whole_data[i/12][i%12]=i+17;
    for (unsigned i=0;i<12;++i) model.iw_row_data[i]=i+71;
    const auto check = [&] {
        const bool av=model.iw_a_row<8 && model.iw_a_col<12;
        const auto br=static_cast<unsigned>(static_cast<std::uint8_t>(model.iw_b_row));
        assert(model.iw_a==(av?expected[static_cast<unsigned>(model.iw_a_row)*12+model.iw_a_col]:0));
        assert(model.iw_b==(br<8 && model.iw_b_col<12?expected[br*12+model.iw_b_col]:0));
        for(unsigned i=0;i<12;++i) assert(model.iw_row[i]==(model.iw_read_row<8?expected[model.iw_read_row*12+i]:0));
        assert(model.iw_fixed_leaf == expected[13]);
        assert(model.iw_dynamic_column == (model.iw_b_col < 12 ? expected[24+model.iw_b_col] : 0));
        assert(model.iw_fixed_column == (br < 8 ? expected[br*12+3] : 0));
        assert(model.iw_other_column == (br < 8 ? expected[br*12+1] : 0));
        assert(model.iw_shared_first == expected[42] && model.iw_shared_second == expected[75]);
        assert(model.iw_captured == captured);
        for (unsigned i=0; i<12; ++i) assert(model.iw_fixed_row[i] == expected[24+i]);
        for (unsigned i=0; i<96; ++i) assert(model.iw_all[i/12][i%12] == expected[i]);
    };
    model.eval(); check();
    const auto pulse = [&](unsigned r,unsigned c,unsigned value,unsigned bits,unsigned flags) {
        model.iw_clock=0; model.iw_write_row=r; model.iw_write_col=c; model.iw_data=value; model.iw_mask=bits;
        model.iw_enable=flags&1; model.iw_middle=(flags>>1)&1; model.iw_last=(flags>>2)&1;
        model.iw_row_write=(flags>>3)&1; model.iw_whole=(flags>>4)&1;
        model.iw_middle_data=value^0xff; model.iw_last_data=value; model.eval(); check();
        const auto before=indexedWakeCounts(model);
        const bool wrote=((flags&7) && r<8 && c<12) || ((flags&8) && r<8) || (flags&16);
        if(r<8 && c<12) {
            const unsigned i=r*12+c;
            if(flags&1) expected[i]=(expected[i]&(~bits&255))|(value&bits);
            if(flags&2) expected[i]=value^0xff;
            if(flags&4) expected[i]=(expected[i]&(~bits&255))|(value&bits);
        }
        if((flags&8) && r<8) for(unsigned i=0;i<12;++i) expected[r*12+i]=i+71;
        if(flags&16) for(unsigned i=0;i<96;++i) expected[i]=i+17;
        model.iw_clock=1; model.eval(); check(); const auto after=indexedWakeCounts(model);
        // Dynamic writes keep the conservative broadcast. Whole writes also
        // overlap every possible reader.
        for (unsigned i=0; i<after.size(); ++i)
            assert(after[i]-before[i] == unsigned(wrote && i!=3));
        const auto settled=after; model.eval(); assert(indexedWakeCounts(model)==settled); check();
    };
    pulse(6,3,19,255,1); // The dynamic element and row readers use unrelated addresses.
    pulse(1,1,0,255,1); pulse(1,1,9,0,1); // Same value and zero mask still touch.
    pulse(1,1,7,255,1); pulse(1,1,7,255,7); // A/B/A cancellation.
    pulse(2,2,9,255,1); pulse(5,2,13,255,1);
    pulse(5,3,21,255,1); pulse(5,4,22,255,1); // Partial row crosses leaf 63/64.
    pulse(15,1,99,255,1); pulse(1,15,99,255,1);
    pulse(5,0,0,255,8); pulse(0,0,0,255,16); // Partial-row and whole writes.
    model.iw_clock=0; model.iw_a_row=(static_cast<unsigned _BitInt(128)>(1)<<80)|1;
    model.iw_b_row=-1; model.iw_read_row=8; model.eval(); check();
    pulse(1,1,201,255,1); // Invalid readers still execute after a valid write.
    model.iw_clock=0; model.iw_a_row=1; model.iw_b_row=2; model.iw_read_row=5; model.eval(); check();
    pulse(1,1,202,255,1); pulse(5,3,91,255,1);
    const auto before=indexedWakeCounts(model); model.iw_extra=33; model.eval(); check();
    const auto after=indexedWakeCounts(model);
    for (unsigned i=0; i<after.size(); ++i) if (i!=3) assert(after[i]==before[i]);
    assert(after[3]>before[3]); // Independent input fanout must remain active.

    const auto fixedPulse = [&](bool writeRow, unsigned value, unsigned bits) {
        model.iw_clock=0; model.iw_enable=0; model.iw_middle=0; model.iw_last=0;
        model.iw_whole=0; model.iw_row_write=0;
        model.iw_fixed_write=!writeRow; model.iw_fixed_row_write=writeRow;
        model.iw_sample_enable=1; model.iw_data=value; model.iw_mask=bits;
        model.eval(); check();
        const auto before=indexedWakeCounts(model);
        const auto rounds=model.perf_counters().totalRoundCount;
        captured=expected[75];
        if (writeRow) {
            for (unsigned i=0; i<12; ++i) expected[24+i]=i+71;
        } else {
            expected[75]=(expected[75]&(~bits&255))|(value&bits);
        }
        model.iw_clock=1; model.eval(); check();
        const auto after=indexedWakeCounts(model);
        assert(model.perf_counters().totalRoundCount-rounds==2);
        // Each valid array write wakes all its state readers for one round.
        for (unsigned i=0; i<after.size(); ++i) {
            const unsigned wake = i != 3;
            if (after[i]-before[i]!=wake)
                std::fprintf(stderr, "Indexed wake site %u executed %llu times; expected %u\n", i, after[i]-before[i], wake);
            assert(after[i]-before[i]==wake);
        }
        model.eval(); assert(indexedWakeCounts(model)==after); check();
    };
    fixedPulse(false, 203, 255);
    fixedPulse(true, 0, 255);
    fixedPulse(false, 17, 0); // Overlap still wakes readers for a zero mask.
    const auto beforeAddressChange=indexedWakeCounts(model);
    model.iw_clock=0; model.iw_b_row=6; model.eval(); check();
    const auto afterAddressChange=indexedWakeCounts(model);
    for (unsigned i=0; i<afterAddressChange.size(); ++i)
        assert(afterAddressChange[i]-beforeAddressChange[i]==unsigned(i==1 || i==6 || i==7));
    assert(model.iw_fixed_column==expected[75]);
}
)CPP";
    for (const auto budget : {16u, 1024u}) {
        const auto label = "indexed-wake-b" + std::to_string(budget);
        manualCase(fixture, label, budget, indexedWakeSupport, body, false, {{"execution-counters", "on"}});
        const auto header = readFile(artifact(label) / "model/grhsim_top.hpp");
        for (const auto removed : {"largeBeforeStore", "memoryReadIndexStore", "memoryTouchedStore", "memory_read_touched", "memory_touch_range"})
            require(header.find(removed) == std::string::npos, "Array reader activation retained obsolete bookkeeping");
        indexedWakeSites(label, {
            "indexed_wake_read_a", "indexed_wake_read_b", "indexed_wake_read_row", "indexed_wake_extra_fanout",
            "indexed_wake_fixed_leaf", "indexed_wake_fixed_row", "indexed_wake_fixed_column", "indexed_wake_other_column",
            "indexed_wake_shared_first", "indexed_wake_shared_second", "indexed_wake_all", "indexed_wake_dynamic_column"});
    }
}

void testPrivateMuxRegions() {
    namespace grh = wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto clock = fixture.input("clock"), select = fixture.input("select");
    const auto a = fixture.input("a", 8), b = fixture.input("b", 8);
    const auto one = fixture.constant(1, "1");
    const auto shared = fixture.compute(grh::bitXor, Fixture::type(8), {a, b});
    const auto yes0 = fixture.compute(grh::add, Fixture::type(8), {shared, a});
    const auto yes1 = fixture.compute(grh::bitNot, Fixture::type(8), {yes0});
    const auto no0 = fixture.compute(grh::sub, Fixture::type(8), {b, a});
    const auto no1 = fixture.compute(grh::bitOr, Fixture::type(8), {no0, b});
    const auto result = fixture.compute(grh::mux, Fixture::type(8), {select, yes1, no1});
    const auto selected = fixture.state("selected", 8), preserved = fixture.state("preserved", 8);
    fixture.write(grh::registerWritePort, selected, {one, result, clock});
    fixture.write(grh::registerWritePort, preserved, {one, shared, clock});
    const auto selectedRead = fixture.read(selected);
    graph.bindOutputPort("selected_out", selectedRead);
    graph.bindOutputPort("preserved_out", fixture.read(preserved));
    run(fixture.design, "grh-to-grhsim", fixture.session);
    fixture.split();
    run(fixture.design, "activity-partition", fixture.session);
    for (const auto op : graph.operations()) if (owner(graph, op).size() == 3 && owner(graph, op)[0] == "compute")
        graph.setAttr(op, sim::kPartition, Owner{"compute", "private_mux", "cone"});
    setTestComputeOrder(fixture, {"private_mux"});
    run(fixture.design, "split-compute-nba", fixture.session);
    const std::string body = R"CPP(
model.init();
for (unsigned step = 0; step < 32; ++step) {
    model.select = step % 3 == 0;
    model.a = step * 17; model.b = step * 31;
    model.clock = false; model.eval(); model.clock = true; model.eval();
    const unsigned shared = model.a ^ model.b;
    const auto yes = static_cast<std::uint8_t>(~(shared + model.a));
    const auto no = static_cast<std::uint8_t>((model.b - model.a) | model.b);
    assert(model.selected_out == (model.select ? yes : no));
    assert(model.preserved_out == shared);
}
)CPP";
    for (const auto budget : {16, 1024}) {
        const auto label = "private-mux-regions-b" + std::to_string(budget);
        manualCase(fixture, label, budget, "", body, false, {{"private-mux-threshold", "2"}});
        const auto model = artifact(label) / "model";
        const auto stats = readFile(model / "private-mux-stats.json");
        require(stats.find("\"guarded_operations\": 4") != std::string::npos &&
                    generatedCpp(model).find("} else {") != std::string::npos,
                "Private mux region captured the wrong cone or did not emit a conditional");
        const auto codeMap = readFile(model / "code-map.json");
        const auto recordFor = [&](::wolvrix::lib::core::ValueId value) {
            const auto prefix = "{\"value_id\":\"v" + std::to_string(value.index) + "\",";
            for (const auto& record : mappedRecords(codeMap, "values"))
                if (record.starts_with(prefix)) return record;
            throw std::runtime_error("No code map record for compact boundary fixture value");
        };
        require(recordFor(selectedRead).find("\"storage\":[]") != std::string::npos,
                "Output-only scalar read retained a Compute boundary");
        require(recordFor(one).find("\"storage\":[]") != std::string::npos,
                "A constant retained a dynamic boundary field");
    }
    manualCase(fixture, "private-mux-regions-off", 1024, "", body, false, {{"private-mux-regions", "off"}});
    require(readFile(artifact("private-mux-regions-off") / "model/private-mux-stats.json")
                .find("\"nonempty_regions\": 0") != std::string::npos,
            "Private mux region switch did not retain eager emission");
    graph.setAttr(graph.valueDef(result), "firrtl.when", true);
    run(fixture.design, "split-compute-nba", fixture.session);
    for (const auto threshold : {0, 1}) {
        const auto bound = std::to_string(threshold);
        const auto label = "private-when-threshold-" + bound;
        manualCase(fixture, label, 1024, "", body, false, {{"private-mux-threshold", bound}});
        const auto stats = readFile(artifact(label) / "model/private-mux-stats.json");
        require(stats.find("\"nonempty_regions\": " + std::to_string(1 - threshold)) != std::string::npos,
                "FIRRTL when threshold must count muxes sharing the condition");
    }
}


void testNestedPrivateMuxRegions() {
    namespace grh = wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto clock = fixture.input("clock"), outer = fixture.input("outer");
    const auto inner = fixture.input("inner");
    const auto a = fixture.input("a", 8), b = fixture.input("b", 8);
    const auto one = fixture.constant(1, "1");
    const auto shared = fixture.compute(grh::mux, Fixture::type(8), {inner, a, b});
    const auto yes = fixture.compute(grh::add, Fixture::type(8), {shared, a});
    const auto no = fixture.compute(grh::sub, Fixture::type(8), {shared, b});
    const auto privateSelect = fixture.compute(grh::mux, Fixture::type(8), {inner, yes, no});
    const auto invert = fixture.compute(grh::bitNot, Fixture::type(8), {privateSelect});
    const auto leafSelect = fixture.compute(grh::mux, Fixture::type(8), {inner, b, a});
    const auto result = fixture.compute(grh::mux, Fixture::type(8), {outer, invert, leafSelect});
    const auto selected = fixture.state("selected", 8), preserved = fixture.state("preserved", 8);
    fixture.write(grh::registerWritePort, selected, {one, result, clock});
    fixture.write(grh::registerWritePort, preserved, {one, shared, clock});
    graph.bindOutputPort("selected_out", fixture.read(selected));
    graph.bindOutputPort("preserved_out", fixture.read(preserved));
    run(fixture.design, "grh-to-grhsim", fixture.session);
    fixture.split();
    run(fixture.design, "activity-partition", fixture.session);
    for (const auto op : graph.operations()) {
        const auto regionOwner = owner(graph, op);
        if (regionOwner.size() == 3 && regionOwner[0] == "compute") {
            graph.setAttr(op, sim::kPartition, Owner{"compute", "nested_private_mux", "cone"});
        }
    }
    setTestComputeOrder(fixture, {"nested_private_mux"});
    run(fixture.design, "split-compute-nba", fixture.session);

    const std::string body = R"CPP(
model.init();
for (unsigned step = 0; step < 32; ++step) {
    model.outer = step & 1;
    model.inner = step & 2;
    model.a = step * 17 + 11;
    model.b = step * 31 + 7;
    const auto before = batchCounts(model);
    model.clock = false; model.eval(); model.clock = true; model.eval();
    const auto after = batchCounts(model);
    const unsigned shared = model.inner ? model.a : model.b;
    const unsigned arm = model.inner ? shared + model.a : shared - model.b;
    const unsigned leaf = model.inner ? model.b : model.a;
    const auto expected = static_cast<std::uint8_t>(model.outer ? ~arm : leaf);
    assert(model.selected_out == expected);
    assert(model.preserved_out == shared);
    assert(after[0] > before[0]);
    assert(after[1] - before[1] == (model.outer ? after[0] - before[0] : 0));
    assert(after[2] - before[2] == (model.outer ? 0 : after[0] - before[0]));
    assert(after[3] - before[3] == (model.outer && model.inner ? after[0] - before[0] : 0));
}
)CPP";
    for (const auto budget : {16, 1024}) {
        const auto label = "nested-private-mux-regions-b" + std::to_string(budget);
        manualCase(fixture, label, budget, batchActivityCounterSupport(4), body, false,
            {{"execution-counters", "on"}, {"nested-private-mux-regions", "on"}, {"private-mux-threshold", "1"}});
        bindBatchActivityCounters(label, graph,
            {{graph.valueDef(shared), "operation"}, {graph.valueDef(privateSelect), "operation"},
             {graph.valueDef(leafSelect), "operation"}, {graph.valueDef(yes), "operation"}});
        const auto model = artifact(label) / "model";
        require(readFile(model / "private-mux-stats.json").find("\"guarded_operations\": 5") != std::string::npos,
                "Nested mux region captured the wrong cone");
    }
}

void testNumericSelects() {
    Fixture fixture; auto& graph = fixture.graph;
    const auto choose0 = fixture.input("select_c0"), choose1 = fixture.input("select_c1"), choose2 = fixture.input("select_c2");
    const auto input = [&](const std::string& name, const ::wolvrix::lib::core::LogicalType& type) {
        const auto value = graph.createValue(graph.internSymbol(name), type);
        graph.bindInputPort(name, value); return value;
    };
    struct SelectCase {
        unsigned width; bool sign; std::string name;
        ::wolvrix::lib::core::LogicalType type;
        std::array<::wolvrix::lib::core::ValueId,4> data;
        ::wolvrix::lib::core::ValueId mux{}, priority{};
    };
    std::vector<SelectCase> cases;
    std::string prepare, verify;
    for (const unsigned width : {1u,3u,7u,8u,16u,31u,32u,63u,64u,65u,128u}) {
        for (const bool sign : {false,true}) {
            if (width > 64 && sign) continue;
            auto type = Fixture::type(width); type.isSigned = sign;
            SelectCase item{width,sign,(sign ? "s" : "u") + std::to_string(width),type,{}};
            for (unsigned arm=0; arm<4; ++arm) {
                const auto name = "select_" + item.name + "_" + std::to_string(arm);
                item.data[arm] = input(name,type);
                const auto port = "model." + name;
                prepare += port + "=static_cast<decltype(" + port + ")>(patterns[(pattern+" +
                    std::to_string(arm) + ")%patterns.size()]);\n";
            }
            item.mux = fixture.compute(::wolvrix::lib::dialect::grh::op::mux,type,{choose0,item.data[0],item.data[1]});
            graph.bindOutputPort("select_mux_" + item.name,item.mux);
            const auto source = "model.select_" + item.name + "_";
            const auto normalized = [&](unsigned arm) {
                return "selectBits(SelectWide(" + source + std::to_string(arm) + ")," +
                    std::to_string(width) + ",false," + std::to_string(width) + ")";
            };
            const auto expected = "selectExpected_" + item.name;
            verify += "const auto " + expected + "=model.select_c0 ? " + normalized(0) + " : " + normalized(1) + ";\n";
            verify += "assert(selectBits(SelectWide(model.select_mux_" + item.name + ")," + std::to_string(width) +
                ",false," + std::to_string(width) + ")==" + expected + ");\n";
            if (width <= 64)
                verify += "assert(selectBits(SelectWide(model.select_priority_" + item.name + ")," + std::to_string(width) +
                    ",false," + std::to_string(width) + ")== (model.select_c0 ? " + normalized(0) +
                    " : model.select_c1 ? " + normalized(1) + " : model.select_c2 ? " + normalized(2) + " : " + normalized(3) + "));\n";
            cases.push_back(std::move(item));
        }
    }
    // Extend from the semantic sign bit, then truncate to the result width.
    auto signed7 = Fixture::type(7); signed7.isSigned = true;
    const auto narrow = input("select_signed7",signed7), wide = fixture.input("select_unsigned64",64);
    prepare += "model.select_signed7=static_cast<std::int8_t>(patterns[pattern]); model.select_unsigned64=static_cast<std::uint64_t>(patterns[(pattern+1)%patterns.size()]);\n";
    for (const unsigned width : {3u,16u,32u,64u}) {
        auto type = Fixture::type(width); type.isSigned = width != 3;
        const auto result = fixture.compute(::wolvrix::lib::dialect::grh::op::mux,type,{choose0,narrow,wide});
        const auto name = "select_convert_" + std::to_string(width);
        graph.bindOutputPort(name,result);
        verify += "assert(selectBits(SelectWide(model." + name + ")," + std::to_string(width) + ",false," +
            std::to_string(width) + ")== (model.select_c0 ? selectBits(SelectWide(model.select_signed7),7,true," +
            std::to_string(width) + ") : selectBits(SelectWide(model.select_unsigned64),64,false," + std::to_string(width) + ")));\n";
    }
    const ::wolvrix::lib::core::LogicalType realType{::wolvrix::lib::core::ValueType::Real,64,false,::wolvrix::lib::core::LogicDomain::TwoState,{}};
    const ::wolvrix::lib::core::LogicalType stringType{::wolvrix::lib::core::ValueType::String,0,false,::wolvrix::lib::core::LogicDomain::TwoState,{}};
    const auto realA = input("select_real_a",realType), realB = input("select_real_b",realType);
    const auto textA = input("select_text_a",stringType), textB = input("select_text_b",stringType);
    graph.bindOutputPort("select_real",fixture.compute(::wolvrix::lib::dialect::grh::op::mux,realType,{choose0,realA,realB}));
    graph.bindOutputPort("select_text",fixture.compute(::wolvrix::lib::dialect::grh::op::mux,stringType,{choose0,textA,textB}));
    const auto shapedType = Fixture::type(24,{3});
    const auto shapedA = input("select_shape_a",shapedType), shapedB = input("select_shape_b",shapedType);
    graph.bindOutputPort("select_shape",fixture.compute(::wolvrix::lib::dialect::grh::op::mux,shapedType,{choose0,shapedA,shapedB}));

    const auto clock = fixture.input("select_clock"), enableA = fixture.input("select_enable_a"), enableB = fixture.input("select_enable_b");
    const auto guardA = fixture.input("select_guard_a",16), guardB = fixture.input("select_guard_b",16);
    const auto shared = fixture.compute(::wolvrix::lib::dialect::grh::op::add,Fixture::type(16),{guardA,guardB});
    const auto flipped = fixture.compute(::wolvrix::lib::dialect::grh::op::bitXor,Fixture::type(16),{shared,fixture.constant(16,"16'ha55a")});
    const std::array<::wolvrix::lib::core::ValueId,3> payloads{
        fixture.compute(::wolvrix::lib::dialect::grh::op::mux,Fixture::type(16),{choose0,shared,guardB}),
        fixture.compute(::wolvrix::lib::dialect::grh::op::mux,Fixture::type(16),{choose1,guardA,shared}),
        fixture.compute(::wolvrix::lib::dialect::grh::op::mux,Fixture::type(16),{choose2,flipped,guardA})
    };
    for (unsigned i=0; i<3; ++i) {
        const auto state = fixture.state("select_saved_" + std::to_string(i),16);
        fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort,state,{i == 1 ? enableB : enableA,payloads[i],clock});
        graph.bindOutputPort("select_saved_" + std::to_string(i),fixture.read(state));
    }

    // Express first-match selection as a chain of ordinary GRH muxes.
    run(fixture.design,"grh-to-grhsim",fixture.session);
    const std::array conditions{choose0, choose1, choose2};
    for (auto& item : cases) {
        if (item.width > 64) continue;
        item.priority = item.data.back();
        for (std::size_t arm = conditions.size(); arm-- > 0;)
            item.priority = fixture.compute(::wolvrix::lib::dialect::grh::op::mux, item.type,
                {conditions[arm], item.data[arm], item.priority});
        graph.bindOutputPort("select_priority_" + item.name,item.priority);
    }
    fixture.split();
    partitionEvent(fixture);
    require(sim::requireNbaSchedule(&fixture.session, graph).blocks.empty(),
            "Independent numeric select writers must stay in Compute");
    for (const auto payload : payloads)
        require(owner(graph, graph.valueDef(payload)).front() == "compute",
                "Numeric select payload must be available before Commit");
    for (const auto& item : cases)
        require(graph.opKind(graph.valueDef(item.mux)) == ::wolvrix::lib::dialect::grh::op::mux &&
                    (item.width > 64 || graph.opKind(graph.valueDef(item.priority)) == ::wolvrix::lib::dialect::grh::op::mux),
                "Numeric select fixture lost a requested selection operation");

    const std::string support = R"CPP(
#include <bit>
using SelectWide = unsigned _BitInt(128);
static SelectWide selectBits(SelectWide value,unsigned sourceWidth,bool sign,unsigned resultWidth) {
    const SelectWide sourceMask=sourceWidth == 128 ? ~SelectWide(0) : (SelectWide(1)<<sourceWidth)-1;
    value &= sourceMask;
    if (sign && sourceWidth<resultWidth && ((value>>(sourceWidth-1))&1)) value |= ~sourceMask;
    return resultWidth == 128 ? value : value&((SelectWide(1)<<resultWidth)-1);
}
)CPP";
    const std::string body = R"CPP(
const std::array<SelectWide,8> patterns{
    0,~SelectWide(0),1,SelectWide(1)<<63,SelectWide(1)<<64,SelectWide(1)<<127,
    (SelectWide(UINT64_C(0xaaaaaaaaaaaaaaaa))<<64)|UINT64_C(0x5555555555555555),
    (SelectWide(UINT64_C(0xfedcba9876543210))<<64)|UINT64_C(0x0123456789abcdef)
};
for (unsigned epoch=0; epoch<2; ++epoch) {
    model.init(); std::array<unsigned,3> saved{};
    for (unsigned selectors=0; selectors<8; ++selectors) for (unsigned pattern=0; pattern<patterns.size(); ++pattern) {
        model.select_clock=false;
        model.select_c0=selectors&1; model.select_c1=selectors&2; model.select_c2=selectors&4;
        model.select_enable_a=(selectors+pattern+epoch)&1;
        model.select_enable_b=(selectors+pattern+epoch)&2;
        model.select_guard_a=static_cast<std::uint16_t>(patterns[pattern]);
        model.select_guard_b=static_cast<std::uint16_t>(patterns[(pattern+3)%patterns.size()]);
        model.select_real_a=std::bit_cast<double>(pattern&1 ? UINT64_C(0x8000000000000000) : UINT64_C(0x7ff8000000001234));
        model.select_real_b=std::bit_cast<double>(pattern&1 ? UINT64_C(0x7ff0000000000000) : UINT64_C(0x4004000000000000));
        model.select_text_a=std::string(160,'A')+std::to_string(pattern);
        model.select_text_b=std::string("B\0tail",6)+std::to_string(epoch);
        for(unsigned i=0;i<3;++i) { model.select_shape_a[i]=pattern*17+i; model.select_shape_b[i]=selectors*29+i; }
)CPP" + prepare + R"CPP(
        model.eval();
)CPP" + verify + R"CPP(
        assert(std::bit_cast<std::uint64_t>(model.select_real)==std::bit_cast<std::uint64_t>(model.select_c0 ? model.select_real_a : model.select_real_b));
        assert(model.select_text==(model.select_c0 ? model.select_text_a : model.select_text_b));
        assert(model.select_shape==(model.select_c0 ? model.select_shape_a : model.select_shape_b));
        assert(model.select_saved_0==saved[0] && model.select_saved_1==saved[1] && model.select_saved_2==saved[2]);
        const unsigned sum=(unsigned(model.select_guard_a)+model.select_guard_b)&65535;
        if(model.select_enable_a) { saved[0]=model.select_c0 ? sum : model.select_guard_b; saved[2]=model.select_c2 ? (sum^0xa55a) : model.select_guard_a; }
        if(model.select_enable_b) saved[1]=model.select_c1 ? model.select_guard_a : sum;
        model.select_clock=true; model.eval();
        assert(model.select_saved_0==saved[0] && model.select_saved_1==saved[1] && model.select_saved_2==saved[2]);
        model.eval();
        assert(model.select_saved_0==saved[0] && model.select_saved_1==saved[1] && model.select_saved_2==saved[2]);
    }
}
)CPP";
    for (const auto budget : {16,1024})
        manualCase(fixture,"numeric-selects-b" + std::to_string(budget),budget,support,body,false);
}

void testRedundantMaskElision() {
    namespace grh = wolvrix::lib::dialect::grh::op;
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto a = fixture.input("mask_a", 7);
    const auto b = fixture.input("mask_b", 8);
    const auto wide = fixture.input("mask_wide", 65);
    const auto word = fixture.input("mask_word", 64);
    const auto amount = fixture.input("mask_amount", 8);
    auto signedType = Fixture::type(8);
    signedType.isSigned = true;
    const auto signedByte = graph.createValue(graph.internSymbol("mask_signed"), signedType);
    graph.bindInputPort("mask_signed", signedByte);
    const auto result = [&](const char* name, auto kind, unsigned width,
                            std::initializer_list<wolvrix::lib::core::ValueId> args) {
        const auto value = fixture.compute(kind, Fixture::type(width), args);
        graph.bindOutputPort(name, value);
        return value;
    };
    result("mask_mixed", grh::bitOr, 8, {a, b});
    result("mask_extension", grh::bitXor, 9, {signedByte, a});
    result("mask_word_result", grh::bitOr, 64, {word, a});
    const auto comparison = result("mask_cmp", grh::lt, 1, {a, b});
    result("mask_select", grh::mux, 65, {comparison, wide, word});
    result("mask_shift", grh::lShr, 65, {wide, amount});
    const auto joined = result("mask_concat", grh::concat, 72, {wide, a});
    const auto upper = result("mask_upper", grh::sliceStatic, 65, {joined});
    graph.setAttr(graph.valueDef(upper), "sliceStart", int64_t{7});
    graph.setAttr(graph.valueDef(upper), "sliceEnd", int64_t{71});
    fixture.convert();
    fixture.split();
    partitionEvent(fixture);
    const std::string body = R"CPP(
using Wide = unsigned _BitInt(128);
model.init();
for (unsigned i = 0; i < 256; ++i) {
    model.mask_a = static_cast<std::uint8_t>(i);
    model.mask_b = static_cast<std::uint8_t>(255 - i);
    model.mask_signed = static_cast<std::int8_t>(i);
    model.mask_word = UINT64_C(0xfedcba9876543210) ^ i;
    const Wide wide = (Wide(1) << 64) | Wide(model.mask_word);
    model.mask_wide = wide | (Wide(1) << 100);
    model.mask_amount = static_cast<std::uint8_t>(i);
    model.eval();
    const auto a = i & 127u, b = 255 - i;
    const auto extended = i < 128 ? i : i + 256;
    assert(model.mask_mixed == (a | b));
    assert(model.mask_extension == (extended ^ a));
    assert(model.mask_word_result == (model.mask_word | a));
    assert(model.mask_cmp == (a < b));
    assert(model.mask_select == (a < b ? wide : Wide(model.mask_word)));
    assert(model.mask_shift == (i < 65 ? wide >> i : Wide(0)));
    assert(model.mask_concat == ((wide << 7) | a));
    assert(model.mask_upper == wide);
}
)CPP";
    manualCase(fixture, "redundant-masks-off", 1024, "", body, false, {{"elide-redundant-masks", "off"}});
    manualCase(fixture, "redundant-masks-on", 1024, "", body, false, {{"elide-redundant-masks", "on"}});
    const auto off = generatedCpp(artifact("redundant-masks-off") / "model");
    const auto on = generatedCpp(artifact("redundant-masks-on") / "model");
    const auto count = [](const std::string& source) {
        std::size_t found = 0;
        for (auto at = source.find("&UINT64_C("); at != std::string::npos;
             at = source.find("&UINT64_C(", at + 1)) ++found;
        return found;
    };
    require(count(on) < count(off), "Redundant mask fixture did not exercise the emitter switch");
}

void testNarrowConstantLogicalShifts() {
    Fixture fixture; auto& graph = fixture.graph;
    const auto data = fixture.input("shift_data", 128);
    std::vector<::wolvrix::lib::core::OperationId> placements;
    const auto place = [&](::wolvrix::lib::core::ValueId value) {
        placements.push_back(graph.valueDef(value)); return value;
    };
    const auto one = place(fixture.constant(1, "1'b1"));
    struct AmountCase { std::string name; unsigned width; bool sign; ::wolvrix::lib::core::ValueId value{}; };
    std::vector<AmountCase> amounts{
        {"u32",32,false}, {"u8",8,false}, {"s8",8,true},
        {"u16",16,false}, {"s16",16,true}, {"u31",31,false}, {"s31",31,true},
        {"s32",32,true}, {"u64",64,false}, {"s64",64,true},
        {"u128",128,false}, {"s128",128,true}
    };
    for (auto& amount : amounts) {
        auto type = Fixture::type(amount.width); type.isSigned = amount.sign;
        amount.value = graph.createValue(graph.internSymbol("shift_amount_" + amount.name), type);
        graph.bindInputPort("shift_amount_" + amount.name, amount.value);
    }
    struct ShiftCase {
        unsigned width; bool sign; uint64_t bits; std::size_t amount;
        ::wolvrix::lib::core::ValueId source{}, shifted{}, selected{};
        std::string inputName;
    };
    std::vector<ShiftCase> cases;
    // Keep the original 5/6/7/8 sources in one owner with the shared dynamic
    // amount. Width-two/three literals deliberately exercise normalization.
    for (const auto width : {2u,3u,4u})
        for (const auto bits : {UINT64_C(5),UINT64_C(6),UINT64_C(7),UINT64_C(8)})
            cases.push_back({width,false,bits,0});
    for (const auto width : {2u,3u,4u}) {
        ShiftCase item{width,false,0,0};
        item.inputName = "shift_runtime_u" + std::to_string(width); cases.push_back(std::move(item));
    }
    for (std::size_t amount = 1; amount < amounts.size(); ++amount) {
        for (const auto bits : {UINT64_C(5),UINT64_C(6),UINT64_C(7)})
            cases.push_back({3,false,bits,amount});
        cases.push_back({4,false,8,amount});
    }
    for (const auto width : {8u,16u,31u,32u,64u}) {
        const auto high = uint64_t{1} << (width - 1);
        const auto mask = width == 64 ? UINT64_MAX : (uint64_t{1} << width) - 1;
        for (const auto sign : {false,true})
            for (const auto bits : {high,mask,UINT64_C(127),UINT64_C(128)})
                cases.push_back({width,sign,bits,0});
    }
    std::vector<::wolvrix::lib::core::ValueId> selectedBits;
    for (std::size_t index = 0; index < cases.size(); ++index) {
        auto& item = cases[index];
        auto sourceType = Fixture::type(item.width); sourceType.isSigned = item.sign;
        if (item.inputName.empty()) {
            item.source = place(fixture.compute(::wolvrix::lib::dialect::grh::op::constant, sourceType, {}));
            graph.setAttr(graph.valueDef(item.source), "constValue", std::to_string(item.width) +
                (item.sign ? "'sd" : "'d") + std::to_string(item.bits));
            graph.setOpSymbol(graph.valueDef(item.source), graph.internSymbol("narrow_shift_constant_" + std::to_string(index)));
        } else item.source = fixture.input(item.inputName, item.width);
        // Explicit unsigned result types define the logical bit image even
        // for signed source constants; signed-result shift policy is separate.
        item.shifted = place(fixture.compute(::wolvrix::lib::dialect::grh::op::lShr, Fixture::type(item.width),
            {item.source, amounts[item.amount].value}));
        const auto shiftedData = place(fixture.compute(::wolvrix::lib::dialect::grh::op::lShr, Fixture::type(128), {data, item.shifted}));
        item.selected = place(fixture.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, Fixture::type(1), {shiftedData}));
        graph.setAttr(graph.valueDef(item.selected), "sliceStart", int64_t{0});
        graph.setAttr(graph.valueDef(item.selected), "sliceEnd", int64_t{0});
        graph.bindOutputPort("shift_bit_" + std::to_string(index), item.selected);
        selectedBits.push_back(item.selected);
    }
    struct SignedResultCase {
        unsigned width; int64_t value; std::string inputName;
        ::wolvrix::lib::core::ValueId source{}, shifted{};
    };
    std::vector<SignedResultCase> signedResults;
    for (const auto width : {8u,16u,32u}) {
        for (const auto value : {int64_t{-1},int64_t{-3},-(int64_t{1} << (width-1))})
            signedResults.push_back({width,value,{}});
        signedResults.push_back({width,0,"shift_signed_runtime_s" + std::to_string(width)});
    }
    for (std::size_t index=0; index<signedResults.size(); ++index) {
        auto& item=signedResults[index];
        auto type=Fixture::type(item.width); type.isSigned=true;
        if (item.inputName.empty()) {
            item.source=place(fixture.compute(::wolvrix::lib::dialect::grh::op::constant,type,{}));
            const auto bits=static_cast<uint64_t>(item.value)&((uint64_t{1}<<item.width)-1);
            graph.setAttr(graph.valueDef(item.source),"constValue",std::to_string(item.width)+"'sd"+std::to_string(bits));
            graph.setOpSymbol(graph.valueDef(item.source),graph.internSymbol("signed_result_lshr_constant_"+std::to_string(index)));
        } else {
            item.source=graph.createValue(graph.internSymbol(item.inputName),type);
            graph.bindInputPort(item.inputName,item.source);
        }
        item.shifted=place(fixture.compute(::wolvrix::lib::dialect::grh::op::lShr,type,{item.source,amounts[0].value}));
        graph.bindOutputPort("shift_signed_result_"+std::to_string(index),item.shifted);
        const auto low=place(fixture.compute(::wolvrix::lib::dialect::grh::op::sliceStatic,Fixture::type(1),{item.shifted}));
        graph.setAttr(graph.valueDef(low),"sliceStart",int64_t{0});
        graph.setAttr(graph.valueDef(low),"sliceEnd",int64_t{0});
        selectedBits.push_back(low);
    }
    const auto imported = graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport, graph.internSymbol("audit_narrow_constant_shifts"));
    std::vector<std::string> argumentNames;
    std::string signature, audit;
    for (std::size_t index = 0; index < selectedBits.size(); ++index) {
        const auto argument = "bit" + std::to_string(index); argumentNames.push_back(argument);
        if (index) signature += ',';
        signature += "std::uint8_t " + argument;
        audit += "checksum=(checksum*33+" + argument + ")&255;\n";
    }
    graph.setAttr(imported, "argsName", argumentNames);
    graph.setAttr(imported, "argsDirection", std::vector<std::string>(selectedBits.size(), "input"));
    graph.setAttr(imported, "argsWidth", std::vector<int64_t>(selectedBits.size(), 1));
    graph.setAttr(imported, "argsSigned", std::vector<bool>(selectedBits.size(), false));
    graph.setAttr(imported, "hasReturn", true); graph.setAttr(imported, "returnWidth", int64_t{8});
    const auto call = graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicCall);
    graph.setAttr(call, "targetImportSymbol", std::string("audit_narrow_constant_shifts"));
    graph.addOperand(call, one);
    for (const auto value : selectedBits) graph.addOperand(call, value);
    const auto checksum = graph.createValue(Fixture::type(8)); graph.addResult(call, checksum); place(checksum);
    graph.bindOutputPort("shift_checksum", checksum);
    run(fixture.design, "grh-to-grhsim", fixture.session); fixture.split();
    run(fixture.design, "activity-partition", fixture.session);
    for (const auto op : graph.operations()) {
        const auto path = owner(graph, op);
        if (path.size() == 3 && path.front() == "compute")
            graph.setAttr(op, sim::kPartition, Owner{"compute", "narrow_constant_shifts", "shared"});
    }
    setTestComputeOrder(fixture, {"narrow_constant_shifts"});
    run(fixture.design, "split-compute-nba", fixture.session);
    const std::string support = R"CPP(
using ShiftWide = unsigned _BitInt(128);
// Divide the normalized source pattern, then query the selected source-data
// bit. This oracle never performs the generated dynamic 128-bit right shift.
static bool expectedShiftBit(std::uint64_t low, std::uint64_t high, std::uint64_t constant,
                             unsigned width, ShiftWide amount) {
    if (width < 64) constant %= std::uint64_t{1} << width;
    if (amount >= width) constant = 0;
    else for (unsigned remaining=static_cast<unsigned>(amount); remaining; --remaining) constant /= 2;
    if (constant >= 128) return false;
    auto word = constant < 64 ? low : high;
    for (unsigned remaining=static_cast<unsigned>(constant%64); remaining; --remaining) word /= 2;
    return word%2 != 0;
}
// Preserve the existing signed-result LShr behavior: a negative host scalar
// supplies sign-filled low bits below W, while counts at/above W return zero.
static std::int64_t expectedSignedLshr(std::int64_t value,unsigned width,ShiftWide amount) {
    if (amount>=width) return 0;
    for (unsigned remaining=static_cast<unsigned>(amount); remaining; --remaining)
        value=value/2-(value<0 && value%2!=0);
    return value;
}
)CPP" + std::string("extern \"C\" std::uint8_t audit_narrow_constant_shifts(") + signature +
        ") { unsigned checksum=0;\n" + audit + "return static_cast<std::uint8_t>(checksum); }\n";
    std::string prepare, verify;
    for (const auto& amount : amounts) {
        const auto port = "model.shift_amount_" + amount.name;
        prepare += port + "=static_cast<decltype(" + port + ")>(rawAmount);\n";
    }
    for (std::size_t index = 0; index < cases.size(); ++index) {
        const auto& item = cases[index]; const auto& amount = amounts[item.amount];
        if (!item.inputName.empty()) {
            const auto input = "model." + item.inputName;
            prepare += input + "=static_cast<decltype(" + input + ")>((pattern[0]^pattern[1]^"
                "static_cast<std::uint64_t>(rawAmount))+epoch*5);\n";
        }
        const auto port = "model.shift_amount_" + amount.name;
        const auto rawAmount = amount.width == 128 ? "ShiftWide(" + port + ")" :
            "(ShiftWide(" + port + ")&ShiftWide(UINT64_C(" +
                std::to_string(amount.width == 64 ? UINT64_MAX : (uint64_t{1} << amount.width) - 1) + ")))";
        const auto expected = "expected" + std::to_string(index);
        const auto source = item.inputName.empty() ? "UINT64_C(" + std::to_string(item.bits) + ')' :
            "static_cast<std::uint64_t>(model." + item.inputName + ')';
        verify += "const bool " + expected + "=expectedShiftBit(pattern[0],pattern[1]," +
            source + ',' + std::to_string(item.width) + ',' + rawAmount + ");\n";
        verify += "assert(model.shift_bit_" + std::to_string(index) + "==" + expected + "); "
            "checksum=(checksum*33+" + expected + ")&255;\n";
    }
    for (std::size_t index=0; index<signedResults.size(); ++index) {
        const auto& item=signedResults[index];
        std::string source=std::to_string(item.value);
        if (!item.inputName.empty()) {
            source="model."+item.inputName;
            prepare+=source+"=static_cast<decltype("+source+")>(epoch==0 ? -3 : epoch==1 ? -1 : "+
                std::to_string(-(int64_t{1}<<(item.width-1)))+");\n";
        }
        const auto expected="signedExpected"+std::to_string(index);
        verify+="const auto "+expected+"=expectedSignedLshr("+source+','+std::to_string(item.width)+
            ",ShiftWide(model.shift_amount_u32));\n";
        verify+="assert(static_cast<std::int64_t>(model.shift_signed_result_"+std::to_string(index)+")=="+expected+"); "
            "checksum=(checksum*33+(static_cast<std::uint64_t>("+expected+")&1))&255;\n";
    }
    const std::string body = R"CPP(
const std::array<ShiftWide,37> rawAmounts{
    0,1,2,3,4,5,6,7,8,9,15,16,17,30,31,32,33,63,64,65,127,128,255,256,65535,65536,
    ShiftWide(1)<<30, ShiftWide(1)<<31, (ShiftWide(1)<<31)|1,
    ShiftWide(1)<<32, (ShiftWide(1)<<32)|2, ShiftWide(1)<<63, (ShiftWide(1)<<63)|3,
    ShiftWide(1)<<64, (ShiftWide(1)<<64)|4, ShiftWide(1)<<100, ~ShiftWide(0)
};
const std::array<std::array<std::uint64_t,2>,6> patterns{{
    {0,0}, {UINT64_MAX,UINT64_MAX},
    {UINT64_C(0x0123456789abcdef),UINT64_C(0xfedcba9876543210)},
    {UINT64_C(0xaaaaaaaaaaaaaaaa),UINT64_C(0x5555555555555555)},
    {1,UINT64_C(0x8000000000000000)}, {UINT64_C(0x8000000000000000),1}
}};
for (unsigned epoch=0; epoch<3; ++epoch) {
    model.init();
    for (const auto rawAmount : rawAmounts) for (const auto& pattern : patterns) {
        model.shift_data=(ShiftWide(pattern[1])<<64)|pattern[0];
)CPP" + prepare + "model.eval(); unsigned checksum=0;\n" + verify + R"CPP(
        assert(model.shift_checksum==checksum);
    }
}
)CPP";
    for (const auto budget : {16,1024}) {
        const auto label = "narrow-constant-lshr-b" + std::to_string(budget);
        manualCase(fixture, label, budget, support, body, false,
            {{"inline-supernodes", "off"}, {"compact-boundaries", "off"}});
        const auto directory = artifact(label) / "model";
        const auto functions = mappedRecords(readFile(directory / "code-map.json"), "functions");
        std::string sharedRoot;
        for (const auto op : placements) {
            const auto id = "\"o" + std::to_string(op.index) + "\""; std::string root;
            for (const auto& function : functions) if (function.find(id) != std::string::npos) {
                std::smatch match;
                require(std::regex_search(function, match, std::regex(R"REGEX("root_function":"([^"]+)")REGEX")),
                        "Narrow-shift function omitted its original owner");
                root = match[1].str(); break;
            }
            require(root.starts_with("sn_"), "Narrow-shift operation left its General owner or lost provenance");
            if (sharedRoot.empty()) sharedRoot = root;
            require(root == sharedRoot, "Narrow-shift sources and dependent shifts no longer share one General owner");
        }
        for (const auto& item : cases) if (item.inputName.empty())
            require(graph.opKind(graph.valueDef(item.source)) == ::wolvrix::lib::dialect::grh::op::constant,
                    "Narrow-shift regression no longer uses a true constant producer");
        for (const auto& item : signedResults) {
            require(graph.valueLogicalType(item.shifted).isSigned,
                    "Signed-result LShr regression lost its signed result type");
            if (item.inputName.empty()) require(graph.opKind(graph.valueDef(item.source))==::wolvrix::lib::dialect::grh::op::constant,
                    "Signed-result LShr regression no longer uses a true constant producer");
        }
    }
    manualCase(fixture, "narrow-constant-lshr-standalone-budget", 16, support, body, false,
        {{"inline-supernodes", "off"}, {"compact-boundaries", "off"}, {"standalone-supernode-max-lines", "4096"}});
    const auto split = generatedCpp(artifact("narrow-constant-lshr-b16") / "model");
    const auto enlarged = generatedCpp(artifact("narrow-constant-lshr-standalone-budget") / "model");
    const std::regex chunk(R"(GrhSIM_top::sn_[0-9]+_chunk[0-9]+\()");
    require(std::regex_search(split, chunk) && !std::regex_search(enlarged, chunk),
            "Standalone line budget did not keep the wide shift producer and consumers in one function");
}
}

int main() {
    try { testStreamingJsonWriter(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    // Boundary-role and bitmap cases are appended after the common models.
    // Append after testModels initializes the generated execution Makefile.
    // Literal-format cases join the same generated-model execution target.
    try { testChunkWriter(); testModels(); testNamedModelStores(); testMultipleComputePartitionActivation(); testLargeStoreConstruction(); testChunkExecution(); testEffectsAndCalls(); testFirrtlLiteralFormats(); testDpiTriggerActivation(); testDpiIntegralAliases(); testDpiMixedTypes(); testArrayViewsAndWide(); testContiguousArrayImages(); testPackedBoolUnpack(); testLargeConcatExpressions(); testArrayViewElision(); testReadmemAndRandomInit(); testNonconvergence(); testMemoryActivationAndCancellation(); testDeferredTasks(); testScalarCancellation(); testWholeArrayWriteActivation(); testWaveformContents(); testExecutionCounters(); generateObservationModels(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    try { testTableStateDump(); testConstantTaskFormats(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    try { testSingleClockNext(); testSingleClockGroupedNextFanout(); testSingleClockChangeDrivenTasks(); testSingleClockNextAfterDpiException(); testSingleClockFirrtlResetAndDivider(); testSingleClockMixedWriter(); testDpiEventSample(); testSystemVerilogMonitor(); testUnclockedTaskActivation(); testCombArrayUpdate(); testGuardedWriteArguments(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    try { testMergedWriteCallGuards(); testSharedScalarWrites(); testFoldScalarWrites(); testFoldFirrtlAsyncReset();
          testSameRoundComputePropagation(); testComputePendingWordGuard(); testComputePendingWordGuard(true); testComputeBatchGuard();
          testSingleClockCompactComputeDispatch();
          testSingleClockArrayWriteActivation();
          testComputePendingAfterDpiException(); testEvalPortLifetime(); testRedundantMaskElision(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    try { testComputeClockIsolation(); testWriterPriorityAndDerivedEdges(); testWritersAcrossEvents(); testComputeActivityAcrossBytes(); testLargeWriterGroup(); testWriterStateRead(); testMultipleClockEnables(); testCommitArraySnapshots(); testMaskedViewBits(); testStaticArrayWindows(); testDynamicArrayBits(); testPackedArrayConstants(); testSnapshotIdentityViews(); testLeafAssemblyViews(); testLeafAssemblyEdges(); testLeafAssemblyConstants(); testPrivateMuxRegions(); testNestedPrivateMuxRegions(); testNumericSelects(); testNarrowConstantLogicalShifts(); testIndexedMemoryWake(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
