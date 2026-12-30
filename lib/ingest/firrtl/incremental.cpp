#include "incremental.hpp"
#include "internal.hpp"
#include "../../core/checkpoint-input.hpp"

#include <algorithm>
#include <fstream>
#include <iomanip>
#include <iostream>

namespace wolvrix::lib::ingest::detail {

namespace {
std::string circuitContext(const firrtl::Source& source) {
    std::string context;
    const auto text = source.text();
    const auto annotations = source.annotations();
    uint64_t cursor = 0;
    if (!annotations.empty()) {
        const auto start = annotations.data() - text.data();
        context.append(text.substr(0, start));
        cursor = start + annotations.size();
    }
    for (const auto& module : source.modules()) {
        const auto start = module.range.begin - module.indentation;
        if (start > cursor) context.append(text.substr(cursor, start - cursor));
        cursor = module.range.end;
    }
    context.append(text.substr(cursor));
    return context;
}
}

void InterfaceCache::initialize(const firrtl::Source& source) {
    const auto& implementation = firrtl::detail::Access::get(source);
    if (!implementation.choiceDomains.empty() || !implementation.wiring.empty()) return;
    const auto modules = source.modules();
    verified.resize(modules.size());
    graphs.open(directory / "previous.pack", modules.size());
    std::ifstream index(directory / "previous.idx");
    core::detail::CheckpointInput backup(directory / "previous.fir");
    const auto previous = backup.bytes();
    std::size_t count;
    std::string format, context;
    if (previous.empty() || !(index >> format >> count >> std::quoted(context)) ||
        format != "FIR3" || context != circuitContext(source)) return;

    std::vector<std::optional<Record>> candidates(modules.size());
    std::vector<bool> headers(modules.size());
    for (std::size_t old = 0; old < count; ++old) {
        std::string name;
        uint64_t offset, headerSize, bodySize;
        int64_t targets;
        if (!(index >> std::quoted(name) >> offset >> headerSize >> bodySize >> targets) || targets < -1) return;
        const auto found = implementation.moduleNames.find(name);
        const auto slot = found == implementation.moduleNames.end() ? modules.size() : found->second;
        Record* candidate = nullptr;
        if (slot < modules.size()) {
            const auto& module = modules[slot];
            const auto start = module.range.begin - module.indentation;
            const auto split = std::min(module.body.begin, module.range.end);
            headers[slot] = headerSize == split - start && offset <= previous.size() &&
                            previous.substr(offset, headerSize) == source.text().substr(start, headerSize);
            if (headers[slot] && targets >= 0 && bodySize == module.range.end - split &&
                previous.substr(offset + headerSize, bodySize) == source.text().substr(split, bodySize)) {
                candidate = &candidates[slot].emplace();
                candidate->previousSlot = old;
            }
        }
        for (int64_t target = 0; target < targets; ++target) {
            std::string dependency;
            if (!(index >> std::quoted(dependency))) return;
            if (candidate) candidate->dependencies.push_back(std::move(dependency));
        }
        std::size_t resetCount;
        if (!(index >> resetCount)) return;
        for (std::size_t position = 0; position < resetCount; ++position) {
            Reset reset;
            auto& range = reset.range;
            if (!(index >> reset.group >> reset.flags >> range.begin >> range.end >> range.line >>
                  range.column >> std::quoted(reset.target))) return;
            for (auto* path : {&reset.path, &reset.fields}) {
                std::size_t length;
                if (!(index >> length)) return;
                for (std::size_t part = 0; part < length; ++part) {
                    if (!(index >> std::quoted(path->emplace_back()))) return;
                }
            }
            if (candidate) {
                const auto& base = modules[slot].range;
                range.begin += base.begin;
                range.end += base.begin;
                range.line += base.line;
                candidate->resets.push_back(std::move(reset));
            }
        }
        std::size_t steps, widthCount;
        if (!(index >> steps)) return;
        for (std::size_t step = 0; step < steps; ++step) {
            if (!(index >> widthCount)) return;
            WidthStep widths;
            for (auto* values : {&widths.inputs, &widths.outputs}) {
                for (std::size_t i = 0; i < widthCount; ++i)
                    if (!(index >> values->emplace_back())) return;
            }
            if (candidate) candidate->widths.push_back(std::move(widths));
        }
    }
    std::size_t hits = 0;
    uint64_t bytes = 0;
    for (std::size_t slot = 0; slot < candidates.size(); ++slot) {
        auto& record = candidates[slot];
        if (!record) continue;
        if (!std::ranges::all_of(record->dependencies, [&](const std::string& name) {
                const auto child = implementation.moduleNames.find(name);
                return child != implementation.moduleNames.end() && headers[child->second];
            })) {
            record.reset();
            continue;
        }
        ++hits;
        bytes += modules[slot].range.end - modules[slot].range.begin;
    }
    reused = std::move(candidates);
    bulkRestore = bytes > source.text().size() / 2;
    std::cerr << "grhsim: reused " << hits << "/" << modules.size() << " FIRRTL module interfaces (" << bytes << " bytes)\n";
}

void InterfaceCache::save(const firrtl::Source& source) {
    if (verified.empty()) return;
    std::ofstream index;
    index.exceptions(std::ios::failbit | std::ios::badbit);
    index.open(directory / "interfaces.idx");
    index << "FIR3 " << verified.size() << ' ' << std::quoted(circuitContext(source)) << '\n';
    for (std::size_t slot = 0; slot < verified.size(); ++slot) {
        const auto& module = source.modules()[slot];
        const auto& record = !verified[slot] && !reused.empty() ? reused[slot] : verified[slot];
        const auto start = module.range.begin - module.indentation;
        const auto split = std::min(module.body.begin, module.range.end);
        index << std::quoted(module.name) << ' ' << start << ' ' << split - start << ' ' << module.range.end - split << ' ';
        if (record) {
            index << record->dependencies.size();
            for (const auto& target : record->dependencies) index << ' ' << std::quoted(target);
            index << ' ' << record->resets.size();
            for (const auto& reset : record->resets) {
                const auto& range = reset.range;
                index << ' ' << reset.group << ' ' << reset.flags << ' ' << range.begin - module.range.begin
                      << ' ' << range.end - module.range.begin << ' ' << range.line - module.range.line
                      << ' ' << range.column << ' ' << std::quoted(reset.target);
                for (const auto& path : {&reset.path, &reset.fields}) {
                    index << ' ' << path->size();
                    for (const auto& part : *path) index << ' ' << std::quoted(part);
                }
            }
            index << ' ' << record->widths.size();
            for (const auto& step : record->widths) {
                index << ' ' << step.inputs.size();
                for (const auto width : step.inputs) index << ' ' << width;
                for (const auto width : step.outputs) index << ' ' << width;
            }
        } else index << "-1 0 0";
        index << '\n';
    }
    index.close();
    graphs.save(directory / "modules.pack");
}

}
