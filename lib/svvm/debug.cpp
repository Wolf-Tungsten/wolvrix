#include "runtime.hpp"
#include <filesystem>
#include <sstream>

namespace wolvrix::svvm::runtime {
namespace {
std::string outputPath(const Runtime& vm, const BoundModel& dut, const char* file) {
    auto prefix = vm.bound.size() > 1 ? dut.path + "." : "";
    return (std::filesystem::path(vm.debugDir) / (prefix + file)).string();
}

std::string timeUnit(uint64_t precision) {
    for (auto unit : {"fs", "ps", "ns", "us", "ms", "s"}) {
        if (precision < 1000) return std::to_string(precision) + unit;
        precision /= 1000;
    }
    throw std::runtime_error("invalid VCD time precision");
}

void writeHeader(std::ostream& stream, const std::vector<BoundModel*>& models, uint64_t precision) {
    stream << "$timescale " << timeUnit(precision) << " $end\n";
    size_t id = 0;
    std::vector<std::string> scopes;
    for (auto* dut : models) {
        std::istringstream path(dut->path);
        std::string name;
        size_t depth = 0;
        while (std::getline(path, name, '.')) {
            if (depth < scopes.size() && scopes[depth] != name) {
                while (scopes.size() > depth) {
                    stream << "$upscope $end\n";
                    scopes.pop_back();
                }
            }
            if (depth++ == scopes.size()) {
                stream << "$scope module " << name << " $end\n";
                scopes.push_back(name);
            }
        }
        for (auto& port : std::span(dut->api->ports, dut->api->size)) {
            stream << "$var wire " << port.width << " p" << id++ << " " << port.name;
            if (port.width > 1) stream << " [" << port.width - 1 << ":0]";
            stream << " $end\n";
        }
    }
    for (size_t depth = scopes.size(); depth; --depth) stream << "$upscope $end\n";
    stream << "$enddefinitions $end\n";
}
}

void Runtime::selectDump(const CallExpression& call, Env frame) {
    auto location = call.sourceRange.start();
    if (vcd.is_open()) fail(location, "$dumpvars after tracing started");
    auto arguments = call.arguments();
    auto depth = arguments.empty() ? 0 : integer(eval(*arguments.front(), frame));
    if (depth < 0) fail(location, "negative $dumpvars depth");
    auto select = [&](BoundModel& dut) {
        if (std::ranges::find(vcdModels, &dut) == vcdModels.end()) vcdModels.push_back(&dut);
    };
    if (arguments.size() <= 1) {
        for (auto& dut : bound) {
            if (!depth || std::ranges::count(dut.path, '.') < depth) select(dut);
        }
    }
    for (size_t index = 1; index < arguments.size(); ++index) {
        auto symbol = arguments[index]->as<ArbitrarySymbolExpression>().symbol;
        auto scope = symbol->getHierarchicalPath();
        bool found = false;
        for (auto& dut : bound) {
            if (dut.path != scope && !dut.path.starts_with(scope + ".")) continue;
            auto suffix = std::string_view(dut.path).substr(scope.size());
            if (depth && std::ranges::count(suffix, '.') >= depth) continue;
            select(dut);
            found = true;
        }
        if (!found) fail(location, "$dumpvars requires a selected DUT or a parent scope: " + scope);
    }
    if (vcdModels.empty()) fail(location, "$dumpvars requires at least one bound DUT");
}

void Runtime::openDebug() {
    if (modelDebug.empty()) return;
    std::filesystem::create_directories(debugDir);
    int timescale = -15;
    for (auto scale = precisionFs; scale > 1; scale /= 10) ++timescale;
    for (auto& dut : bound) {
        if (!dut.debug || !dut.debug->open) continue;
        auto path = outputPath(*this, dut, "wave.fst");
        dut.debug->open(dut.instance.get(), path.c_str(), timescale);
        traced.push_back(&dut);
    }
}

void Runtime::dumpDebug() {
    for (auto* dut : traced) dut->debug->dump(dut->instance.get(), now);
    if (vcdModels.empty()) return;
    bool first = !vcd.is_open();
    if (first) {
        for (auto* dut : traced) {
            if (std::filesystem::exists(vcdPath) &&
                std::filesystem::equivalent(vcdPath, outputPath(*this, *dut, "wave.fst")))
                throw std::runtime_error("$dumpfile conflicts with FST output: " + vcdPath);
        }
        vcd.open(vcdPath);
        if (!vcd) throw std::runtime_error("cannot open VCD file " + vcdPath);
        vcd.exceptions(std::ios::badbit | std::ios::failbit);
        std::ranges::sort(vcdModels, {}, &BoundModel::path);
        writeHeader(vcd, vcdModels, precisionFs);
    }
    vcd << '#' << now << '\n';
    if (first) vcd << "$dumpvars\n";
    size_t id = 0;
    for (auto* dut : vcdModels) {
        for (size_t index = 0; index < dut->api->size; ++index, ++id) {
            auto width = dut->api->ports[index].width;
            auto offset = dut->wordOffsets.empty() ? index : dut->wordOffsets[index];
            std::string bits(width, '0');
            for (unsigned bit = 0; bit < width; ++bit) {
                auto word = offset + bit / 64;
                auto mask = uint64_t{1} << (bit % 64);
                bool unknown = !dut->masks.empty() && (dut->masks[word] & mask);
                bits[width - bit - 1] = (unknown ? "zx" : "01")[bool(dut->values[word] & mask)];
            }
            if (first) vcdPrevious.emplace_back();
            if (bits == vcdPrevious[id]) continue;
            if (width == 1) vcd << bits;
            else vcd << 'b' << bits << ' ';
            vcd << 'p' << id << '\n';
            vcdPrevious[id] = std::move(bits);
        }
    }
    if (first) vcd << "$end\n";
}

void Runtime::finishDebug() {
    if (vcd.is_open()) vcd.close();
    bool coverage = false;
    for (auto& dut : bound) {
        if (!dut.debug || !dut.debug->coverage) continue;
        auto path = outputPath(*this, dut, "coverage.dat");
        dut.debug->coverage(dut.instance.get(), path.c_str());
        coverage = true;
    }
    reportCoverage(coverage);
}
}
