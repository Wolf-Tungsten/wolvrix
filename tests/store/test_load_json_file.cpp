#include "core/wolvrix.hpp"
#include "dialect/grh/ops.hpp"
#include "core/load.hpp"
#include "core/store.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#ifndef WOLF_SV_EMIT_ARTIFACT_DIR
#error "WOLF_SV_EMIT_ARTIFACT_DIR must be defined"
#endif

namespace {

using namespace wolvrix::lib;

void require(bool condition, const std::string &message) {
    if (!condition) throw std::runtime_error(message);
}

void writeFile(const std::filesystem::path &path, const std::string &text) {
    std::ofstream stream(path, std::ios::binary);
    stream << text;
    stream.close();
    require(!stream.fail(), "failed to write fixture");
}

std::string stored(const ::wolvrix::lib::core::Design &design, ::wolvrix::lib::core::JsonPrintMode mode = ::wolvrix::lib::core::JsonPrintMode::PrettyCompact) {
    ::wolvrix::lib::core::StoreJson writer;
    ::wolvrix::lib::core::StoreOptions options;
    options.jsonMode = mode;
    options.emitDefUsers = true;
    options.emitSourceLocations = true;
    const auto text = writer.storeToString(design, options);
    require(text.has_value(), "failed to serialize fixture");
    return *text;
}

void checkBoth(const std::filesystem::path &path, const std::string &text) {
    writeFile(path, text);
    ::wolvrix::lib::core::LoadJson loader;
    const auto expected = loader.load(text);
    const auto actual = loader.loadFile(path);
    require(stored(actual) == stored(expected), "file/text load differ: " + path.string());
}

void checkRejected(const std::filesystem::path &path, const std::string &text,
                   std::string_view expectedDiagnostic = {}) {
    writeFile(path, text);
    ::wolvrix::lib::core::LoadJson loader;
    std::string expectedError;
    try { auto design = loader.load(text); }
    catch (const std::exception &error) { expectedError = error.what(); }
    require(!expectedError.empty(), "text loader unexpectedly accepted invalid fixture");
    std::string actualError;
    try { auto design = loader.loadFile(path); }
    catch (const std::exception &error) { actualError = error.what(); }
    require(!actualError.empty(), "file loader unexpectedly accepted invalid fixture");
    require(actualError == expectedError, "file/text diagnostics differ: " + actualError + " / " + expectedError);
    require(expectedError.find(expectedDiagnostic) != std::string::npos, "unexpected diagnostic: " + expectedError);
}

void checkLegacyStaticActivity(const std::filesystem::path &path) {
    core::Design design;
    auto &graph = design.createGraph("top");
    auto &body = design.createGraph("body");
    design.markAsTop("top");
    const auto input = body.createValue(body.internSymbol("input"), 1, false);
    const auto result = body.createValue(body.internSymbol("array"), 2, false, core::ValueType::Logic,
                                         std::vector<int64_t>{2});
    body.bindInputPort("input", input);
    body.bindOutputPort("array", result);
    const auto op = body.createOperation(dialect::grh::op::arrayCreate, body.internSymbol("assemble"));
    body.addOperand(op, input);
    body.addOperand(op, input);
    body.addResult(op, result);
    body.setAttr(op, "grhsim.simplify.source", std::string("legacy-source"));
    body.setAttr(op, "grhsim.activity", 0.75);
    body.setMetadata("grhsim.simplify.value-sources", std::vector<std::string>{"array", "legacy-source"});
    body.setMetadata("f54.activity-default.extra", 0.5);
    const auto expected = stored(design);

    graph.setMetadata("f54.activity-default", 1.0);
    body.setMetadata("f54.activity-default", 1.0);
    body.setMetadata("f54.value-activities", std::vector<std::string>{"array", "0.25"});
    body.setAttr(op, "f54.activity", 0.25);
    const auto legacy = stored(design);
    require(legacy != expected, "fixture did not serialize legacy activity attributes");
    writeFile(path, legacy);

    core::LoadJson loader;
    require(stored(loader.load(legacy)) == expected, "text load changed the checkpoint beyond legacy activity");
    require(stored(loader.loadFile(path)) == expected, "file load changed the checkpoint beyond legacy activity");
}

::wolvrix::lib::core::Design fixture() {
    ::wolvrix::lib::core::Design design;
    auto &graph = design.createGraph("top");
    design.createGraph("empty");
    design.registerGraphAlias("top_alias", graph);
    design.markAsTop("top");
    design.addDeclaredSymbol(design.internSymbol("design_decl"));
    graph.addDeclaredSymbol(graph.internSymbol("graph_decl"));
    const auto z = graph.createValue(graph.internSymbol("z"), 8, false);
    const auto a = graph.createValue(graph.internSymbol("a"), 8, false);
    const auto mid = graph.createValue(graph.internSymbol("mid"), 8, false);
    const auto out = graph.createValue(graph.internSymbol("out"), 8, false);
    graph.bindInputPort("z", z);
    graph.bindInputPort("a", a);
    graph.bindOutputPort("out", out);
    const auto consumer = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign, graph.internSymbol("consumer"));
    graph.addOperand(consumer, mid);
    graph.addResult(consumer, out);
    const auto producer = graph.createOperation(::wolvrix::lib::dialect::grh::op::add, graph.internSymbol("producer"));
    graph.addOperand(producer, z);
    graph.addOperand(producer, a);
    graph.addResult(producer, mid);
    const auto group = graph.addGenerateGroup(graph.internSymbol("scope"), graph.internSymbol("group"));
    graph.addGenerateGroupSymbol(group, graph.valueSymbol(out));
    graph.addGenerateGroupSymbol(group, graph.operationSymbol(producer));

    std::string longText(64 * 1024 - 2, 'x');
    longText += "\n\"\\\t unicode \xC3\xA9";
    longText.append(64 * 1024, 'y');
    graph.setMetadata("long-text", longText);
    graph.setMetadata("bools", std::vector<bool>{false, true, false});
    graph.setMetadata("ints", std::vector<int64_t>{-7, 0, 9223372036854775807LL});
    graph.setMetadata("doubles", std::vector<double>{-0.5, 1.25, 1.0e100});
    graph.setMetadata("scalar-bool", true);
    graph.setMetadata("scalar-int", int64_t{-123});
    graph.setMetadata("scalar-double", 3.125);
    std::vector<std::string> inventory;
    for (unsigned i = 0; i < 30000; ++i)
        inventory.push_back("[\"top\",\"instance_" + std::to_string(i) + "\",\"node\"]");
    graph.setMetadata("firrtl.nodeInventory", std::move(inventory));
    graph.setAttr(producer, "originModules", std::vector<std::string>{"u_top$u_producer", "u_alias"});
    graph.setAttr(producer, "note", longText);
    graph.setAttr(producer, "empty", std::vector<std::string>{});
    ::wolvrix::lib::core::SrcLoc location;
    location.file = "test\\file\".fir";
    location.line = 123;
    location.origin = "origin\nline";
    location.note = longText;
    graph.setValueSrcLoc(mid, location);
    graph.setOpSrcLoc(producer, location);

    const auto ioIn = graph.createValue(graph.internSymbol("io_in"), 1, false);
    const auto ioOut = graph.createValue(graph.internSymbol("io_out"), 1, false);
    const auto ioOe = graph.createValue(graph.internSymbol("io_oe"), 1, false);
    graph.bindInoutPort("io", ioIn, ioOut, ioOe);
    graph.createValue(graph.internSymbol("shaped"), 48, true, ::wolvrix::lib::core::ValueType::Logic,
                      std::vector<int64_t>{2, 3}, ::wolvrix::lib::core::LogicDomain::TwoState);
    for (unsigned i = 0; i < 5000; ++i)
        graph.createValue(graph.internSymbol("unused_" + std::to_string(i)), 1, false);
    return design;
}

} // namespace

int main() {
    try {
        const auto directory = std::filesystem::path(WOLF_SV_EMIT_ARTIFACT_DIR) / "load-json-file";
        std::filesystem::create_directories(directory);
        auto design = fixture();
        unsigned index = 0;
        for (const auto mode : {::wolvrix::lib::core::JsonPrintMode::Compact, ::wolvrix::lib::core::JsonPrintMode::PrettyCompact,
                                ::wolvrix::lib::core::JsonPrintMode::Pretty}) {
            checkBoth(directory / ("mode-" + std::to_string(index++) + ".json"), stored(design, mode));
        }
        checkLegacyStaticActivity(directory / "legacy-static-activity.json");
        checkRejected(directory / "legacy-grhsim-metadata.json", R"json({"graphs":[{
            "symbol":"g","metadata":{"f54.stage2.schedule":{"t":"int[]","vs":[1]}},
            "declaredSymbols":[],"vals":[]
          }],"declaredSymbols":[]})json",
                      "Incompatible GRHSIM checkpoint: legacy graph metadata key 'f54.stage2.schedule'");
        checkRejected(directory / "legacy-grhsim-op-attr.json", R"json({"graphs":[{
            "symbol":"g","declaredSymbols":[],"vals":[],
            "ports":{"in":[],"out":[],"inout":[]},
            "ops":[{"id":1,"kind":"grh.assign","attrs":{"f54ReadInBounds":{"t":"bool","v":true}}}]
          }],"declaredSymbols":[]})json",
                      "Incompatible GRHSIM checkpoint: legacy operation attribute key 'f54ReadInBounds'");

        const std::string reordered = R"json({
          "tops":["g"], "aliases":{"alias":"g"}, "declaredSymbols":["design"],
          "graphs":[{
            "ops":[{"id":22,"out":[12],"in":[11],"attrs":{
              "text":{"t":"string","v":"\u00e9\n\\\""},
              "items":{"t":"int[]","vs":[1,2,3]}},"sym":"assign","kind":"grh.assign"}],
            "ports":{"out":[{"val":12,"name":"out"}],"in":[{"val":11,"name":"input"}],"inout":[]},
            "metadata":{"opaque":{"t":"string[]","vs":["a","b"]}},
            "generateGroups":[{"symbols":["assign","out"],"name":"grp","scope":"scope"}],
            "vals":[{"id":11,"out":false,"in":true,"inout":false,"domain":"4state","type":"logic","sgn":false,"w":8,"sym":"input",
                      "users":[{"op":22,"idx":0}]},
                    {"id":12,"out":true,"in":false,"inout":false,"domain":"4state","type":"logic","sgn":false,"w":8,"sym":"out",
                      "def":22,"users":[]}],
            "declaredSymbols":["decl"],"symbol":"g","symbol":"ignored duplicate"
          }]
        })json";
        checkBoth(directory / "reordered.json", reordered);
        // End a read buffer on a sign, within the digits, or after the token.
        for (const std::size_t prefix : {1, 7, 19}) {
            auto split = reordered;
            const auto pos = split.find("1,2,3");
            split.replace(pos, 5, "-999999999999999999,0,-9223372036854775808,9223372036854775807");
            split.insert(pos, 64 * 1024 - prefix - pos, ' ');
            checkBoth(directory / ("split-" + std::to_string(prefix) + ".json"), split);
        }
        for (const std::string token : {"-01", "-", "1e-", "-0.", "999999999999999999999999999999"}) {
            auto invalid = reordered;
            invalid.replace(invalid.find("1,2,3"), 5, token);
            checkRejected(directory / "invalid-token.json", invalid);
        }
        // Mix dense and sparse IDs without a reverse use list.
        const std::string sparse = R"json({"graphs":[{
            "symbol":"g","declaredSymbols":[],
            "vals":[{"id":1,"w":8,"sgn":false,"domain":"2state","in":false,"out":false},
                    {"id":4294967295,"w":8,"sgn":false,"domain":"2state","in":false,"out":false}],
            "ports":{"in":[],"out":[],"inout":[]},
            "ops":[{"id":4294967295,"kind":"grh.assign","in":[1],"out":[4294967295]}]
          }],"declaredSymbols":[],"tops":["g"]})json";
        checkBoth(directory / "sparse.json", sparse);
        auto duplicateFields = sparse;
        duplicateFields.insert(duplicateFields.find("\"w\":8"), "\"w\":8,\"w\":false,");
        duplicateFields.insert(duplicateFields.find("\"kind\""), "\"k\\u0069nd\":\"grh.assign\",\"kind\":null,");
        checkBoth(directory / "first-field.json", duplicateFields);
        for (std::size_t prefix = 1; prefix <= 6; ++prefix) {
            auto split = duplicateFields;
            const auto pos = split.find("\"kind\"");
            split.insert(pos, 64 * 1024 - prefix - pos, ' ');
            checkBoth(directory / ("split-key-" + std::to_string(prefix) + ".json"), split);
        }
        auto unknownFields = sparse;
        unknownFields.insert(unknownFields.find("\"kind\""), "\"z\":false,\"aa\":[],\"a\":0,");
        checkRejected(directory / "field-order.json", unknownFields, "unknown field a");
        auto nonObject = sparse;
        nonObject.insert(nonObject.find("\"vals\":[") + 8, "null,");
        checkRejected(directory / "record-type.json", nonObject, "value: expected object");
        auto invalidId = sparse;
        invalidId.replace(invalidId.find("\"id\":1") + 5, 1, "0");
        checkRejected(directory / "zero-id.json", invalidId, "expected positive 32-bit ID");
        auto unknownField = sparse;
        unknownField.insert(unknownField.find("\"id\":1"), "\"w2\":8,");
        checkRejected(directory / "unknown-value-field.json", unknownField, "unknown field w2");
        unknownField = sparse;
        unknownField.insert(unknownField.find("\"kind\""), "\"dbg\":0,");
        checkRejected(directory / "unknown-operation-field.json", unknownField, "unknown field dbg");
        const auto key = sparse.find("4294967295");
        auto duplicate = sparse;
        duplicate.replace(key, 10, "1");
        checkRejected(directory / "duplicate.json", duplicate, "Duplicate value ID");
        auto missing = sparse;
        missing.replace(key, 10, "2");
        checkRejected(directory / "missing-ref.json", missing, "unknown value ID");
        auto incorrect = sparse;
        incorrect.insert(incorrect.find("\"id\":1"), "\"def\":4294967295,");
        checkRejected(directory / "wrong-def.json", incorrect, "defining operation ID");
        auto wrongUsers = sparse;
        wrongUsers.insert(wrongUsers.find("\"id\":1"), "\"users\":[],");
        checkRejected(directory / "wrong-users.json", wrongUsers, "user list");
        checkRejected(directory / "trailing.json", reordered + "garbage");
        checkRejected(directory / "truncated.json", reordered.substr(0, reordered.size() - 4));
        checkRejected(directory / "invalid-escape.json", "{\"graphs\":[],\"declaredSymbols\":[],\"unknown\":[\"\\q\"]}");
        checkRejected(directory / "invalid-number.json", "{\"graphs\":[],\"declaredSymbols\":[],\"unknown\":[1e99999]}");
        checkRejected(directory / "unknown-value.json", R"json({"graphs":[{
            "symbol":"g","metadata":{},"declaredSymbols":[],"vals":[],
            "ops":[{"id":1,"kind":"grh.assign","in":[99],"out":[]}]
          }],"declaredSymbols":[]})json");
        checkRejected(directory / "unknown-field.json", R"json({"unknown":0,"graphs":[],"declaredSymbols":[]})json");
        bool missingRejected = false;
        try { auto result = ::wolvrix::lib::core::LoadJson().loadFile(directory / "missing.json"); }
        catch (const std::exception &) { missingRejected = true; }
        require(missingRejected, "missing file was accepted");
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "[load-json-file] " << error.what() << '\n';
        return 1;
    }
}
