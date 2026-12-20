#pragma once

#include <string_view>

namespace wolvrix::lib::transform::emit {

inline constexpr std::string_view coverageRuntimeHeader = R"GRHSIM(
#ifndef WOLVRIX_GRHSIM_GENERATED_COVERAGE_HPP
#define WOLVRIX_GRHSIM_GENERATED_COVERAGE_HPP
#include <algorithm>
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
public:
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
        for (auto& site : sites_) if (site.machine) site.machine->valid = false;
    }
    void clear() {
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
        out.close();
    }
};
} // namespace grh_runtime
#endif
)GRHSIM";

} // namespace wolvrix::lib::transform::emit
