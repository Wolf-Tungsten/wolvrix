#include "state-transfer.hpp"

#include <algorithm>
#include <bit>
#include <map>
#include <stdexcept>

namespace wolvrix::lib::transform::emit::skeleton_detail {
namespace {
using Code = std::vector<ModelStatement>;
using std::to_string;

ModelFunction& function(Skeleton& model, std::string result, std::string name, Code body, std::size_t group) {
    auto& fn = model.functions.emplace_back();
    fn.name = std::move(name);
    fn.result = std::move(result);
    fn.statements = std::move(body);
    fn.cacheGroup = group;
    return fn;
}

std::string mask(uint64_t bits) { return to_string(bits) + "ULL"; }

struct Interests {
    struct Word {
        uint64_t mask = 0;
        std::vector<uint32_t> rows;
    };
    std::map<std::pair<uint32_t, uint32_t>, Word> words;
    std::vector<uint32_t> targets;
    uint64_t senders = 0;

    void add(uint32_t sender, uint32_t index, const std::map<uint32_t, unsigned>& bytes) {
        if (bytes.empty()) return;
        senders |= uint64_t{1} << sender;
        auto& word = words[{sender, index / 64}];
        word.mask |= uint64_t{1} << (index % 64);
        word.rows.push_back(targets.size());
        for (auto [offset, bits] : bytes) {
            if (offset >= (1u << 23)) throw std::length_error("State reader offset exceeds packed index");
            targets.push_back(0x80000000u | (offset << 8) | bits);
        }
        targets.back() &= 0x7fffffffu;
    }

    std::string pull(bool remote) const {
        if (words.empty()) return remote ? "return false;" : "";
        std::string pages, entries, rows, data, offsets;
        uint32_t next = 0, pageCount = 0;
        std::size_t start = 0, base = 0;
        for (auto it = words.begin(); it != words.end();) {
            auto [sender, first] = it->first;
            while (next <= sender) {
                offsets += to_string(pageCount) + ",";
                ++next;
            }
            ++pageCount;
            uint64_t summary = 0;
            const auto page = first / 64;
            auto w = page * 64;
            const auto offset = start;
            while (it != words.end() && it->first.first == sender && it->first.second / 64 == page) {
                while (w < it->first.second) {
                    entries += "{},";
                    ++w;
                    ++start;
                }
                const auto& word = it->second;
                summary |= uint64_t{1} << (w % 64);
                entries += "{" + mask(word.mask) + "," + to_string(base) + "},";
                for (auto row : word.rows) rows += to_string(row) + ",";
                base += word.rows.size();
                ++w;
                ++start;
                ++it;
            }
            pages += "{" + mask(summary) + "," + to_string(sender) + "," + to_string(page) +
                     "," + to_string(offset) + "},";
        }
        for (auto target : targets) data += to_string(target) + "U,";
        std::string code;
        if (remote) code = "auto m = active_senders & " + mask(senders) + ";\nif (!m) return false;\n"
                           "static constexpr std::uint32_t begin[] = {" + offsets + to_string(pageCount) + "};\n";
        code += "static constexpr grh_runtime::InterestPage pages[] = {" + pages + "};\n"
               "static constexpr grh_runtime::InterestWord words[] = {" + entries + "};\n"
               "static constexpr std::uint32_t rows[] = {" + rows + "};\n"
               "static constexpr std::uint32_t targets[] = {" + data + "};\n";
        if (!remote) return code +
            "grh_runtime::pullState(exported_changed_.data(), active_.bytes.data(), pages, words, rows, targets);";
        return code + "bool changed = false;\n"
            "for (; m; m &= m - 1) {\n"
            "    const auto s = std::countr_zero(m);\n"
            "    changed |= grh_runtime::pullState(exported_changed_.data(), active_.bytes.data(), "
            "{pages + begin[s], begin[s + 1] - begin[s]}, words, rows, targets);\n"
            "}\nreturn changed;";
    }
};

void roundFields(const ActivityPlan& activity, auto visit) {
    visit("need_event_", 0);
    if (activity.eventBlockCount) visit("event_dirty_", (activity.eventBlockCount + 63) / 64);
    if (activity.incrementalOutput()) visit("need_output_", 0);
    if (activity.outputBlockCount) visit("output_dirty_", (activity.outputBlockCount + 63) / 64);
    if (activity.afterOutputBatchCount) visit("output_port_dirty_", (activity.afterOutputBatchCount + 63) / 64);
}

} // namespace

void addStateTransfers(Skeleton& model, const partition::Schedule& schedule, const Shape& shape) {
    const auto& act = shape.activity;
    const auto& transfers = *act.transfers;
    const auto count = transfers.workers.size();
    model.privateMembers.push_back("static constexpr std::size_t SliceCount = " + to_string(count) + ";");
    if (model.cacheGroups > 1) {
        std::string traffic;
        for (auto bits : schedule.stateCut->traffic) traffic += mask(bits) + ",";
        model.privateMembers.emplace_back("static constexpr std::uint64_t slice_traffic_[] = {" + traffic + "};");
    }
    std::size_t words = 1;
    for (const auto& worker : transfers.workers)
        words = std::max(words, (worker.states.size() + 63) / 64);
    model.privateMembers.push_back(
        "struct alignas(64) ChangeBank {\n"
        "    std::array<std::uint64_t, " + to_string((words + 63) / 64) + "> summary{};\n"
        "    std::array<std::uint64_t, " + to_string(words) + "> changed{};\n"
        "};\nstd::array<ChangeBank, SliceCount> exported_changed_{};");
    auto& init = std::ranges::find(model.functions, "init", &ModelFunction::name)->statements;
    init.emplace_back("exported_changed_.fill({});");
    for (std::size_t a = 0; a < count; ++a) {
        const auto dirty = "dirty_words_" + to_string(a);
        const auto n = (transfers.workers[a].states.size() + 63) / 64;
        model.privateMembers.push_back("alignas(64) std::array<std::uint64_t, " + to_string(n) + "> " + dirty + "{};");
        init.emplace_back(dirty + ".fill(0);");
    }
    std::vector<Interests> receivers(count);
    for (std::size_t a = 0; a < count; ++a) {
        const auto id = to_string(a);
        const auto& worker = transfers.workers[a];
        const auto& states = worker.states;
        const auto n = (states.size() + 63) / 64;
        const auto dirty = "dirty_words_" + id;
        std::vector<uint64_t> continuation(n);
        Interests local;
        std::map<std::size_t, std::string> side;
        for (std::size_t j = 0; j < states.size(); ++j) {
            const auto index = states[j];
            const auto& row = schedule.states[index];
            std::map<uint32_t, std::map<uint32_t, unsigned>> destinations;
            const auto wake = [&](auto node) {
                const auto lane = schedule.stateCut->lane[node];
                const auto slot = act.slots[node];
                const auto byte = act.taskBytes[act.byteIndex(slot)].offset;
                destinations[lane][byte] |= 1u << (slot % 8);
                if (schedule.nodes[node].snEvent->kind == partition::EventKind::Top)
                    continuation[j/64] |= uint64_t{1} << (j%64);
            };
            for (auto node : row.readers)
                if (!act.stickyEnable.contains(node)) wake(node);
            if (row.writers.size() > 1)
                for (auto node : row.writers) wake(node);
            for (auto& [lane, bytes] : destinations)
                (lane == a ? local : receivers[lane]).add(a, j, bytes);
            std::string notify;
            if (act.states[index].eventResample) notify += "need_event_ = true;\n";
            const auto mark = [&](const auto& map, const std::string& field) {
                if (auto it = map.find(index); it != map.end())
                    for (auto block : it->second)
                        notify += field + "[" + to_string(block/64) + "] |= " + mask(uint64_t{1} << (block%64)) + ";\n";
            };
            mark(act.eventStateBlocks, "event_dirty_");
            if (act.outputStateBlocks.contains(index)) notify += "need_output_ = true;\n";
            mark(act.outputStateBlocks, "output_dirty_");
            if (!notify.empty()) side[j] = std::move(notify);
        }
        Code code{"bool again = false;"};
        if (n) {
            code.emplace_back("auto& bank = exported_changed_[" + id + "];");
            code.emplace_back(
                "for (std::size_t p = 0; p < bank.summary.size(); ++p)\n"
                "    for (auto sm = std::exchange(bank.summary[p], 0); sm; sm &= sm - 1)\n"
                "        bank.changed[p * 64 + std::countr_zero(sm)] = 0;");
            std::string masks, specials;
            std::vector<uint64_t> extra(n);
            std::map<std::pair<std::size_t, std::string>, uint64_t> effects;
            for (const auto& [j, body] : side) {
                const auto bit = uint64_t{1} << (j % 64);
                extra[j / 64] |= bit;
                effects[{j / 64, body}] |= bit;
            }
            for (std::size_t w = 0; w < n; ++w) {
                masks += mask(continuation[w]) + ",";
                specials += mask(extra[w]) + ",";
            }
            code.emplace_back("static constexpr std::uint64_t top[] = {" + masks + "};");
            if (!side.empty()) {
                Code notify;
                for (const auto& [key, bits] : effects)
                    notify.emplace_back("if (w == " + to_string(key.first) + " && (changed & " + mask(bits) +
                                        ")) {\n" + key.second + "}");
                function(model, "[[gnu::noinline]] void", "p_notify_" + id, std::move(notify), a+1).parameters =
                    "std::size_t w, std::uint64_t changed";
                code.emplace_back("static constexpr std::uint64_t extra[] = {" + specials + "};");
            }
            code.emplace_back("const auto publish = [&](std::size_t w, std::uint64_t changed) {");
            code.emplace_back("    bank.changed[w] |= changed;");
            code.emplace_back("    bank.summary[w / 64] |= UINT64_C(1) << (w % 64);");
            code.emplace_back("    again |= (top[w] & changed) != 0;");
            if (!side.empty())
                code.emplace_back("    if (extra[w] & changed) p_notify_" + id + "(w, changed);");
            code.emplace_back("};");
            std::size_t arrayBegin = 0;
            for (const auto& run : worker.scalars) {
                code.emplace_back("grh_runtime::commitScalarRun(" + run.state + ".data(), " + run.pending +
                                  ".data(), " + dirty + ".data(), " + to_string(run.begin) + ", " +
                                  to_string(run.count) + ", publish);");
                arrayBegin += run.count;
            }
            // A scalar run can share its final dirty word with the first
            // arrays. Its own bits have already been consumed above.
            for (auto j = arrayBegin; j < states.size();) {
                const auto w = j / 64;
                const auto end = std::min(states.size(), (w + 1) * 64);
                const auto chunk = "p_arrays_" + id + "_" + to_string(w);
                Code body{"std::uint64_t changed = 0;", "for (; bits; bits &= bits - 1) {",
                          "bool grh_changed = false;", "switch (std::countr_zero(bits)) {"};
                for (; j < end; ++j) {
                    const auto& entry = transfers.entries[states[j]];
                    body.emplace_back("case " + to_string(j % 64) + ": {");
                    if (entry.commit.size() == 1) body.emplace_back(entry.commit.front());
                    else for (std::size_t k = 0; k < entry.commit.size(); ++k) {
                        const auto part = chunk + "_" + to_string(j) + "_" + to_string(k);
                        function(model, "[[gnu::noinline]] bool", part,
                                 {"bool grh_changed = false;", entry.commit[k], "return grh_changed;"}, a+1);
                        body.emplace_back("grh_changed |= " + part + "();");
                    }
                    body.emplace_back("break;\n}");
                }
                body.emplace_back("}\nif (grh_changed) changed |= bits & -bits;\n}\nreturn changed;");
                function(model, "[[gnu::noinline]] std::uint64_t", chunk, std::move(body), a+1).parameters =
                    "std::uint64_t bits";
                const auto word = dirty + "[" + to_string(w) + "]";
                code.emplace_back("if (" + word + ") {\n"
                                  "    if (auto changed = " + chunk + "(std::exchange(" + word + ", 0)))\n"
                                  "        publish(" + to_string(w) + ", changed);\n}");
            }
            code.emplace_back("if (std::ranges::any_of(bank.summary, [](auto sm) { return sm != 0; })) {");
            code.emplace_back("    active_senders |= UINT64_C(1) << " + id + ";");
            if (!local.words.empty()) code.emplace_back(local.pull(false));
            code.emplace_back("}");
        }
        code.emplace_back("return again;");
        function(model, "bool", "p_commit_" + id, std::move(code), a+1).parameters =
            "std::uint64_t& active_senders";
    }
    Code inlinePull;
    for (std::size_t a = 0; a < count; ++a) {
        function(model, "bool", "p_pull_" + to_string(a), {receivers[a].pull(true)}, a+1).parameters =
            "std::uint64_t active_senders";
        if (receivers[a].senders)
            inlinePull.emplace_back("if (active_senders & " + mask(receivers[a].senders) +
                                    ") p_pull_" + to_string(a) + "(active_senders);");
    }
    function(model, "void", "p_pull_inline", std::move(inlinePull), 0).parameters = "std::uint64_t active_senders";
}

void localizeRoundFlags(Skeleton& model, const Shape& shape) {
    std::string fields = "struct alignas(64) RoundFlags {\n";
    Code join{"for (; slices; slices &= slices - 1) {",
              "auto& flags = round_flags_[std::countr_zero(slices)];"};
    roundFields(shape.activity, [&](std::string name, unsigned words) {
        if (words) {
            fields += "std::array<std::uint64_t, " + to_string(words) + "> " + name + "{};\n";
            join.emplace_back("for (std::size_t i = 0; i < " + to_string(words) + "; ++i) " +
                              name + "[i] |= std::exchange(flags." + name + "[i], 0);");
        } else {
            fields += "bool " + name + "{};\n";
            join.emplace_back(name + " |= std::exchange(flags." + name + ", false);");
        }
    });
    model.privateMembers.push_back(fields + "};\nstd::array<RoundFlags, SliceCount> round_flags_{};");
    join.emplace_back("}");
    function(model, "void", "join_round_flags", std::move(join), 0).parameters = "std::uint64_t slices";
    // Until slice-local bindings are resolved, cacheGroup holds the
    // one-based slice id, including for shared and outlined helpers.
    const auto count = shape.activity.transfers->workers.size();
    for (auto& fn : model.functions) {
        if (!fn.cacheGroup) continue;
        std::string bindings;
        roundFields(shape.activity, [&](std::string name, unsigned) {
            if (std::ranges::any_of(fn.statements, [&](const auto& line) { return line.code.find(name) != std::string::npos; }))
                bindings += "[[maybe_unused]] auto& " + name + " = round_flags_[" + to_string(fn.cacheGroup - 1) + "]." + name + ";\n";
        });
        if (!bindings.empty()) fn.statements.insert(fn.statements.begin(), std::move(bindings));
        fn.cacheGroup = model.cacheGroups == 1 ? 0 : 1 + (fn.cacheGroup - 1) * model.cacheGroups / count;
    }
}
} // namespace wolvrix::lib::transform::emit::skeleton_detail
