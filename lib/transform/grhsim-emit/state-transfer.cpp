#include "core/generation_options.hpp"
#include "state-transfer.hpp"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <stdexcept>
#include <string_view>
#include <unordered_map>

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

enum class PullRingMode { Lane, Pair, Quad, Ccd, None };

PullRingMode resolvePullRingMode() {
    const char* raw = core::generationOption("pull-ring");
    if (!raw || !*raw) return PullRingMode::Lane;
    const std::string_view sv(raw);
    if (sv == "pair") return PullRingMode::Pair;
    if (sv == "quad") return PullRingMode::Quad;
    if (sv == "ccd") return PullRingMode::Ccd;
    if (sv == "none" || sv == "0") return PullRingMode::None;
    return PullRingMode::Lane;
}

bool pullFastListEnabled() {
    return core::generationFlag("pull-fast-list", true);
}

unsigned resolvePullPrefetchDist() {
    return static_cast<unsigned>(core::generationSize("pull-pref-dist", 8));
}

bool pullDeferHiEnabled() {
    return core::generationFlag("pull-defer-hi", true);
}

bool shadowDeltaBankEnabled() {
    return core::generationFlag("shadow-delta-bank");
}

std::size_t resolvePullClCapPct() {
    return core::generationSize("pull-cl-cap-pct", 120);
}

// P8D-1 Compact Interest Tables:
//   - Rank-indexed nonempty InterestWord entries (zero empty padding words).
//   - Inline single-target rows directly in rows[] (bit 31 == 0 => (offset << 8) | bits).
//   - Multi-target rows spill to deduplicated targets[] (bit 31 == 1 => spill index).
//   - Uniform-target words (all active bits in the word share the identical target/spill)
//     populate InterestWord::uniform (using the free 4-byte tail padding of InterestWord),
//     skipping rows[] & popcount entirely in pullState!
using SenderBits = std::array<uint64_t, 4>;
inline bool anySender(const SenderBits& s) { return (s[0] | s[1] | s[2] | s[3]) != 0ULL; }
inline SenderBits orSenders(const SenderBits& a, const SenderBits& b) {
    return {a[0] | b[0], a[1] | b[1], a[2] | b[2], a[3] | b[3]};
}
inline void setSender(SenderBits& s, uint32_t idx) { s[idx >> 6] |= (uint64_t{1} << (idx & 63U)); }
inline std::string senderMaskExpr(const SenderBits& s, std::size_t sliceCount) {
    if (sliceCount <= 64) return mask(s[0]);
    const std::size_t numWords = (sliceCount + 63U) / 64U;
    std::string out = "grh_runtime::SenderMask{{";
    for (std::size_t i = 0; i < numWords; ++i) {
        if (i) out += ",";
        out += mask(s[i]);
    }
    out += "}}";
    return out;
}

struct Interests {
    struct Word {
        uint64_t mask = 0;
        std::map<uint32_t, uint32_t> bitEntries; // bit index in [0..63] -> encoded row entry
    };
    std::map<std::pair<uint32_t, uint32_t>, Word> words;
    std::vector<uint32_t> targets;
    std::map<std::vector<uint32_t>, uint32_t> multiTargetIndex;
    SenderBits senders{};

    void add(uint32_t sender, uint32_t index, const std::map<uint32_t, unsigned>& bytes) {
        if (bytes.empty()) return;
        setSender(senders, sender);
        uint32_t entry = 0;
        if (bytes.size() == 1) {
            const auto [offset, bits] = *bytes.begin();
            if (offset >= (1u << 23)) throw std::length_error("State reader offset exceeds packed index");
            if (bits == 0 || bits > 255u) throw std::logic_error("State reader wake bits out of range");
            // Bit 31 == 0 => inline single target (always >= 1 since bits >= 1).
            entry = (offset << 8) | bits;
        } else {
            std::vector<uint32_t> packed;
            packed.reserve(bytes.size());
            for (auto [offset, bits] : bytes) {
                if (offset >= (1u << 23)) throw std::length_error("State reader offset exceeds packed index");
                if (bits == 0 || bits > 255u) throw std::logic_error("State reader wake bits out of range");
                packed.push_back(0x80000000u | (offset << 8) | bits);
            }
            packed.back() &= 0x7fffffffu;
            auto [it, inserted] = multiTargetIndex.try_emplace(packed, static_cast<uint32_t>(targets.size()));
            if (inserted) {
                if (targets.size() >= (1u << 31))
                    throw std::length_error("State reader spill target table exceeds 31-bit index");
                targets.insert(targets.end(), packed.begin(), packed.end());
            }
            // Bit 31 == 1 => spill index into targets[].
            entry = 0x80000000u | it->second;
        }
        auto& word = words[{sender, index / 64}];
        const uint32_t bit = index % 64;
        word.mask |= uint64_t{1} << bit;
        word.bitEntries[bit] = entry;
    }

    std::string pull(bool remote, uint32_t ringShift = 0, bool useSummary1FastPath = false,
                     unsigned fastListDist = 0U, bool fastListDeferHi = true, std::size_t sliceCount = 64) const {
        const bool wide = sliceCount > 64;
        if (words.empty()) return remote ? "return false;" : "";
        std::string pages, entries, rows, data, offsets;
        uint32_t next = 0, pageCount = 0;
        std::size_t emittedWords = 0, emittedRows = 0;
        for (auto it = words.begin(); it != words.end();) {
            auto [sender, first] = it->first;
            while (next <= sender) {
                offsets += to_string(pageCount) + ",";
                ++next;
            }
            ++pageCount;
            uint64_t summary = 0;
            const auto page = first / 64;
            const auto pageWordBegin = emittedWords;
            while (it != words.end() && it->first.first == sender && it->first.second / 64 == page) {
                const auto w = it->first.second;
                const auto& word = it->second;
                summary |= uint64_t{1} << (w % 64);
                const uint32_t firstEntry = word.bitEntries.begin()->second;
                bool isUniform = true;
                for (const auto& [b, e] : word.bitEntries) {
                    (void)b;
                    if (e != firstEntry) {
                        isUniform = false;
                        break;
                    }
                }
                if (isUniform) {
                    entries += "{" + mask(word.mask) + ",0U," + to_string(firstEntry) + "U},";
                } else {
                    entries += "{" + mask(word.mask) + "," + to_string(emittedRows) + "U,0U},";
                    for (const auto& [b, e] : word.bitEntries) {
                        (void)b;
                        rows += to_string(e) + "U,";
                    }
                    emittedRows += word.bitEntries.size();
                }
                ++emittedWords;
                ++it;
            }
            pages += "{" + mask(summary) + "," + to_string(sender) + "U," + to_string(page) +
                     "U," + to_string(pageWordBegin) + "U},";
        }
        if (rows.empty()) rows = "0U,";
        if (targets.empty()) data = "0U,";
        else for (auto target : targets) data += to_string(target) + "U,";
        std::string code;
        if (remote) code = "auto m = active_senders & " + senderMaskExpr(senders, sliceCount) + ";\nif (!m) return false;\n"
                           "static constexpr std::uint32_t begin[] = {" + offsets + to_string(pageCount) + "};\n";
        code += "static constexpr grh_runtime::InterestPage pages[] = {" + pages + "};\n"
               "static constexpr grh_runtime::InterestWord words[] = {" + entries + "};\n"
               "static constexpr std::uint32_t rows[] = {" + rows + "};\n"
               "static constexpr std::uint32_t targets[] = {" + data + "};\n";
        if (!remote) return code +
            "grh_runtime::pullState(exported_changed_.data(), active_.bytes.data(), pages, words, rows, targets);";
        const auto sh = wide ? (ringShift & 255U) : (ringShift & 63U);
        const auto shStr = to_string(sh) + "U";
        if (fastListDist > 0U && !useSummary1FastPath) {
            return code + "return grh_runtime::pullStateFast<" + to_string(fastListDist) + "U, " +
                   (fastListDeferHi ? "true" : "false") +
                   ">(exported_changed_.data(), active_.bytes.data(), m, " + shStr +
                   ", begin, pages, words, rows, targets);";
        }
        if (wide) {
            return code +
                "std::uint8_t grh_list[SliceCount];\n"
                "const unsigned grh_n = grh_runtime::expandSenderMask(m, " + shStr + ", grh_list);\n"
                "bool changed = false;\n"
                "for (unsigned i = 0; i < grh_n; ++i) {\n"
                "    if (i + 2U < grh_n) {\n"
                "        const unsigned s2 = grh_list[i + 2U];\n"
                "        __builtin_prefetch(&exported_changed_[s2], 0, 1);\n"
                "        __builtin_prefetch(pages + begin[s2], 0, 1);\n"
                "    }\n"
                "    const unsigned s = grh_list[i];\n"
                "    changed |= grh_runtime::pullState(exported_changed_.data(), active_.bytes.data(), "
                "{pages + begin[s], begin[s + 1] - begin[s]}, words, rows, targets);\n"
                "}\nreturn changed;";
        }
        std::string out = code + "bool changed = false;\n";
        // P8D-8: Zero-barrier packed 512B L1D-resident summary directory fast path (summaryPages == 1).
        // Stage 1 filters active_senders against grh_summaries[s] & pages[begin[s]].mask in L1D,
        // eliminating 60-80% of wasted remote ChangeBank reads & prefetches.
        // Stage 2 pulls ONLY hit senders and prefetches the EXACT first matching changed[w] cache line!
        if (useSummary1FastPath) {
            out += "if (__builtin_expect(grh_summaries != nullptr, 1)) {\n"
                   "    std::uint64_t hit = 0;\n"
                   "    for (auto fm = m; fm; fm &= fm - 1) {\n"
                   "        const auto s = static_cast<unsigned>(std::countr_zero(fm));\n"
                   "        if (grh_summaries[s] & pages[begin[s]].mask) hit |= (UINT64_C(1) << s);\n"
                   "    }\n"
                   "    if (!hit) return false;\n";
            if (sh == 0U) {
                out += "    if (const auto m1 = hit & (hit - 1)) {\n"
                       "        const auto s1 = static_cast<unsigned>(std::countr_zero(m1));\n"
                       "        const auto wm1 = grh_summaries[s1] & pages[begin[s1]].mask;\n"
                       "        __builtin_prefetch(&exported_changed_[s1].changed[std::countr_zero(wm1)], 0, 1);\n"
                       "    }\n"
                       "    for (; hit; hit &= hit - 1) {\n"
                       "        const auto s = static_cast<unsigned>(std::countr_zero(hit));\n"
                       "        if (auto next = hit & (hit - 1)) {\n"
                       "            if ((next &= next - 1)) {\n"
                       "                const auto s2 = static_cast<unsigned>(std::countr_zero(next));\n"
                       "                const auto wm2 = grh_summaries[s2] & pages[begin[s2]].mask;\n"
                       "                __builtin_prefetch(&exported_changed_[s2].changed[std::countr_zero(wm2)], 0, 1);\n"
                       "            }\n"
                       "        }\n"
                       "        const auto& pg = pages[begin[s]];\n"
                       "        changed |= grh_runtime::pullStateSummary1(\n"
                       "            exported_changed_[s].changed.data(), active_.bytes.data(),\n"
                       "            grh_summaries[s] & pg.mask, pg.mask, pg.first, words, rows, targets);\n"
                       "    }\n"
                       "    return changed;\n"
                       "}\n";
            } else {
                out += "    auto rm = std::rotr(hit, " + shStr + ");\n"
                       "    if (const auto m1 = rm & (rm - 1)) {\n"
                       "        const auto s1 = (static_cast<unsigned>(std::countr_zero(m1)) + " + shStr + ") & 63U;\n"
                       "        const auto wm1 = grh_summaries[s1] & pages[begin[s1]].mask;\n"
                       "        __builtin_prefetch(&exported_changed_[s1].changed[std::countr_zero(wm1)], 0, 1);\n"
                       "    }\n"
                       "    for (; rm; rm &= rm - 1) {\n"
                       "        const auto s = (static_cast<unsigned>(std::countr_zero(rm)) + " + shStr + ") & 63U;\n"
                       "        if (auto next = rm & (rm - 1)) {\n"
                       "            if ((next &= next - 1)) {\n"
                       "                const auto s2 = (static_cast<unsigned>(std::countr_zero(next)) + " + shStr + ") & 63U;\n"
                       "                const auto wm2 = grh_summaries[s2] & pages[begin[s2]].mask;\n"
                       "                __builtin_prefetch(&exported_changed_[s2].changed[std::countr_zero(wm2)], 0, 1);\n"
                       "            }\n"
                       "        }\n"
                       "        const auto& pg = pages[begin[s]];\n"
                       "        changed |= grh_runtime::pullStateSummary1(\n"
                       "            exported_changed_[s].changed.data(), active_.bytes.data(),\n"
                       "            grh_summaries[s] & pg.mask, pg.mask, pg.first, words, rows, targets);\n"
                       "    }\n"
                       "    return changed;\n"
                       "}\n";
            }
        }
        if (sh == 0U) {
            return out +
                "if (const auto m1 = m & (m - 1)) {\n"
                "    const auto s1 = std::countr_zero(m1);\n"
                "    __builtin_prefetch(&exported_changed_[s1], 0, 1);\n"
                "    __builtin_prefetch(pages + begin[s1], 0, 1);\n"
                "}\n"
                "for (; m; m &= m - 1) {\n"
                "    const auto s = std::countr_zero(m);\n"
                "    if (auto next = m & (m - 1)) {\n"
                "        if ((next &= next - 1)) {\n"
                "            const auto s2 = std::countr_zero(next);\n"
                "            __builtin_prefetch(&exported_changed_[s2], 0, 1);\n"
                "            __builtin_prefetch(pages + begin[s2], 0, 1);\n"
                "        }\n"
                "    }\n"
                "    changed |= grh_runtime::pullState(exported_changed_.data(), active_.bytes.data(), "
                "{pages + begin[s], begin[s + 1] - begin[s]}, words, rows, targets);\n"
                "}\nreturn changed;";
        }
        return out +
            "auto rm = std::rotr(m, " + shStr + ");\n"
            "if (const auto m1 = rm & (rm - 1)) {\n"
            "    const auto s1 = (static_cast<unsigned>(std::countr_zero(m1)) + " + shStr + ") & 63U;\n"
            "    __builtin_prefetch(&exported_changed_[s1], 0, 1);\n"
            "    __builtin_prefetch(pages + begin[s1], 0, 1);\n"
            "}\n"
            "for (; rm; rm &= rm - 1) {\n"
            "    const auto s = (static_cast<unsigned>(std::countr_zero(rm)) + " + shStr + ") & 63U;\n"
            "    if (auto next = rm & (rm - 1)) {\n"
            "        if ((next &= next - 1)) {\n"
            "            const auto s2 = (static_cast<unsigned>(std::countr_zero(next)) + " + shStr + ") & 63U;\n"
            "            __builtin_prefetch(&exported_changed_[s2], 0, 1);\n"
            "            __builtin_prefetch(pages + begin[s2], 0, 1);\n"
            "        }\n"
            "    }\n"
            "    changed |= grh_runtime::pullState(exported_changed_.data(), active_.bytes.data(), "
            "{pages + begin[s], begin[s + 1] - begin[s]}, words, rows, targets);\n"
            "}\nreturn changed;";
    }

    // Emit wake tables padded to sliceCount+1 for fused wake+shadow pull (P11D-1).
    void emitFusedTables(std::size_t sliceCount, std::string& out) const {
        std::string pages, entries, rows, data, offsets;
        uint32_t next = 0, pageCount = 0;
        std::size_t emittedWords = 0, emittedRows = 0;
        for (auto it = words.begin(); it != words.end();) {
            auto [sender, first] = it->first;
            while (next <= sender) {
                offsets += to_string(pageCount) + ",";
                ++next;
            }
            ++pageCount;
            uint64_t summary = 0;
            const auto page = first / 64;
            const auto pageWordBegin = emittedWords;
            while (it != words.end() && it->first.first == sender && it->first.second / 64 == page) {
                const auto w = it->first.second;
                const auto& word = it->second;
                summary |= uint64_t{1} << (w % 64);
                const uint32_t firstEntry = word.bitEntries.begin()->second;
                bool isUniform = true;
                for (const auto& [b, e] : word.bitEntries) {
                    (void)b;
                    if (e != firstEntry) {
                        isUniform = false;
                        break;
                    }
                }
                if (isUniform) {
                    entries += "{" + mask(word.mask) + ",0U," + to_string(firstEntry) + "U},";
                } else {
                    entries += "{" + mask(word.mask) + "," + to_string(emittedRows) + "U,0U},";
                    for (const auto& [b, e] : word.bitEntries) {
                        (void)b;
                        rows += to_string(e) + "U,";
                    }
                    emittedRows += word.bitEntries.size();
                }
                ++emittedWords;
                ++it;
            }
            pages += "{" + mask(summary) + "," + to_string(sender) + "U," + to_string(page) +
                     "U," + to_string(pageWordBegin) + "U},";
        }
        while (next <= sliceCount) {
            offsets += to_string(pageCount) + ",";
            ++next;
        }
        if (pages.empty()) pages = "{0ULL,0U,0U,0U},";
        if (entries.empty()) entries = "{0ULL,0U,0U},";
        if (rows.empty()) rows = "0U,";
        if (targets.empty()) data = "0U,";
        else for (auto target : targets) data += to_string(target) + "U,";
        out += "static constexpr std::uint32_t w_begin[] = {" + offsets + "};\n"
               "static constexpr grh_runtime::InterestPage w_pages[] = {" + pages + "};\n"
               "static constexpr grh_runtime::InterestWord w_words[] = {" + entries + "};\n"
               "static constexpr std::uint32_t w_rows[] = {" + rows + "};\n"
               "static constexpr std::uint32_t w_targets[] = {" + data + "};\n";
    }
};

struct ShadowInterests {
    struct Desc {
        uint16_t srcPool = 0;
        uint16_t dstPool = 0;
        uint32_t srcCell = 0;
        uint32_t dstCell = 0;
        uint32_t rawSrcPool = 0;
        bool rollbackAnchor = false;
    };
    struct Word {
        uint64_t mask = 0;
        std::map<uint32_t, Desc> bitDesc;
    };
    std::map<std::pair<uint32_t, uint32_t>, Word> words;
    SenderBits senders{};

    void add(uint32_t sender, uint32_t sourceBit, const Desc& desc) {
        setSender(senders, sender);
        auto& word = words[{sender, sourceBit / 64}];
        const uint32_t bit = sourceBit % 64;
        word.mask |= uint64_t{1} << bit;
        if (!word.bitDesc.try_emplace(bit, desc).second)
            throw std::logic_error("Duplicate ShadowCopy for same (writerLane, sourceLane, sourceBit)");
    }

    void emitTables(std::size_t sliceCount, std::string& out) const {
        std::string pages, cwords, descs, offsets;
        uint32_t next = 0, pageCount = 0;
        std::size_t emittedWords = 0, emittedDescs = 0;
        for (auto it = words.begin(); it != words.end();) {
            auto [sender, first] = it->first;
            while (next <= sender) {
                offsets += to_string(pageCount) + ",";
                ++next;
            }
            ++pageCount;
            uint64_t summary = 0;
            const auto page = first / 64;
            const auto pageWordBegin = emittedWords;
            while (it != words.end() && it->first.first == sender && it->first.second / 64 == page) {
                const auto w = it->first.second;
                const auto& word = it->second;
                summary |= uint64_t{1} << (w % 64);
                cwords += "{" + mask(word.mask) + "," + to_string(emittedDescs) + "U,0U},";
                for (const auto& [b, d] : word.bitDesc) {
                    (void)b;
                    descs += "{" + to_string(d.srcPool) + "U," + to_string(d.dstPool) + "U," +
                             to_string(d.srcCell) + "U," + to_string(d.dstCell) +
                             "U,static_cast<std::uint32_t>(sizeof(grh_state_" + to_string(d.rawSrcPool) + "[0]))" +
                             (d.rollbackAnchor ? " | grh_runtime::ShadowCopyDesc::kAnchorBit" : "") + "},";
                }
                emittedDescs += word.bitDesc.size();
                ++emittedWords;
                ++it;
            }
            pages += "{" + mask(summary) + "," + to_string(sender) + "U," + to_string(page) +
                     "U," + to_string(pageWordBegin) + "U},";
        }
        while (next <= sliceCount) {
            offsets += to_string(pageCount) + ",";
            ++next;
        }
        if (pages.empty()) pages = "{0ULL,0U,0U,0U},";
        if (cwords.empty()) cwords = "{0ULL,0U,0U},";
        if (descs.empty()) descs = "{0U,0U,0U,0U,0U},";
        out += "static constexpr std::uint32_t c_begin[] = {" + offsets + "};\n"
               "static constexpr grh_runtime::ShadowCopyPage c_pages[] = {" + pages + "};\n"
               "static constexpr grh_runtime::ShadowCopyWord c_words[] = {" + cwords + "};\n"
               "static constexpr grh_runtime::ShadowCopyDesc c_descs[] = {" + descs + "};\n";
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

PullClBalanceMode resolvePullClBalanceMode() {
    const char* raw = core::generationOption("pull-cl-balance");
    if (!raw || !*raw) return PullClBalanceMode::Ccd;
    const std::string_view sv(raw);
    if (sv == "0" || sv == "off") return PullClBalanceMode::Off;
    if (sv == "cap") return PullClBalanceMode::Cap;
    if (sv == "global") return PullClBalanceMode::Global;
    return PullClBalanceMode::Ccd;
}

bool pullSummaryFilterEnabled() {
    return core::generationFlag("hier-b2-summary-filter");
}

void addStateTransfers(Skeleton& model, const partition::Schedule& schedule, const Shape& shape,
                       std::unordered_map<std::uint32_t, std::uint64_t>* pullByteCcds) {
    const auto& act = shape.activity;
    const auto& transfers = *act.transfers;
    const auto count = transfers.workers.size();
    const auto& cut = *schedule.stateCut;
    const bool hier = cut.hierarchical;
    model.privateMembers.push_back("static constexpr std::size_t SliceCount = " + to_string(count) + ";");
    if (model.cacheGroups > 1 && !hier) {
        std::string traffic;
        for (auto bits : cut.traffic) traffic += mask(bits) + ",";
        model.privateMembers.emplace_back("static constexpr std::uint64_t slice_traffic_[] = {" + traffic + "};");
    }
    // Map each compute node to its Phase-3 destination pullOwner lane.
    // Under hierarchical RepCut, initial pullOwner is the MTask's assigned global lane t in [0..I*B-1],
    // giving each physical CCD exclusive ownership of its active_[] cache lines.
    std::vector<uint32_t> nodePullLane;
    if (hier) {
        nodePullLane.assign(schedule.nodes.size(), 0);
        if (!schedule.mtasks) throw std::logic_error("Hierarchical StateCut missing MTaskSchedule");
        for (const auto& task : schedule.mtasks->tasks) {
            for (std::size_t s = task.slotBegin; s < task.slotBegin + task.slotCount; ++s)
                nodePullLane[schedule.compute[s]] = task.thread;
        }
    }
    std::size_t words = 1;
    for (const auto& worker : transfers.workers)
        words = std::max(words, (worker.states.size() + 63) / 64);
    const std::size_t summaryPages = (words + 63) / 64;
    const bool useSummary1Fast = hier && (summaryPages == 1) && pullSummaryFilterEnabled();
    // P8D-6: Always map physical CCD via cut.physicalCcdOfLane(lane) (dividing by physical L, NEVER logical B).
    const auto hierGroupOf = [&](std::size_t lane) -> std::size_t {
        return hier ? (1 + static_cast<std::size_t>(cut.physicalCcdOfLane(static_cast<uint32_t>(lane))))
                    : (lane + 1);
    };
    const auto& shadowPlan = transfers.shadowPlan;
    const bool hasShadows = hier && !shadowPlan.copies.empty();
    if (hier) {
        // P2 writes canonical storage and consumes per-owner pending/log/dirty
        // buffers. Remote island readers use shadows, even on the same CCD.
        const auto width = cut.lanesPerPhysicalCcd();
        const bool enabled = width && width <= 8 &&
            hasShadows && shadowPlan.allRemoteReadsShadowed && shadowPlan.allExportsHaveAnchor;
        std::vector<bool> backed(schedule.states.size());
        for (const auto& copy : shadowPlan.copies)
            if (copy.rollbackAnchor) backed[copy.state] = true;
        std::string table = "static constexpr std::array<std::uint8_t, SliceCount> b1PrereqMask{{";
        std::size_t total = 0;
        for (std::size_t t = 0; t < count; ++t) {
            uint8_t bits = enabled ? static_cast<uint8_t>(1U << (t % width)) : UINT8_MAX;
            if (enabled) {
                const auto include = [&](auto node) {
                    const auto lane = nodePullLane.at(node);
                    if (lane / width != t / width)
                        throw std::logic_error("Cross-CCD canonical export access");
                    bits |= static_cast<uint8_t>(1U << (lane % width));
                };
                for (auto state : transfers.workers[t].states) {
                    if (!backed[state]) {
                        bits = UINT8_MAX;
                        break;
                    }
                    const auto& row = schedule.states[state];
                    for (auto node : row.writers) include(node);
                    for (auto node : row.readers)
                        if (cut.islandOfNode.at(node) == cut.owner[state]) include(node);
                }
            }
            table += to_string(bits) + ",";
            total += std::min<unsigned>(width, std::popcount(bits));
        }
        model.privateMembers.push_back(table + "}};");
        if (core::generationFlag("mtask-debug"))
            std::fprintf(stderr, "[b1-prereq] lanes=%zu width=%u avg_popcount=%.2f\n",
                         count, width, count ? double(total) / count : 0.0);
    }
    const unsigned deltaBankMode = (hasShadows && (summaryPages == 1) && (words <= 64) && shadowDeltaBankEnabled())
        ? 2U : 0U;
    const bool useDeltaBank = deltaBankMode != 0U;
    model.privateMembers.push_back(
        "struct alignas(64) ChangeBank {\n"
        "    std::array<std::uint64_t, " + to_string(summaryPages) + "> summary{};\n"
        "    std::array<std::uint64_t, " + to_string(words) + "> changed{};\n"
        "};\nstd::array<ChangeBank, SliceCount> exported_changed_{};");
    auto& init = std::ranges::find(model.functions, "init", &ModelFunction::name)->statements;
    init.emplace_back("exported_changed_.fill({});");
    if (useDeltaBank) {
        const std::size_t deltaCap = (deltaBankMode == 2U) ? 32U : 192U;
        const uint32_t physCcdsDelta = hier ? std::max<uint32_t>(1U, cut.physicalCcdCount()) : 1U;
        const unsigned minDeltaFanout = (deltaBankMode == 2U) ? ((physCcdsDelta >= 3U) ? 2U : 1U) : 0U;
        std::vector<std::vector<uint64_t>> fanoutMask;
        if (deltaBankMode == 2U) {
            std::vector<std::vector<uint16_t>> scCcdBits(count);
            for (std::size_t a = 0; a < count; ++a)
                scCcdBits[a].assign(transfers.workers[a].states.size(), 0U);
            for (const auto& sc : shadowPlan.copies) {
                if (sc.sourceLane < count && sc.sourceBit < scCcdBits[sc.sourceLane].size()) {
                    const uint32_t dstCcd = cut.physicalCcdOfLane(sc.writerLane);
                    if (dstCcd < 16U)
                        scCcdBits[sc.sourceLane][sc.sourceBit] |= static_cast<uint16_t>(1U << dstCcd);
                }
            }
            fanoutMask.assign(count, std::vector<uint64_t>(words, 0ULL));
            for (std::size_t a = 0; a < count; ++a) {
                for (std::size_t j = 0; j < scCcdBits[a].size(); ++j) {
                    if (static_cast<unsigned>(std::popcount(scCcdBits[a][j])) >= minDeltaFanout)
                        fanoutMask[a][j / 64] |= (uint64_t{1} << (j % 64));
                }
            }
        }
        model.privateMembers.push_back(
            "static constexpr std::size_t ShadowDeltaCap = " + to_string(deltaCap) + ";\n"
            "struct alignas(64) DeltaBank {\n"
            "    std::uint64_t packedWords{};\n"
            "    std::array<std::uint8_t, " + to_string(words) + "> base{};\n"
            "    std::array<std::uint64_t, ShadowDeltaCap> vals{};\n"
            "};\nstd::array<DeltaBank, SliceCount> exported_deltas_{};");
        init.emplace_back("exported_deltas_.fill({});");
        std::string elig = "static constexpr std::array<std::array<std::uint64_t, " + to_string(words) +
                           ">, SliceCount> shadow_delta_eligible_{{\n";
        for (std::size_t a = 0; a < count; ++a) {
            elig += "    {{";
            for (std::size_t w = 0; w < words; ++w) {
                const std::size_t wLo = w * 64;
                const std::size_t wHi = wLo + 64;
                const uint64_t fMask = (deltaBankMode == 2U) ? fanoutMask[a][w] : ~uint64_t{0};
                std::string expr;
                if (fMask) {
                    for (const auto& run : transfers.workers[a].scalars) {
                        const std::size_t lo = std::max(wLo, run.begin);
                        const std::size_t hi = std::min(wHi, run.begin + run.count);
                        if (lo >= hi) continue;
                        const std::size_t len = hi - lo;
                        const uint64_t m = ((len >= 64) ? ~uint64_t{0} : (((uint64_t{1} << len) - 1ULL) << (lo - wLo))) & fMask;
                        if (!m) continue;
                        if (!expr.empty()) expr += " | ";
                        expr += "(sizeof(typename decltype(" + run.state + ")::value_type) <= 8 ? " + mask(m) + " : 0ULL)";
                    }
                }
                elig += (expr.empty() ? std::string("0ULL") : expr) + ",";
            }
            elig += "}},\n";
        }
        elig += "}};";
        model.privateMembers.push_back(std::move(elig));
    }
    for (std::size_t a = 0; a < count; ++a) {
        const auto dirty = "dirty_words_" + to_string(a);
        const auto n = (transfers.workers[a].states.size() + 63) / 64;
        model.privateMembers.push_back("alignas(64) std::array<std::uint64_t, " + to_string(n) + "> " + dirty + "{};");
        init.emplace_back(dirty + ".fill(0);");
    }

    // P8D-3 + P8D-9: Destination-Owned Physical 64B Cache-Line Pull Balancing under HierStateCut.
    // Every exclusive 64B active_[] CL gets ONE unique owner lane (zero atomics, zero false sharing).
    // Mode 'cap' (default): keeps CLs in their home physical CCD up to capPct% (default 120%) of
    // global mean lane load, spilling ONLY overloaded-CCD excess onto idle CCDs to flatten p3 tail!
    std::unordered_map<uint32_t, uint32_t> clOwnerLane;
    const auto clBalanceMode = hier ? resolvePullClBalanceMode() : PullClBalanceMode::Off;
    if (hier && clBalanceMode != PullClBalanceMode::Off) {
        struct ClInfo {
            uint32_t physCcd = UINT32_MAX;
            uint32_t origLane = UINT32_MAX;
            bool singleCcd = true;
            std::size_t weight = 0;
            std::vector<std::pair<uint32_t, std::size_t>> laneWeights;
        };
        std::unordered_map<uint32_t, ClInfo> clInfo;
        // W14: Deduplicate (state, byte) per exported state so clInfo[cl].weight reflects exact
        // runtime byte-OR wake work (instead of inflating same-byte multi-reader CLs up to 8x),
        // and seed laneLoad with both unmovable multi-CCD CLs and shadow copy load so wakes +
        // shadows balance jointly across the 8 lanes of each CCD!
        std::vector<std::pair<uint32_t, uint32_t>> stateBytes; // (byte, lane)
        for (std::size_t a = 0; a < count; ++a) {
            for (const auto index : transfers.workers[a].states) {
                const auto& row = schedule.states[index];
                stateBytes.clear();
                const auto collectNode = [&](uint32_t node) {
                    const auto lane = nodePullLane[node];
                    const auto slot = act.slots[node];
                    const auto byte = act.taskBytes.empty()
                        ? static_cast<uint32_t>(slot / 8)
                        : static_cast<uint32_t>(act.taskBytes[act.byteIndex(slot)].offset);
                    stateBytes.emplace_back(byte, lane);
                };
                for (auto node : row.readers)
                    if (!act.stickyEnable.contains(node)) collectNode(static_cast<uint32_t>(node));
                if (row.writers.size() > 1)
                    for (auto node : row.writers) collectNode(static_cast<uint32_t>(node));
                if (stateBytes.empty()) continue;
                std::ranges::sort(stateBytes);
                stateBytes.erase(std::unique(stateBytes.begin(), stateBytes.end()), stateBytes.end());
                for (const auto& [byte, lane] : stateBytes) {
                    const auto physCcd = cut.physicalCcdOfLane(lane);
                    const auto cl = byte / 64U;
                    auto& info = clInfo[cl];
                    if (info.physCcd == UINT32_MAX) {
                        info.physCcd = physCcd;
                        info.origLane = lane;
                    } else if (info.physCcd != physCcd) {
                        info.singleCcd = false;
                    }
                    ++info.weight;
                    bool foundLane = false;
                    for (auto& [l, w] : info.laneWeights) {
                        if (l == lane) { ++w; foundLane = true; break; }
                    }
                    if (!foundLane) info.laneWeights.emplace_back(lane, 1U);
                }
            }
        }
        std::vector<std::size_t> fixedLaneLoad(count, 0);
        for (const auto& [cl, info] : clInfo) {
            (void)cl;
            if (!info.singleCcd) {
                for (const auto& [l, w] : info.laneWeights)
                    if (l < count) fixedLaneLoad[l] += w;
            }
        }
        if (hasShadows) {
            for (const auto& sc : shadowPlan.copies) {
                if (sc.writerLane < count)
                    fixedLaneLoad[sc.writerLane] += 1U;
            }
        }
        const uint32_t physCcds = std::max<uint32_t>(1U, cut.physicalCcdCount());
        const uint32_t physL = std::max<uint32_t>(1U, cut.lanesPerPhysicalCcd());
        if (clBalanceMode == PullClBalanceMode::Ccd || physCcds <= 1U) {
            std::vector<std::vector<uint32_t>> ccdCls(physCcds);
            for (const auto& [cl, info] : clInfo) {
                if (info.singleCcd && info.physCcd < physCcds)
                    ccdCls[info.physCcd].push_back(cl);
            }
            for (uint32_t p = 0; p < physCcds; ++p) {
                auto& cls = ccdCls[p];
                if (cls.empty()) continue;
                std::ranges::sort(cls, [&](uint32_t a, uint32_t b) {
                    const auto wa = clInfo[a].weight;
                    const auto wb = clInfo[b].weight;
                    return wa != wb ? wa > wb : a < b;
                });
                const uint32_t laneBegin = p * physL;
                const uint32_t laneEnd = std::min<uint32_t>(laneBegin + physL, static_cast<uint32_t>(count));
                if (laneBegin >= laneEnd) continue;
                const bool reserveCaller = p == 0 && laneEnd - laneBegin >= 4 && schedule.mtasks->freezeSchedule;
                std::vector<std::size_t> laneLoad(laneEnd - laneBegin, 0);
                for (std::size_t off = 0; off < laneLoad.size(); ++off)
                    laneLoad[off] = fixedLaneLoad[laneBegin + off];
                for (uint32_t cl : cls) {
                    const auto& info = clInfo[cl];
                    std::size_t bestOff = reserveCaller ? 1 : 0;
                    for (std::size_t off = bestOff + 1; off < laneLoad.size(); ++off) {
                        if (laneLoad[off] < laneLoad[bestOff] ||
                            (laneLoad[off] == laneLoad[bestOff] && (laneBegin + off) == info.origLane)) {
                            bestOff = off;
                        }
                    }
                    clOwnerLane[cl] = laneBegin + static_cast<uint32_t>(bestOff);
                    laneLoad[bestOff] += info.weight;
                }
            }
        } else {
            // Hybrid cap ('cap') or pure global ('global') cross-CCD LPT over whole exclusive 64B CLs.
            std::vector<uint32_t> allCls;
            allCls.reserve(clInfo.size());
            std::size_t totalWeight = 0;
            for (const auto& [cl, info] : clInfo) {
                if (info.singleCcd && info.physCcd < physCcds) {
                    allCls.push_back(cl);
                    totalWeight += info.weight;
                }
            }
            for (auto fw : fixedLaneLoad) totalWeight += fw;
            std::ranges::sort(allCls, [&](uint32_t a, uint32_t b) {
                const auto wa = clInfo[a].weight;
                const auto wb = clInfo[b].weight;
                return wa != wb ? wa > wb : a < b;
            });
            const std::size_t meanLoad = count ? ((totalWeight + count - 1) / count) : 0;
            const std::size_t capPct = resolvePullClCapPct();
            const std::size_t ccdLaneCap = (clBalanceMode == PullClBalanceMode::Cap)
                ? ((meanLoad * capPct) / 100U) : 0U;
            std::vector<std::size_t> laneLoad = fixedLaneLoad;
            for (uint32_t cl : allCls) {
                const auto& info = clInfo[cl];
                uint32_t chosen = 0;
                bool placedLocal = false;
                if (clBalanceMode == PullClBalanceMode::Cap) {
                    const uint32_t laneBegin = info.physCcd * physL;
                    const uint32_t laneEnd = std::min<uint32_t>(laneBegin + physL, static_cast<uint32_t>(count));
                    if (laneBegin < laneEnd) {
                        uint32_t bestLocal = laneBegin;
                        for (uint32_t l = laneBegin + 1; l < laneEnd; ++l) {
                            if (laneLoad[l] < laneLoad[bestLocal] ||
                                (laneLoad[l] == laneLoad[bestLocal] && l == info.origLane)) {
                                bestLocal = l;
                            }
                        }
                        if (laneLoad[bestLocal] <= ccdLaneCap) {
                            chosen = bestLocal;
                            placedLocal = true;
                        }
                    }
                }
                if (!placedLocal) {
                    uint32_t bestGlobal = 0;
                    for (uint32_t l = 1; l < static_cast<uint32_t>(count); ++l) {
                        if (laneLoad[l] < laneLoad[bestGlobal] ||
                            (laneLoad[l] == laneLoad[bestGlobal] && l == info.origLane)) {
                            bestGlobal = l;
                        }
                    }
                    chosen = bestGlobal;
                }
                clOwnerLane[cl] = chosen;
                laneLoad[chosen] += info.weight;
            }
        }
    }

    const uint32_t physCcdsTotal = hier ? std::max<uint32_t>(1U, cut.physicalCcdCount()) : 1U;
    const bool emitDstCcdMask = hier && hasShadows && (physCcdsTotal > 1U) && (physCcdsTotal <= 16U);
    // The publication head leaves 48 bytes for one sender mask per receiver bucket.
    const auto destination = [stride = (count + 47) / 48](std::size_t lane) {
        return UINT64_C(1) << (lane / stride);
    };
    std::vector<std::vector<uint64_t>> shadowDstCcds;
    if (emitDstCcdMask) {
        shadowDstCcds.resize(count);
        for (std::size_t a = 0; a < count; ++a)
            shadowDstCcds[a].assign(transfers.workers[a].states.size(), 0U);
        for (const auto& sc : shadowPlan.copies) {
            if (sc.sourceLane < count && sc.sourceBit < shadowDstCcds[sc.sourceLane].size()) {
                shadowDstCcds[sc.sourceLane][sc.sourceBit] |= destination(sc.writerLane);
            }
        }
    }

    std::vector<Interests> receivers(count);
    for (std::size_t a = 0; a < count; ++a) {
        const auto id = to_string(a);
        const auto& worker = transfers.workers[a];
        const auto& states = worker.states;
        const auto n = (states.size() + 63) / 64;
        const auto dirty = "dirty_words_" + id;
        std::vector<uint64_t> continuation(n);
        std::vector<uint64_t> bitDstCcds(emitDstCcdMask ? states.size() : 0, 0U);
        std::vector<uint64_t> wordDstCcds(emitDstCcdMask ? n : 0, 0U);
        Interests local;
        std::map<std::size_t, std::string> side;
        for (std::size_t j = 0; j < states.size(); ++j) {
            const auto index = states[j];
            const auto& row = schedule.states[index];
            std::map<uint32_t, std::map<uint32_t, unsigned>> destinations;
            const auto wake = [&](auto node) {
                const auto slot = act.slots[node];
                const auto byte = act.taskBytes.empty()
                    ? static_cast<uint32_t>(slot / 8)
                    : static_cast<uint32_t>(act.taskBytes[act.byteIndex(slot)].offset);
                uint32_t lane = hier ? nodePullLane[node] : cut.lane[node];
                if (hier) {
                    if (auto it = clOwnerLane.find(byte / 64U); it != clOwnerLane.end())
                        lane = it->second;
                }
                unsigned wakeBits = 1u << (slot % 8);
                if (act.hotPlan && node < act.hotPlan->nodes.size() &&
                    act.hotPlan->nodes[node].mode == ActivityPlan::HotMode::GuardedGroup) {
                    const auto& grp = act.hotPlan->groups[act.hotPlan->nodes[node].group];
                    wakeBits |= grp.leaderBit;
                }
                destinations[lane][byte] |= wakeBits;
                if (schedule.nodes[node].snEvent->kind == partition::EventKind::Top)
                    continuation[j/64] |= uint64_t{1} << (j%64);
            };
            for (auto node : row.readers)
                if (!act.stickyEnable.contains(node)) wake(node);
            if (row.writers.size() > 1)
                for (auto node : row.writers) wake(node);
            // Under hierarchical RepCut, route ALL exported activations (including same-island
            // readers) through Phase 3 to eliminate Phase-2 activation races entirely.
            uint64_t stateDst = emitDstCcdMask ? shadowDstCcds[a][j] : 0U;
            for (auto& [lane, bytes] : destinations) {
                ((!hier && lane == a) ? local : receivers[lane]).add(static_cast<uint32_t>(a), static_cast<uint32_t>(j), bytes);
                const uint32_t dstCcd = hier ? cut.physicalCcdOfLane(lane) : 0U;
                if (emitDstCcdMask && dstCcd < 16U) {
                    stateDst |= destination(lane);
                }
                if (hier && pullByteCcds) {
                    const uint64_t ccdBit = (dstCcd < 64U) ? (UINT64_C(1) << dstCcd) : ~UINT64_C(0);
                    for (const auto& [bOff, wakeBits] : bytes) {
                        (void)wakeBits;
                        (*pullByteCcds)[bOff] |= ccdBit;
                    }
                }
            }
            if (emitDstCcdMask) {
                bitDstCcds[j] = stateDst;
                wordDstCcds[j / 64] |= stateDst;
            }
            std::string notify;
            if (act.states[index].eventResample) notify += "Sync::orFlag(need_event_, true);\n";
            const auto mark = [&](const auto& map, const std::string& field) {
                if (auto it = map.find(index); it != map.end())
                    for (auto block : it->second)
                        notify += "Sync::orDirty(" + field + "[" + to_string(block/64) + "], " +
                                  mask(uint64_t{1} << (block%64)) + ");\n";
            };
            mark(act.eventStateBlocks, "event_dirty_");
            if (act.outputStateBlocks.contains(index)) notify += "Sync::orFlag(need_output_, true);\n";
            mark(act.outputStateBlocks, "output_dirty_");
            if (!notify.empty()) side[j] = std::move(notify);
        }
        Code code{"bool again = false;"};
        if (emitDstCcdMask) code.emplace_back("std::uint64_t grh_cur_dst = 0U;");
        if (n) {
            code.emplace_back("auto& bank = exported_changed_[" + id + "];");
            // P8D-3: Safe conditional ChangeBank init — eliminates per-cycle pre-clear loop
            // without ever resurrecting stale bank.changed[w] bits from prior cycles.
            if (summaryPages == 1) {
                code.emplace_back("std::uint64_t grh_cur_sum = 0;");
            } else {
                code.emplace_back("std::array<std::uint64_t, " + to_string(summaryPages) + "> grh_cur_sum{};");
            }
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
            if (emitDstCcdMask) {
                std::string dstWords, dstUni, dstBits;
                for (std::size_t w = 0; w < n; ++w) {
                    const uint64_t wd = wordDstCcds[w];
                    bool uni = true;
                    const std::size_t jEnd = std::min(states.size(), (w + 1) * 64);
                    for (std::size_t j = w * 64; j < jEnd; ++j) {
                        if (bitDstCcds[j] != wd) { uni = false; break; }
                    }
                    dstWords += to_string(wd) + "ULL,";
                    dstUni += (uni ? "1U," : "0U,");
                }
                for (std::size_t j = 0; j < states.size(); ++j)
                    dstBits += to_string(bitDstCcds[j]) + "ULL,";
                if (dstBits.empty()) dstBits = "0U,";
                code.emplace_back("static constexpr std::uint64_t dst_word[] = {" + dstWords + "};");
                code.emplace_back("static constexpr std::uint8_t dst_uni[] = {" + dstUni + "};");
                code.emplace_back("static constexpr std::uint64_t dst_bit[] = {" + dstBits + "};");
            }
            if (!side.empty()) {
                Code notify;
                for (const auto& [key, bits] : effects)
                    notify.emplace_back("if (w == " + to_string(key.first) + " && (changed & " + mask(bits) +
                                        ")) {\n" + key.second + "}");
                function(model, "[[gnu::noinline]] void", "p_notify_" + id, std::move(notify), hierGroupOf(a)).parameters =
                    "std::size_t w, std::uint64_t changed";
                code.emplace_back("static constexpr std::uint64_t extra[] = {" + specials + "};");
            }
            code.emplace_back("const auto publish = [&](std::size_t w, std::uint64_t changed) {");
            if (summaryPages == 1) {
                code.emplace_back("    const auto bit = UINT64_C(1) << w;");
                code.emplace_back("    if (grh_cur_sum & bit) bank.changed[w] |= changed;");
                code.emplace_back("    else { bank.changed[w] = changed; grh_cur_sum |= bit; }");
            } else {
                code.emplace_back("    const auto p = w / 64;");
                code.emplace_back("    const auto bit = UINT64_C(1) << (w % 64);");
                code.emplace_back("    if (grh_cur_sum[p] & bit) bank.changed[w] |= changed;");
                code.emplace_back("    else { bank.changed[w] = changed; grh_cur_sum[p] |= bit; }");
            }
            if (emitDstCcdMask) {
                code.emplace_back("    const auto wd = dst_word[w];");
                code.emplace_back("    if ((grh_cur_dst & wd) != wd) {");
                code.emplace_back("        if (dst_uni[w]) grh_cur_dst |= wd;");
                code.emplace_back("        else {");
                code.emplace_back("            for (auto cm = changed; cm; cm &= cm - 1ULL)");
                code.emplace_back("                grh_cur_dst |= dst_bit[w * 64U + static_cast<unsigned>(std::countr_zero(cm))];");
                code.emplace_back("        }");
                code.emplace_back("    }");
            }
            code.emplace_back("    again |= (top[w] & changed) != 0;");
            if (!side.empty())
                code.emplace_back("    if (extra[w] & changed) p_notify_" + id + "(w, changed);");
            code.emplace_back("};");
            std::size_t arrayBegin = 0;
            if (useDeltaBank) {
                code.emplace_back("auto& db = exported_deltas_[" + id + "];");
                code.emplace_back("std::uint64_t grh_packed_words = 0;");
                code.emplace_back("std::uint32_t grh_delta_n = 0;");
                code.emplace_back("bool grh_delta_ovf = false;");
            }
            for (const auto& run : worker.scalars) {
                if (useDeltaBank) {
                    code.emplace_back("grh_runtime::commitScalarRunDelta<ShadowDeltaCap>(" + run.state + ".data(), " +
                                      run.pending + ".data(), " + dirty + ".data(), " + to_string(run.begin) + ", " +
                                      to_string(run.count) + ", publish, db.base.data(), db.vals.data(), "
                                      "grh_packed_words, grh_delta_n, grh_delta_ovf, shadow_delta_eligible_[" + id + "].data());");
                } else {
                    code.emplace_back("grh_runtime::commitScalarRun(" + run.state + ".data(), " + run.pending +
                                      ".data(), " + dirty + ".data(), " + to_string(run.begin) + ", " +
                                      to_string(run.count) + ", publish);");
                }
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
                                 {"bool grh_changed = false;", entry.commit[k], "return grh_changed;"}, hierGroupOf(a));
                        body.emplace_back("grh_changed |= " + part + "();");
                    }
                    body.emplace_back("break;\n}");
                }
                body.emplace_back("}\nif (grh_changed) changed |= bits & -bits;\n}\nreturn changed;");
                function(model, "[[gnu::noinline]] std::uint64_t", chunk, std::move(body), hierGroupOf(a)).parameters =
                    "std::uint64_t bits";
                const auto word = dirty + "[" + to_string(w) + "]";
                code.emplace_back("if (" + word + ") {\n"
                                  "    if (auto changed = " + chunk + "(std::exchange(" + word + ", 0)))\n"
                                  "        publish(" + to_string(w) + ", changed);\n}");
            }
            if (summaryPages == 1) {
                code.emplace_back("bank.summary[0] = grh_cur_sum;");
                code.emplace_back("if (grh_cur_sum) {");
                if (useDeltaBank) code.emplace_back("    db.packedWords = grh_packed_words;");
            } else {
                code.emplace_back("bank.summary = grh_cur_sum;");
                code.emplace_back("if (std::ranges::any_of(grh_cur_sum, [](auto sm) { return sm != 0; })) {");
            }
            code.emplace_back(count > 64
                                  ? ("    active_senders.set(" + id + "U);")
                                  : ("    active_senders |= UINT64_C(1) << " + id + ";"));
            if (!local.words.empty()) code.emplace_back(local.pull(false));
            code.emplace_back("}");
        }
        if (emitDstCcdMask) {
            code.emplace_back("grh_dst_ccds = grh_cur_dst;");
            code.emplace_back("return again;");
            const std::string baseParam = count > 64 ? "grh_runtime::SenderMask& active_senders" : "std::uint64_t& active_senders";
            function(model, "bool", "p_commit_dst_" + id, std::move(code), hierGroupOf(a)).parameters =
                baseParam + ", std::uint64_t& grh_dst_ccds";
            function(model, "bool", "p_commit_" + id,
                     {"std::uint64_t grh_ign = 0U;", "return p_commit_dst_" + id + "(active_senders, grh_ign);"},
                     hierGroupOf(a)).parameters = baseParam;
        } else {
            code.emplace_back("return again;");
            function(model, "bool", "p_commit_" + id, std::move(code), hierGroupOf(a)).parameters =
                count > 64 ? "grh_runtime::SenderMask& active_senders" : "std::uint64_t& active_senders";
        }
    }
    const auto ringMode = resolvePullRingMode();
    const auto ringShiftFor = [&](std::size_t a) -> uint32_t {
        if (!hier) return 0U;
        switch (ringMode) {
        case PullRingMode::Lane: return static_cast<uint32_t>(a);
        case PullRingMode::Pair: return static_cast<uint32_t>(a) & ~1U;
        case PullRingMode::Quad: return static_cast<uint32_t>(a) & ~3U;
        case PullRingMode::Ccd:
            return cut.physicalCcdOfLane(static_cast<uint32_t>(a)) *
                   std::max<uint32_t>(1U, cut.lanesPerPhysicalCcd());
        case PullRingMode::None: return 0U;
        }
        return static_cast<uint32_t>(a);
    };
    const unsigned fastListDist = (hier && summaryPages == 1 && !useSummary1Fast && pullFastListEnabled())
        ? resolvePullPrefetchDist() : 0U;
    const bool fastListDeferHi = pullDeferHiEnabled();

    // P11D-1 + P12D-1/2: Per-island L3-local state shadow copy tables, sync_shadows(), flush_shadow_defer(), and rollback.
    std::vector<ShadowInterests> shadowReceivers(count);
    if (hasShadows) {
        std::map<uint32_t, uint16_t> srcPoolMap;
        std::map<uint32_t, uint16_t> dstPoolMap;
        std::map<std::pair<uint32_t, uint32_t>, bool> checkedPairs;
        for (const auto& sc : shadowPlan.copies) {
            if (sc.writerLane >= count) throw std::logic_error("ShadowCopy writerLane out of range");
            if (sc.sourceLane >= count) throw std::logic_error("ShadowCopy sourceLane out of range");
            srcPoolMap.try_emplace(sc.srcPool, 0);
            dstPoolMap.try_emplace(sc.shadowPool, 0);
        }
        if (srcPoolMap.empty() || dstPoolMap.empty())
            throw std::logic_error("Non-empty ShadowPlan with zero pools");
        if (srcPoolMap.size() > static_cast<std::size_t>(UINT16_MAX) ||
            dstPoolMap.size() > static_cast<std::size_t>(UINT16_MAX))
            throw std::logic_error("ShadowPlan pool count exceeds uint16_t descriptor limit");
        std::size_t nextSrc = 0;
        for (auto& [raw, compact] : srcPoolMap) compact = static_cast<uint16_t>(nextSrc++);
        std::size_t nextDst = 0;
        for (auto& [raw, compact] : dstPoolMap) compact = static_cast<uint16_t>(nextDst++);
        model.privateMembers.push_back("bool shadow_pools_ready_ = false;");
        model.privateMembers.push_back("std::array<void*, " + to_string(nextSrc) + "> shadow_src_pools_{};");
        model.privateMembers.push_back("std::array<void*, " + to_string(nextDst) + "> shadow_dst_pools_{};");

        Code initPools;
        for (const auto& [raw, compact] : srcPoolMap) {
            initPools.emplace_back(
                "static_assert(std::is_trivially_copyable_v<typename decltype(grh_state_" +
                to_string(raw) + ")::value_type>);");
            initPools.emplace_back(
                "shadow_src_pools_[" + to_string(compact) + "] = static_cast<void*>(grh_state_" +
                to_string(raw) + ".data());");
        }
        for (const auto& [raw, compact] : dstPoolMap) {
            initPools.emplace_back(
                "static_assert(std::is_trivially_copyable_v<typename decltype(grh_shadow_" +
                to_string(raw) + ")::value_type>);");
            initPools.emplace_back(
                "shadow_dst_pools_[" + to_string(compact) + "] = static_cast<void*>(grh_shadow_" +
                to_string(raw) + ".data());");
        }
        initPools.emplace_back("shadow_pools_ready_ = true;");
        function(model, "void", "init_shadow_pools", std::move(initPools), 0);

        std::string allDescs, anchorDescs, pairAsserts;
        for (const auto& sc : shadowPlan.copies) {
            const uint16_t cs = srcPoolMap.at(sc.srcPool);
            const uint16_t cd = dstPoolMap.at(sc.shadowPool);
            if (checkedPairs.try_emplace({sc.srcPool, sc.shadowPool}, true).second) {
                pairAsserts += "static_assert(sizeof(grh_state_" + to_string(sc.srcPool) +
                               "[0]) == sizeof(grh_shadow_" + to_string(sc.shadowPool) + "[0]));\n";
            }
            const std::string row = "{" + to_string(cs) + "U," + to_string(cd) + "U," +
                                    to_string(sc.srcCell) + "U," + to_string(sc.shadowCell) +
                                    "U,static_cast<std::uint32_t>(sizeof(grh_state_" + to_string(sc.srcPool) + "[0]))},";
            allDescs += row;
            if (sc.rollbackAnchor) anchorDescs += row;
            shadowReceivers[sc.writerLane].add(sc.sourceLane, sc.sourceBit,
                                               {cs, cd, sc.srcCell, sc.shadowCell, sc.srcPool, sc.rollbackAnchor});
        }
        Code syncBody;
        syncBody.emplace_back("if (!shadow_pools_ready_) init_shadow_pools();");
        if (!pairAsserts.empty()) syncBody.emplace_back(std::move(pairAsserts));
        syncBody.emplace_back("static constexpr grh_runtime::ShadowCopyDesc kAllShadows[] = {" + allDescs + "};");
        syncBody.emplace_back("const void* const* src = shadow_src_pools_.data();");
        syncBody.emplace_back("void* const* dst = shadow_dst_pools_.data();");
        syncBody.emplace_back("for (const auto& e : kAllShadows) grh_runtime::applyShadowCopyDesc(src, dst, e);");
        function(model, "void", "sync_shadows", std::move(syncBody), 0);

        Code drainBatchBody{
            "grh_runtime::drainShadowBatchBuf(shadow_src_pools_.data(), shadow_dst_pools_.data(), buf, final_ok);"
        };
        auto& drainBatchFn = function(model, "void", "flush_shadow_batch", std::move(drainBatchBody), 0);
        drainBatchFn.parameters = "grh_runtime::ShadowDeferBuf& buf, bool final_ok";
        drainBatchFn.qualifiers = " noexcept";

        Code flushBody{
            "grh_runtime::flushShadowDeferBuf(shadow_src_pools_.data(), shadow_dst_pools_.data(), buf);"
        };
        auto& flushFn = function(model, "void", "flush_shadow_defer", std::move(flushBody), 0);
        flushFn.parameters = "const grh_runtime::ShadowDeferBuf& buf";
        flushFn.qualifiers = " noexcept";

        Code rbBody{"if (!shadow_pools_ready_) init_shadow_pools();"};
        if (!anchorDescs.empty()) {
            rbBody.emplace_back("static constexpr grh_runtime::ShadowCopyDesc kAnchors[] = {" + anchorDescs + "};");
            rbBody.emplace_back("void* const* canon = shadow_src_pools_.data();");
            rbBody.emplace_back("const void* const* anchors = shadow_dst_pools_.data();");
            rbBody.emplace_back("for (const auto& e : kAnchors) grh_runtime::applyShadowRollbackDesc(canon, anchors, e);");
        }
        rbBody.emplace_back("sync_shadows();");
        rbBody.emplace_back("discard_staged_exports();");
        auto& rbFn = function(model, "void", "rollback_exports_and_shadows", std::move(rbBody), 0);
        rbFn.qualifiers = " noexcept";
    }
    if (hier) {
        Code discardBody;
        for (std::size_t a = 0; a < count; ++a)
            discardBody.emplace_back("dirty_words_" + to_string(a) + ".fill(0);");
        for (const auto& member : model.privateMembers) {
            const auto pos = member.find(" grh_log_");
            if (pos != std::string::npos && member.ends_with("{};")) {
                const auto name = member.substr(pos + 1, member.size() - pos - 4);
                discardBody.emplace_back(name + ".fill({});");
            }
        }
        discardBody.emplace_back("clear_round_flags();");
        auto& discFn = function(model, "void", "discard_staged_exports", std::move(discardBody), 0);
        discFn.qualifiers = " noexcept";
    }

    const bool wideMask = count > 64;
    const std::string maskTy = wideMask ? "grh_runtime::SenderMask" : "std::uint64_t";
    Code inlinePull;
    for (std::size_t a = 0; a < count; ++a) {
        const SenderBits unionSenders = orSenders(receivers[a].senders, shadowReceivers[a].senders);
        const bool laneHasShadows = hasShadows && !shadowReceivers[a].words.empty();
        if (laneHasShadows) {
            std::string body;
            const auto sh = wideMask ? (ringShiftFor(a) & 255U) : (ringShiftFor(a) & 63U);
            if (fastListDist > 0U && !useSummary1Fast) {
                body += "auto m = active_senders & " + senderMaskExpr(unionSenders, count) + ";\nif (!m) return false;\n";
                receivers[a].emitFusedTables(count, body);
                shadowReceivers[a].emitTables(count, body);
                if (useDeltaBank) {
                    body += "return grh_runtime::pullStateShadowFastDelta<" + to_string(fastListDist) + "U, " +
                            (fastListDeferHi ? "true" : "false") +
                            ">(exported_changed_.data(), active_.bytes.data(), "
                            "shadow_src_pools_.data(), shadow_dst_pools_.data(), grh_defer, m, " +
                            to_string(sh) + "U, w_begin, w_pages, w_words, w_rows, w_targets, "
                            "c_begin, c_pages, c_words, c_descs, exported_deltas_.data(), shadow_delta_eligible_.data());";
                } else {
                    body += "return grh_runtime::pullStateShadowFast<" + to_string(fastListDist) + "U, " +
                            (fastListDeferHi ? "true" : "false") +
                            ">(exported_changed_.data(), active_.bytes.data(), "
                            "shadow_src_pools_.data(), shadow_dst_pools_.data(), grh_defer, m, " +
                            to_string(sh) + "U, w_begin, w_pages, w_words, w_rows, w_targets, "
                            "c_begin, c_pages, c_words, c_descs);";
                }
            } else {
                body += "bool changed = false;\n";
                if (!receivers[a].words.empty()) {
                    body += "{\nauto grh_wake = [&]() -> bool {\n" +
                            receivers[a].pull(true, ringShiftFor(a), useSummary1Fast, 0U, fastListDeferHi, count) +
                            "\n};\nchanged |= grh_wake();\n}\n";
                }
                body += "if (auto cm = active_senders & " + senderMaskExpr(shadowReceivers[a].senders, count) + ") {\n";
                shadowReceivers[a].emitTables(count, body);
                if (wideMask) {
                    body += "    std::uint8_t grh_cl[SliceCount];\n"
                            "    const unsigned grh_cn = grh_runtime::expandSenderMask(cm, 0U, grh_cl);\n"
                            "    for (unsigned i = 0; i < grh_cn; ++i) {\n"
                            "        const unsigned s = grh_cl[i];\n"
                            "        grh_runtime::pullShadowPages(exported_changed_.data(), "
                            "shadow_src_pools_.data(), shadow_dst_pools_.data(), grh_defer, "
                            "{c_pages + c_begin[s], c_begin[s + 1] - c_begin[s]}, c_words, c_descs);\n"
                            "    }\n}\nreturn changed;";
                } else {
                    body += "    for (; cm; cm &= cm - 1) {\n"
                            "        const auto s = static_cast<unsigned>(std::countr_zero(cm));\n"
                            "        grh_runtime::pullShadowPages(exported_changed_.data(), "
                            "shadow_src_pools_.data(), shadow_dst_pools_.data(), grh_defer, "
                            "{c_pages + c_begin[s], c_begin[s + 1] - c_begin[s]}, c_words, c_descs);\n"
                            "    }\n}\nreturn changed;";
                }
            }
            function(model, "bool", "p_pull_" + to_string(a), {std::move(body)}, hierGroupOf(a)).parameters =
                useSummary1Fast
                    ? (maskTy + " active_senders, const std::uint64_t* grh_summaries, grh_runtime::ShadowDeferBuf* grh_defer")
                    : (maskTy + " active_senders, grh_runtime::ShadowDeferBuf* grh_defer");
        } else {
            function(model, "bool", "p_pull_" + to_string(a),
                     {receivers[a].pull(true, ringShiftFor(a), useSummary1Fast, fastListDist, fastListDeferHi, count)},
                     hierGroupOf(a)).parameters =
                useSummary1Fast
                    ? (maskTy + " active_senders, const std::uint64_t* grh_summaries")
                    : (maskTy + " active_senders");
        }
        if (anySender(unionSenders))
            inlinePull.emplace_back("if (active_senders & " + senderMaskExpr(unionSenders, count) +
                                    ") p_pull_" + to_string(a) + "(active_senders" +
                                    (useSummary1Fast ? ", nullptr" : "") +
                                    (laneHasShadows ? ", nullptr);" : ");"));
    }
    function(model, "void", "p_pull_inline", std::move(inlinePull), 0).parameters = maskTy + " active_senders";
    if (hier) {
        Code commitDisp{"switch (lane) {"};
        for (std::size_t a = 0; a < count; ++a) {
            if (transfers.workers[a].states.empty()) continue;
            commitDisp.emplace_back("case " + to_string(a) + "U: return p_commit_" + to_string(a) + "(active_senders);");
        }
        commitDisp.emplace_back("default: return false;\n}");
        function(model, "bool", "commit_export_lane", std::move(commitDisp), 0).parameters =
            "std::uint32_t lane, " + maskTy + "& active_senders";

        if (hasShadows) {
            Code commitDstDisp;
            if (emitDstCcdMask) {
                commitDstDisp.emplace_back("switch (lane) {");
                for (std::size_t a = 0; a < count; ++a) {
                    if (transfers.workers[a].states.empty()) continue;
                    commitDstDisp.emplace_back("case " + to_string(a) + "U: return p_commit_dst_" + to_string(a) +
                                               "(active_senders, dst_ccds);");
                }
                commitDstDisp.emplace_back("default: dst_ccds = 0U; return false;\n}");
            } else {
                commitDstDisp.emplace_back("dst_ccds = 0xffffffffffffULL;");
                commitDstDisp.emplace_back("return commit_export_lane(lane, active_senders);");
            }
            function(model, "bool", "commit_export_lane_dst", std::move(commitDstDisp), 0).parameters =
                "std::uint32_t lane, " + maskTy + "& active_senders, std::uint64_t& dst_ccds";
        }

        Code commitSumDisp;
        if (useSummary1Fast) {
            commitSumDisp.emplace_back("const bool again = commit_export_lane(lane, active_senders);");
            commitSumDisp.emplace_back(wideMask
                                           ? "summary0 = active_senders.test(lane) ? exported_changed_[lane].summary[0] : 0ULL;"
                                           : "summary0 = (active_senders & (UINT64_C(1) << lane)) ? exported_changed_[lane].summary[0] : 0ULL;");
            commitSumDisp.emplace_back("return again;");
        } else {
            commitSumDisp.emplace_back("summary0 = 0;");
            commitSumDisp.emplace_back("return commit_export_lane(lane, active_senders);");
        }
        function(model, "bool", "commit_export_lane_summary", std::move(commitSumDisp), 0).parameters =
            "std::uint32_t lane, " + maskTy + "& active_senders, std::uint64_t& summary0";

        Code pullDisp{"switch (lane) {"};
        for (std::size_t a = 0; a < count; ++a) {
            if (!anySender(orSenders(receivers[a].senders, shadowReceivers[a].senders))) continue;
            const bool laneHasShadows = hasShadows && !shadowReceivers[a].words.empty();
            pullDisp.emplace_back("case " + to_string(a) + "U: (void)p_pull_" + to_string(a) + "(active_senders" +
                                  (useSummary1Fast ? ", nullptr" : "") +
                                  (laneHasShadows ? ", nullptr); return;" : "); return;"));
        }
        pullDisp.emplace_back("default: return;\n}");
        function(model, "void", "pull_export_lane", std::move(pullDisp), 0).parameters =
            "std::uint32_t lane, " + maskTy + " active_senders";

        if (hasShadows) {
            Code pullDeferDisp{"switch (lane) {"};
            for (std::size_t a = 0; a < count; ++a) {
                if (!anySender(orSenders(receivers[a].senders, shadowReceivers[a].senders))) continue;
                const bool laneHasShadows = !shadowReceivers[a].words.empty();
                if (laneHasShadows) {
                    pullDeferDisp.emplace_back("case " + to_string(a) + "U: (void)p_pull_" + to_string(a) +
                                               "(active_senders" + (useSummary1Fast ? ", nullptr, defer); return;" : ", defer); return;"));
                } else {
                    pullDeferDisp.emplace_back("case " + to_string(a) + "U: (void)p_pull_" + to_string(a) +
                                               "(active_senders" + (useSummary1Fast ? ", nullptr); return;" : "); return;"));
                }
            }
            pullDeferDisp.emplace_back("default: return;\n}");
            function(model, "void", "pull_export_lane_defer", std::move(pullDeferDisp), 0).parameters =
                "std::uint32_t lane, " + maskTy + " active_senders, grh_runtime::ShadowDeferBuf* defer";
        }

        Code pullSumDisp;
        if (useSummary1Fast) {
            pullSumDisp.emplace_back("switch (lane) {");
            for (std::size_t a = 0; a < count; ++a) {
                if (!anySender(orSenders(receivers[a].senders, shadowReceivers[a].senders))) continue;
                const bool laneHasShadows = hasShadows && !shadowReceivers[a].words.empty();
                pullSumDisp.emplace_back("case " + to_string(a) + "U: (void)p_pull_" + to_string(a) +
                                         "(active_senders, summaries" +
                                         (laneHasShadows ? ", nullptr); return;" : "); return;"));
            }
            pullSumDisp.emplace_back("default: return;\n}");
        } else {
            pullSumDisp.emplace_back("(void)summaries;");
            pullSumDisp.emplace_back("pull_export_lane(lane, active_senders);");
        }
        function(model, "void", "pull_export_lane_summary", std::move(pullSumDisp), 0).parameters =
            "std::uint32_t lane, " + maskTy + " active_senders, const std::uint64_t* summaries";
    }
}

void bindRoundFlagsForLane(ModelFunction& fn, const ActivityPlan& activity, std::size_t lane) {
    std::string bindings;
    roundFields(activity, [&](std::string name, unsigned) {
        if (std::ranges::any_of(fn.statements, [&](const auto& line) { return line.code.find(name) != std::string::npos; }))
            bindings += "[[maybe_unused]] auto& " + name + " = round_flags_[" + to_string(lane) + "]." + name + ";\n";
    });
    if (!bindings.empty()) fn.statements.insert(fn.statements.begin(), std::move(bindings));
}

void localizeRoundFlags(Skeleton& model, const Shape& shape) {
    std::string fields = "struct alignas(64) RoundFlags {\n";
    Code join{"for (; slices; slices &= slices - 1) {",
              "auto& flags = round_flags_[std::countr_zero(slices)];"};
    std::string dirtyExpr;
    roundFields(shape.activity, [&](std::string name, unsigned words) {
        if (words) {
            fields += "std::array<std::uint64_t, " + to_string(words) + "> " + name + "{};\n";
            join.emplace_back("for (std::size_t i = 0; i < " + to_string(words) + "; ++i) "
                              "if (const auto v = flags." + name + "[i]) { " +
                              name + "[i] |= v; flags." + name + "[i] = 0; }");
        } else {
            fields += "bool " + name + "{};\n";
            join.emplace_back("if (flags." + name + ") { " + name + " = true; flags." + name + " = false; }");
            if (!dirtyExpr.empty()) dirtyExpr += " || ";
            dirtyExpr += "flags." + name;
        }
    });
    const std::string roundExtent = model.hierStateCut
        ? to_string(std::max<std::size_t>(1, model.cacheGroups))
        : std::string("SliceCount");
    model.privateMembers.push_back(fields + "};\nstd::array<RoundFlags, " + roundExtent + "> round_flags_{};");
    join.emplace_back("}");
    function(model, "void", "join_round_flags", std::move(join), 0).parameters = "std::uint64_t slices";
    if (model.hierStateCut) {
        Code dirtyCheck{
            "const auto& flags = round_flags_[ccd];",
            "return " + (dirtyExpr.empty() ? std::string("false") : dirtyExpr) + ";"
        };
        auto& dirtyFn = function(model, "bool", "round_flags_dirty_ccd", std::move(dirtyCheck), 0);
        dirtyFn.parameters = "std::uint32_t ccd";
        dirtyFn.qualifiers = " noexcept";

        Code maskCheck{
            "const auto& flags = round_flags_[ccd];",
            "const bool anyDirty = " + (dirtyExpr.empty() ? std::string("false") : dirtyExpr) + ";",
            "return static_cast<std::uint8_t>((anyDirty ? 1U : 0U) | (flags.need_event_ ? 2U : 0U));"
        };
        auto& maskFn = function(model, "std::uint8_t", "round_flags_mask_ccd", std::move(maskCheck), 0);
        maskFn.parameters = "std::uint32_t ccd";
        maskFn.qualifiers = " noexcept";

        auto& clearFn = function(model, "void", "clear_round_flags", {"round_flags_.fill({});"}, 0);
        clearFn.qualifiers = " noexcept";
    }
    // Under legacy 1-level StateCut, cacheGroup holds the one-based slice id until
    // round_flags_ bindings are resolved, then remaps to CCD text group.
    // Under HierStateCut, cacheGroup already holds the one-based physical CCD id (1..P),
    // giving each physical CCD its own L3-local round_flags_[p] (written via atomic Sync<true>)
    // while preserving full intra-CCD shareBodies() cohort sharing.
    const auto count = shape.activity.transfers->workers.size();
    for (auto& fn : model.functions) {
        if (!fn.cacheGroup) continue;
        std::string bindings;
        roundFields(shape.activity, [&](std::string name, unsigned) {
            if (std::ranges::any_of(fn.statements, [&](const auto& line) { return line.code.find(name) != std::string::npos; }))
                bindings += "[[maybe_unused]] auto& " + name + " = round_flags_[" + to_string(fn.cacheGroup - 1) + "]." + name + ";\n";
        });
        if (!bindings.empty()) fn.statements.insert(fn.statements.begin(), std::move(bindings));
        if (model.cacheGroups == 1)
            fn.cacheGroup = 0;
        else if (!model.hierStateCut)
            fn.cacheGroup = 1 + (fn.cacheGroup - 1) * model.cacheGroups / count;
    }
}
} // namespace wolvrix::lib::transform::emit::skeleton_detail
