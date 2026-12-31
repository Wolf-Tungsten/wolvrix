#pragma once

#include <string_view>

namespace wolvrix::lib::transform::emit {

inline constexpr std::string_view coverageRuntimeHeader = R"GRHSIM(
#ifndef WOLVRIX_GRHSIM_GENERATED_COVERAGE_HPP
#define WOLVRIX_GRHSIM_GENERATED_COVERAGE_HPP
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <map>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace grh_runtime {
class Coverage {
    struct Machine {
        std::map<std::uint64_t, std::uint64_t> visits;
        std::map<std::pair<std::uint64_t, std::uint64_t>, std::uint64_t> arcs;
        std::vector<std::uint64_t> expected;
        std::uint64_t last{};
        bool valid{};

        void visit(std::uint64_t value) {
            ++visits[value];
            if (valid && last != value) ++arcs[{last, value}];
            last = value;
            valid = true;
        }
        void clear() {
            visits.clear();
            for (auto code : expected) visits.emplace(code, 0);
            arcs.clear();
            valid = false;
        }
    };
    struct Site {
        const char* label{};
        std::uint64_t hits{};
        std::unique_ptr<Machine> machine;
    };
    std::vector<Site> sites_;
    struct Toggle {
        std::string_view label;
        std::vector<std::uint64_t> previous, hits;
        bool valid = false;
    };
    std::vector<Toggle> toggles_;
public:
    void defineToggle(const char* label, std::size_t width, std::size_t words) {
        auto& t = toggles_.emplace_back();
        t.label = label;
        t.previous.resize(words);
        t.hits.resize(2 * width);
    }
    // One baseline per signal. Compare whole words, touching only changed bits.
    template<std::size_t Width, class T>
    void toggle(std::size_t index, const T& value, std::size_t lane = 0) {
        auto& t = toggles_[index];
        for (std::size_t lo = 0; lo < Width; lo += 64) {
            auto& prior = t.previous[lane * ((Width + 63) / 64) + lo / 64];
            auto word = static_cast<std::uint64_t>(value >> lo);
            if (Width - lo < 64) word &= UINT64_MAX >> (64 - (Width - lo));
            auto changed = t.valid ? prior ^ word : 0;
            prior = word;
            while (changed) {
                auto bit = std::countr_zero(changed);
                ++t.hits[2 * (lane * Width + lo + bit) + ((word >> bit) & 1)];
                changed &= changed - 1;
            }
        }
        if (2 * (lane + 1) * Width == t.hits.size()) t.valid = true;
    }
    void define(std::size_t index, const char* name,
                std::initializer_list<std::uint64_t> states = {}) {
        if (index >= sites_.size()) sites_.resize(index + 1);
        auto& site = sites_[index];
        site.label = name;
        if (states.size()) {
            site.machine = std::make_unique<Machine>();
            site.machine->expected.assign(states);
            site.machine->clear();
        }
    }
    void count(std::size_t index, bool hit) { sites_[index].hits += hit; }
    void visit(std::size_t index, std::uint64_t value) { sites_[index].machine->visit(value); }
    void discontinue() {
        for (auto& t : toggles_) t.valid = false;
        for (auto& site : sites_) if (site.machine) site.machine->valid = false;
    }
    void clear() {
        for (auto& t : toggles_) {
            std::fill(t.hits.begin(), t.hits.end(), 0);
            t.valid = false;
        }
        for (auto& site : sites_) {
            site.hits = 0;
            if (site.machine) site.machine->clear();
        }
    }
    void write(const char* path) const {
        if (!path || !*path) throw std::invalid_argument("missing GRHSIM coverage path");
        std::ofstream out;
        out.exceptions(std::ios::badbit | std::ios::failbit);
        out.open(path);
        out << "site\tkind\tsource\tarm\tinstance\tfrom\tto\thits\n";
        for (std::size_t i = 0; i < sites_.size(); ++i) {
            const auto& site = sites_[i];
            if (!site.label) continue;
            if (!site.machine) {
                out << i << '\t' << site.label;
                if (!std::string_view(site.label).starts_with("unavailable-")) out << "\t-";
                out << "\t-\t" << site.hits << '\n';
                continue;
            }
            for (const auto& [state, hits] : site.machine->visits) {
                const auto& domain = site.machine->expected;
                out << i << '\t' << site.label << '\t' << state
                    << (std::find(domain.begin(), domain.end(), state) == domain.end() ? "\t?\t" : "\t-\t")
                    << hits << '\n';
            }
            for (const auto& [arc, hits] : site.machine->arcs)
                out << i << '\t' << site.label << '\t' << arc.first << '\t' << arc.second << '\t' << hits << '\n';
        }
        auto index = sites_.size();
        for (const auto& t : toggles_) {
            const auto cut = t.label.rfind('\t');
            for (std::size_t i = 0; i < t.hits.size(); ++i)
                out << index++ << '\t' << t.label.substr(0, cut) << '[' << i / 2 << ']'
                    << (i % 2 ? ":0->1" : ":1->0") << t.label.substr(cut) << "\t-\t-\t" << t.hits[i] << '\n';
        }
        out.close();
    }
};
} // namespace grh_runtime
#endif
)GRHSIM";

} // namespace wolvrix::lib::transform::emit
