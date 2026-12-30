#pragma once

#include "core/wolvrix.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/grhsim-simplify/simplify.hpp"
#include "../../core/checkpoint-input.hpp"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <unordered_map>

namespace wolvrix::lib::transform::simplify {

class ShareCheckpoint {
    using OperationId = core::OperationId;
    static constexpr uint32_t magic = 0x43534501;
    static constexpr uint32_t missing = UINT32_MAX;

    struct Anchor {
        uint32_t low;
        uint32_t high;
        uint32_t ordinal;

        uint64_t key() const { return (uint64_t{high} << 32) | low; }
    };
    static_assert(sizeof(Anchor) == 12);

    const core::Graph& graph_;
    std::size_t threads_;
    std::filesystem::path directory_;
    std::vector<Anchor> anchors_;
    std::vector<uint32_t> ordinal_;

public:
    ShareCheckpoint(const core::Graph& graph, const char* directory, std::size_t threads)
        : graph_(graph), threads_(threads) {
        if (!directory) return;
        const auto operations = graph.operations();
        if (operations.empty() || operations.size() >= missing) return;
        directory_ = directory;
        ordinal_.resize(static_cast<std::size_t>(operations.back().index) + 1);
        for (uint32_t index = 0; index < operations.size(); ++index) {
            const auto operation = operations[index];
            ordinal_[operation.index] = index;
            if (graph.opKind(operation) != dialect::grh::op::registerDecl) continue;
            const auto symbol = graph.operationSymbol(operation);
            if (!symbol.valid()) continue;
            const uint64_t key = std::hash<std::string_view>{}(graph.symbolText(symbol));
            anchors_.push_back({static_cast<uint32_t>(key), static_cast<uint32_t>(key >> 32), index});
        }
    }

    std::vector<uint32_t> restore(std::span<const OperationId> order) const {
        if (directory_.empty()) return {};
        const auto start = std::chrono::steady_clock::now();
        const core::detail::CheckpointInput file(directory_ / "previous.cse");
        auto bytes = file.bytes();
        uint32_t header[3];
        if (bytes.size() < sizeof(header)) return {};
        std::memcpy(header, bytes.data(), sizeof(header));
        bytes.remove_prefix(sizeof(header));
        const std::size_t count = header[1];
        const std::size_t anchorCount = header[2];
        if (header[0] != magic || anchorCount > count || count > 2 * order.size() ||
            bytes.size() != anchorCount * sizeof(Anchor) + count * sizeof(uint32_t)) return {};
        std::unordered_map<uint64_t, uint32_t> prior;
        prior.reserve(anchorCount);
        for (std::size_t index = 0; index < anchorCount; ++index) {
            Anchor anchor;
            std::memcpy(&anchor, bytes.data(), sizeof(anchor));
            bytes.remove_prefix(sizeof(anchor));
            prior.emplace(anchor.key(), anchor.ordinal);
        }
        std::vector<uint32_t> rank(order.size());
        parallelFor(order.size(), threads_, [&](std::size_t index) {
            rank[ordinal_[order[index].index]] = index;
        });
        std::vector<uint32_t> translated(count, missing);
        auto next = anchors_.begin();
        int64_t delta = 0;
        for (uint32_t index = 0; index < rank.size(); ++index) {
            if (next != anchors_.end() && next->ordinal == index) {
                if (const auto found = prior.find(next->key()); found != prior.end())
                    delta = static_cast<int64_t>(found->second) - index;
                ++next;
            }
            const auto old = static_cast<uint64_t>(index + delta);
            if (old < count) translated[old] = rank[index];
        }
        std::vector<uint32_t> hints(order.size(), missing);
        parallelFor(count, threads_, [&](std::size_t index) {
            uint32_t target;
            std::memcpy(&target, bytes.data() + index * sizeof(target), sizeof(target));
            if (target < count && translated[index] != missing && translated[target] < translated[index])
                hints[translated[index]] = translated[target];
        });
        std::cerr << "grhsim: mapped and relocated " << file.bytes().size() << " CSE bytes in "
                  << std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() << " s\n";
        return hints;
    }

    void save(std::span<const core::ValueId> aliases) const {
        if (directory_.empty()) return;
        const auto start = std::chrono::steady_clock::now();
        const auto operations = graph_.operations();
        std::vector<uint32_t> targets(operations.size(), missing);
        parallelFor(operations.size(), threads_, [&](std::size_t index) {
            const auto results = graph_.opResults(operations[index]);
            if (results.size() != 1) return;
            auto representative = aliases[results.front().index];
            if (!representative) return;
            while (aliases[representative.index]) representative = aliases[representative.index];
            targets[index] = ordinal_[graph_.valueDef(representative).index];
        });
        const uint32_t header[] = {magic, static_cast<uint32_t>(targets.size()), static_cast<uint32_t>(anchors_.size())};
        std::ofstream stream;
        stream.exceptions(std::ios::badbit | std::ios::failbit);
        stream.open(directory_ / "share.cse", std::ios::binary);
        stream.write(reinterpret_cast<const char*>(header), sizeof(header));
        stream.write(reinterpret_cast<const char*>(anchors_.data()), anchors_.size() * sizeof(Anchor));
        stream.write(reinterpret_cast<const char*>(targets.data()), targets.size() * sizeof(uint32_t));
        stream.close();
        std::cerr << "grhsim: packed and wrote " << targets.size() << " CSE records in "
                  << std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() << " s\n";
    }
};

}
