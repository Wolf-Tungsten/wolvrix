#include "core/generation_options.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>

namespace wolvrix::lib::core {
namespace {

thread_local const GenerationOptions* activeOptions = nullptr;

enum class Kind { Boolean, Unsigned, Fraction, Choice, Text };

struct Definition {
    std::string_view key;
    Kind kind;
    std::string_view choices = {};
    std::uint64_t minimum = 0;
    std::uint64_t maximum = UINT64_MAX;
};

constexpr Definition definitions[] = {
    {"accumulate-bank", Kind::Boolean},
    {"array-no-cut-bits", Kind::Unsigned},
    {"bindings", Kind::Text},
    {"bitplane-stats", Kind::Boolean},
    {"commit-placement", Kind::Choice, "auto compact distributed serial"},
    {"counts-prefix", Kind::Text},
    {"counts-stride", Kind::Unsigned, {}, 1},
    {"coverage", Kind::Text},
    {"coverage-modules", Kind::Text},
    {"coverage-skip-module", Kind::Text},
    {"deep-trace", Kind::Boolean},
    {"direct-fast", Kind::Boolean},
    {"dynamic-nba-mask", Kind::Boolean},
    {"early-release-max-splits", Kind::Unsigned},
    {"early-release-split", Kind::Boolean},
    {"early-tickets", Kind::Boolean},
    {"emit-cal-map", Kind::Text},
    {"emit-state-trace", Kind::Boolean},
    {"emit-warmstart-dag", Kind::Text},
    {"flatten-profile", Kind::Boolean},
    {"force-pull-lines", Kind::Boolean},
    {"fsms", Kind::Text},
    {"guard-shared-stores", Kind::Unsigned},
    {"guarded-groups", Kind::Boolean},
    {"hide-underscore", Kind::Boolean},
    {"hier-b2-summary-filter", Kind::Boolean},
    {"hier-hot-plan", Kind::Boolean},
    {"hier-islands", Kind::Unsigned},
    {"hier-pairing", Kind::Choice, "identity auto"},
    {"hier-repcut", Kind::Boolean},
    {"hier-shadow", Kind::Boolean},
    {"history", Kind::Boolean},
    {"hot-classify", Kind::Boolean},
    {"hot-min-direct-prob", Kind::Fraction},
    {"hot-plain-remote-toggle", Kind::Fraction},
    {"hot-tage-damp", Kind::Fraction},
    {"ingest-incremental-dir", Kind::Text},
    {"ingest-incremental-local", Kind::Boolean},
    {"ingest-profile", Kind::Boolean},
    {"ingest-prune-nodes", Kind::Boolean},
    {"ingest-transaction-dir", Kind::Text},
    {"island-clone", Kind::Boolean},
    {"island-clone-budget", Kind::Fraction},
    {"island-clone-max-depth", Kind::Unsigned},
    {"island-clone-max-ops", Kind::Unsigned},
    {"island-clone-topk", Kind::Unsigned},
    {"island-scenario-sched", Kind::Boolean},
    {"island-tasks-per-core", Kind::Unsigned},
    {"joint-cover-audit", Kind::Boolean},
    {"legacy-nba-mode", Kind::Choice, "auto compact root"},
    {"mtask-debug", Kind::Boolean},
    {"mtask-hier", Kind::Boolean},
    {"mtask-inter-ratio", Kind::Unsigned, {}, 1, 64},
    {"mtask-target-tasks", Kind::Unsigned, {}, 0, 65536},
    {"nets", Kind::Text},
    {"p10-cp-squeeze", Kind::Boolean},
    {"p2-commit-balance", Kind::Boolean},
    {"p8-joint-cover", Kind::Boolean},
    {"p8-local-reduce", Kind::Boolean},
    {"p8-local-reduce-min", Kind::Unsigned, {}, 2},
    {"p8-shannon-cold-cost", Kind::Unsigned, {}, 4},
    {"p8-shannon-exit", Kind::Boolean},
    {"p8-shannon-mask-cost", Kind::Unsigned, {}, 4},
    {"p8-shannon-min-cost", Kind::Unsigned, {}, 4},
    {"p8-shannon-shared-cost", Kind::Unsigned, {}, 4},
    {"p8-shannon-two-min", Kind::Unsigned, {}, 4},
    {"parallel-nba-min-states", Kind::Unsigned},
    {"partition-activity-reserve-private", Kind::Boolean},
    {"partition-expression-capacity", Kind::Boolean},
    {"partition-max-guard-group-states", Kind::Unsigned},
    {"partition-require-publication-saving", Kind::Boolean},
    {"partition-scalar-state-read-localization", Kind::Boolean},
    {"partition-split-shared", Kind::Boolean},
    {"partition-split-shared-budget", Kind::Fraction},
    {"partition-split-shared-census", Kind::Boolean},
    {"phase-timing", Kind::Boolean},
    {"producer-first-lanes", Kind::Boolean},
    {"profile-branch-hints", Kind::Boolean},
    {"progsynth-array-copy", Kind::Boolean},
    {"progsynth-array-loop", Kind::Boolean},
    {"progsynth-array-loop-stats", Kind::Boolean},
    {"progsynth-balanced-pe", Kind::Boolean},
    {"progsynth-bitpack", Kind::Boolean},
    {"progsynth-decode-dict", Kind::Boolean},
    {"progsynth-decode-dict-min-instances", Kind::Unsigned},
    {"progsynth-discrete-pop", Kind::Boolean},
    {"progsynth-fold-onehot-lut", Kind::Boolean},
    {"progsynth-idiom-cost", Kind::Boolean},
    {"progsynth-log-stats", Kind::Boolean},
    {"progsynth-matrix", Kind::Boolean},
    {"progsynth-memcpy-loop", Kind::Boolean},
    {"progsynth-ohtouint", Kind::Boolean},
    {"progsynth-p10-arr-bypass", Kind::Boolean},
    {"progsynth-p10-bitint-extract", Kind::Boolean},
    {"progsynth-p10-dotor-table", Kind::Boolean},
    {"progsynth-p10-sat2-bank", Kind::Boolean},
    {"progsynth-p10-shared-unswitch", Kind::Boolean},
    {"progsynth-p11-multi-chg", Kind::Boolean},
    {"progsynth-p11-wide-vec-pub", Kind::Boolean},
    {"progsynth-p12-bitint-byte-pub", Kind::Boolean},
    {"progsynth-p12-bulk-fuse", Kind::Boolean},
    {"progsynth-p13-cam", Kind::Boolean},
    {"progsynth-p13-frame-dotor", Kind::Boolean},
    {"progsynth-p13-pack72", Kind::Boolean},
    {"progsynth-p13-unpack", Kind::Boolean},
    {"progsynth-p15-pla", Kind::Boolean},
    {"progsynth-p15-slp", Kind::Boolean},
    {"progsynth-p15-stats", Kind::Boolean},
    {"progsynth-p8-crossbar", Kind::Boolean},
    {"progsynth-p8-predicate", Kind::Boolean},
    {"progsynth-p8-rearm-coalesce", Kind::Boolean},
    {"progsynth-p8-shared-mask", Kind::Boolean},
    {"progsynth-p8-sparse-write", Kind::Boolean},
    {"progsynth-p8-stats", Kind::Boolean},
    {"progsynth-p8-tile-lowbit", Kind::Boolean},
    {"progsynth-p8-vector-nz", Kind::Boolean},
    {"progsynth-p82-dotor", Kind::Boolean},
    {"progsynth-p82-prio", Kind::Boolean},
    {"progsynth-p9-counter", Kind::Boolean},
    {"progsynth-p9-guard-skip", Kind::Boolean},
    {"progsynth-p9-vec-pub", Kind::Boolean},
    {"progsynth-p9-zerofill", Kind::Boolean},
    {"progsynth-pack56", Kind::Boolean},
    {"progsynth-pop-matrix", Kind::Boolean},
    {"progsynth-prio3-gate", Kind::Boolean},
    {"progsynth-revcopy", Kind::Boolean},
    {"progsynth-route-coalesce", Kind::Boolean},
    {"progsynth-sat2-update", Kind::Boolean},
    {"progsynth-seg-tile", Kind::Boolean},
    {"progsynth-shared-hist", Kind::Boolean},
    {"progsynth-shared-perm", Kind::Boolean},
    {"progsynth-small-ctz", Kind::Boolean},
    {"progsynth-unpack64", Kind::Boolean},
    {"progsynth-w16-guarded-cone", Kind::Boolean},
    {"progsynth-wide-bytenz", Kind::Boolean},
    {"pull-cl-balance", Kind::Choice, "off 0 ccd global cap"},
    {"pull-cl-cap-pct", Kind::Unsigned, {}, 100, 1000},
    {"pull-defer-hi", Kind::Boolean},
    {"pull-edges", Kind::Boolean},
    {"pull-fast-list", Kind::Boolean},
    {"pull-pref-dist", Kind::Unsigned, {}, 2, 16},
    {"pull-ring", Kind::Choice, "lane pair quad ccd none 0"},
    {"repcut-companion-cost", Kind::Boolean},
    {"repcut-cp-aware", Kind::Boolean},
    {"repcut-phys-aux", Kind::Boolean},
    {"repcut-physical-cost", Kind::Boolean},
    {"repcut-shadow-cost", Kind::Boolean},
    {"route-coalesce", Kind::Boolean},
    {"save-island-assign", Kind::Text},
    {"selective-nba-budget", Kind::Unsigned, {}, 0, 100000},
    {"selective-nba-fanout-cap", Kind::Unsigned},
    {"selective-nba-mode", Kind::Choice, "0 off 1 depth44 war-hub cp-weighted weighted-cp"},
    {"selective-nba-war-cap", Kind::Unsigned, {}, 0, 100000},
    {"semantic-degree-one", Kind::Choice, "off strict coarse"},
    {"semantic-degree-one-raw-max", Kind::Unsigned},
    {"shadow-delta-bank", Kind::Boolean},
    {"share-incremental-dir", Kind::Text},
    {"snapshot", Kind::Boolean},
    {"sparse-nba", Kind::Boolean},
    {"sparse-nba-change-filter", Kind::Boolean},
    {"sparse-nba-emit", Kind::Boolean},
    {"sparse-state-align", Kind::Choice, "0 none lane ccd"},
    {"static-predef-dump", Kind::Text},
    {"static-predef-l1", Kind::Boolean},
    {"static-predef-l2", Kind::Boolean},
    {"static-predef-observe", Kind::Boolean},
    {"static-predef-w2-activity", Kind::Boolean},
    {"static-predef-w2-refine", Kind::Boolean},
    {"static-predef-w2-split", Kind::Boolean},
    {"structure-cross-values", Kind::Boolean},
    {"structure-examples", Kind::Text},
    {"structure-instance-phases", Kind::Text},
    {"structure-instances", Kind::Text},
    {"structure-phases", Kind::Text},
    {"trace-limits", Kind::Choice, "mixed sv"},
    {"track-provenance", Kind::Boolean},
    {"w13-local-nba", Kind::Choice, "off quiescent QUIESCENT"},
    {"w13-local-nba-budget", Kind::Unsigned},
    {"w13-local-nba-island-cap", Kind::Unsigned},
    {"w13-local-or-direct", Kind::Boolean},
    {"w13-phantom-war", Kind::Boolean},
    {"w13-publication-planes", Kind::Choice, "2 3 4 auto"},
    {"w13-tree-max-bytes", Kind::Unsigned},
    {"w13-tree-max-values", Kind::Unsigned},
    {"w13-tree-min-ticks", Kind::Unsigned},
    {"w13-tree-split", Kind::Unsigned},
    {"w15-post-b1-split", Kind::Boolean},
    {"w15-sink-split", Kind::Boolean},
    {"w15-tree-r2-split", Kind::Boolean},
    {"war-pre-budget", Kind::Unsigned},
    {"war-pre-fanout", Kind::Unsigned},
    {"war-sparse-only", Kind::Boolean},
    {"warmstart-allow-coloc", Kind::Boolean},
    {"warmstart-islands", Kind::Text},
    {"warmstart-max-export-growth", Kind::Fraction},
    {"warmstart-max-moves", Kind::Unsigned, {}, 0, 200000},
    {"warmstart-max-oprep-growth", Kind::Fraction},
    {"warmstart-max-rbits-growth", Kind::Fraction},
    {"warmstart-profile", Kind::Text},
    {"warmstart-target-ratio-pct", Kind::Unsigned, {}, 100, 200},
    {"waveform", Kind::Boolean},
    {"wordmatch-debug", Kind::Boolean},
};

static_assert(std::ranges::is_sorted(definitions, {}, &Definition::key));

bool valid(const Definition& definition, std::string_view value) {
    if (value.empty() || value.find('\0') != value.npos) return false;
    const auto* end = value.data() + value.size();
    switch (definition.kind) {
    case Kind::Boolean:
        return value == "0" || value == "1";
    case Kind::Unsigned: {
        std::uint64_t number = 0;
        const auto result = std::from_chars(value.data(), end, number);
        return result.ec == std::errc{} && result.ptr == end &&
               number >= definition.minimum && number <= definition.maximum;
    }
    case Kind::Fraction: {
        double number = 0;
        const auto result = std::from_chars(value.data(), end, number);
        return result.ec == std::errc{} && result.ptr == end && std::isfinite(number) &&
               number >= 0 && number <= 1;
    }
    case Kind::Choice: {
        auto choices = definition.choices;
        while (!choices.empty()) {
            const auto split = choices.find(' ');
            if (choices.substr(0, split) == value) return true;
            if (split == choices.npos) break;
            choices.remove_prefix(split + 1);
        }
        return false;
    }
    case Kind::Text:
        return true;
    }
    return false;
}

}

bool GenerationOptions::parse(std::string_view argument, std::string& error) {
    constexpr std::string_view prefix = "-gen-";
    const auto separator = argument.find('=');
    if (!argument.starts_with(prefix) || separator == argument.npos) {
        error = "Expected -gen-name=value";
        return false;
    }
    const auto key = argument.substr(prefix.size(), separator - prefix.size());
    const auto value = argument.substr(separator + 1);
    const auto definition = std::ranges::lower_bound(definitions, key, {}, &Definition::key);
    if (definition == std::end(definitions) || definition->key != key) {
        error = "Unknown generation option: -gen-" + std::string(key);
        return false;
    }
    if (!valid(*definition, value)) {
        error = "Invalid value for -gen-" + std::string(key);
        return false;
    }
    if (!values_.emplace(key, value).second) {
        error = "Duplicate generation option: -gen-" + std::string(key);
        return false;
    }
    return true;
}

const char* GenerationOptions::find(std::string_view key) const noexcept {
    const auto found = values_.find(key);
    return found == values_.end() ? nullptr : found->second.c_str();
}

GenerationScope::GenerationScope(const GenerationOptions* options) noexcept : previous_(activeOptions) {
    activeOptions = options;
}

GenerationScope::~GenerationScope() {
    activeOptions = previous_;
}

const GenerationOptions* GenerationScope::current() noexcept {
    return activeOptions;
}

std::size_t generationSize(std::string_view key, std::size_t fallback) noexcept {
    if (const auto* value = generationOption(key)) {
        const std::string_view text(value);
        std::size_t number = 0;
        const auto result = std::from_chars(text.data(), text.data() + text.size(), number);
        if (result.ec == std::errc{}) return number;
    }
    return fallback;
}

double generationFraction(std::string_view key, double fallback) noexcept {
    if (const auto* value = generationOption(key)) {
        const std::string_view text(value);
        double number = 0;
        const auto result = std::from_chars(text.data(), text.data() + text.size(), number);
        if (result.ec == std::errc{}) return number;
    }
    return std::clamp(fallback, 0.0, 1.0);
}

}
