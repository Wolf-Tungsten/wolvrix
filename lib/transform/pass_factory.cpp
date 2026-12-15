#include "transform/pass_factory.hpp"

#include "transform/accumulate_sink.hpp"
#include "transform/activity_schedule.hpp"
#include "transform/alias_analysis.hpp"
#include "transform/blackbox_guard.hpp"
#include "transform/comb_lane_pack.hpp"
#include "transform/comb_loop_elim.hpp"
#include "transform/clock_gate_fold.hpp"
#include "transform/common_expr.hpp"
#include "transform/constant_analysis.hpp"
#include "transform/dead_code_elim.hpp"
#include "transform/demo_stats.hpp"
#include "transform/hier_flatten.hpp"
#include "transform/expr_opt.hpp"
#include "transform/used_bits.hpp"
#include "transform/instance_inline.hpp"
#include "transform/latch_transparent_read.hpp"
#include "transform/mem_to_reg.hpp"
#include "transform/memory_init_check.hpp"
#include "transform/memory_read_retime.hpp"
#include "transform/memory_write_coalesce.hpp"
#include "transform/multidriven_guard.hpp"
#include "transform/mux_tree_fold.hpp"
#include "transform/predicate_set.hpp"
#include "transform/reg_to_mem.hpp"
#include "transform/register_write_normalize.hpp"
#include "transform/remove_singleton_state_axis.hpp"
#include "transform/repcut.hpp"
#include "transform/simplify.hpp"
#include "transform/slice_index_const.hpp"
#include "transform/split_nodes.hpp"
#include "transform/split_static_array.hpp"
#include "transform/pattern_detect.hpp"
#include "transform/strip_debug.hpp"
#include "transform/verify.hpp"
#include "transform/xmr_resolve.hpp"

#include <array>
#include <charconv>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace wolvrix::lib::transform
{

    std::string normalizePassName(std::string_view name)
    {
        std::string normalized(name);
        for (char &ch : normalized)
        {
            if (ch == '_')
            {
                ch = '-';
            }
        }
        return normalized;
    }

    std::vector<std::string> availableTransformPasses()
    {
        return {
            "accumulate-sink",
            "blackbox-guard",
            "comb-lane-pack",
            "comb-loop-elim",
            "clock-gate-fold",
            "dead-code-elim",
            "activity-schedule",
            "grh.verify",
            "expr-opt",
            "used-bits",
            "split-nodes",
            "constant-analysis",
            "alias-analysis",
            "pattern-detect",
            "common-expr",
            "latch-transparent-read",
            "memory-read-retime",
            "memory-write-coalesce",
            "slice-index-const",
            "remove-singleton-state-axis",
            "split-static-array",
            "multidriven-guard",
            "mux-tree-fold",
            "predicate-set",
            "reg-to-mem",
            "register-write-normalize",
            "hier-flatten",
            "instance-inline",
            "xmr-resolve",
            "memory-init-check",
            "mem-to-reg",
            "simplify",
            "stats",
            "strip-debug",
            "repcut",
        };
    }

    std::unique_ptr<core::Pass> makePass(std::string_view name,
                                   std::span<const std::string_view> args,
                                   std::string &error)
    {
        std::string normalized = normalizePassName(name);
        if (normalized == "accumulate-sink")
        {
            AccumulateSinkOptions options;
            for (const auto arg : args)
            {
                if (arg == "-mode=audit")
                    options.mode = AccumulateSinkOptions::Mode::Audit;
                else if (arg == "-mode=drop")
                    options.mode = AccumulateSinkOptions::Mode::Drop;
                else if (arg == "-mode=bank")
                    options.mode = AccumulateSinkOptions::Mode::Bank;
                else if (arg.starts_with("-report="))
                    options.reportPath = arg.substr(std::string_view("-report=").size());
                else if (arg.starts_with("-path="))
                    options.path = arg.substr(std::string_view("-path=").size());
                else
                {
                    error = "unknown accumulate-sink option: " + std::string(arg);
                    return nullptr;
                }
            }
            return std::make_unique<AccumulateSinkPass>(std::move(options));
        }
        if (normalized == "predicate-set")
        {
            PredicateSetOptions options;
            if (!args.empty())
            {
                if (args.size() != 2 || args.front() != "-semantics" ||
                    (args[1] != "2state" && args[1] != "4state"))
                {
                    error = "predicate-set expects -semantics 2state or -semantics 4state";
                    return nullptr;
                }
                options.twoState = args[1] == "2state";
            }
            return std::make_unique<PredicateSetPass>(options);
        }
        if (normalized == "comb-lane-pack")
        {
            CombLanePackOptions options;
            using SizeOption = std::pair<std::string_view, std::size_t CombLanePackOptions::*>;
            using BoolOption = std::pair<std::string_view, bool CombLanePackOptions::*>;
            static constexpr std::array sizes{
                SizeOption{"-min-group-size", &CombLanePackOptions::minGroupSize},
                SizeOption{"-max-group-size", &CombLanePackOptions::maxGroupSize},
                SizeOption{"-min-packed-width", &CombLanePackOptions::minPackedWidth},
                SizeOption{"-max-packed-width", &CombLanePackOptions::maxPackedWidth},
                SizeOption{"-max-tree-nodes", &CombLanePackOptions::maxTreeNodes},
                SizeOption{"-max-root-gap", &CombLanePackOptions::maxRootGap},
            };
            static constexpr std::array flags{
                BoolOption{"-require-declared-roots", &CombLanePackOptions::requireDeclaredRoots},
                BoolOption{"-enable-declared-roots", &CombLanePackOptions::enableDeclaredRoots},
                BoolOption{"-enable-storage-data-roots", &CombLanePackOptions::enableStorageDataRoots},
                BoolOption{"-enable-mux", &CombLanePackOptions::enableMux},
                BoolOption{"-skip-accumulate-sinks", &CombLanePackOptions::skipAccumulateSinks},
                BoolOption{"-run-dce", &CombLanePackOptions::runDce},
            };
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const auto argument = args[i];
                const auto equals = argument.find('=');
                const auto name = argument.substr(0, equals);
                const auto size = std::ranges::find(sizes, name, &SizeOption::first);
                const auto flag = std::ranges::find(flags, name, &BoolOption::first);
                if (size == sizes.end() && flag == flags.end() &&
                    name != "-output-key" && name != "-semantics")
                {
                    error = "Unknown comb-lane-pack option: " + std::string(argument);
                    return nullptr;
                }
                if (equals == std::string_view::npos && i + 1 == args.size())
                {
                    error = std::string(name) + " expects a value";
                    return nullptr;
                }
                const auto value = equals == std::string_view::npos ? args[++i] : argument.substr(equals + 1);
                if (size != sizes.end())
                {
                    auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(),
                                                     options.*(size->second));
                    if (ec == std::errc{} && end == value.data() + value.size())
                        continue;
                }
                else if (flag != flags.end())
                {
                    if (value == "true" || value == "1" || value == "on")
                    {
                        options.*(flag->second) = true;
                        continue;
                    }
                    if (value == "false" || value == "0" || value == "off")
                    {
                        options.*(flag->second) = false;
                        continue;
                    }
                }
                else if (name == "-output-key")
                {
                    options.outputKey = value;
                    continue;
                }
                else if (value == "2state" || value == "4state")
                {
                    options.twoState = value == "2state";
                    continue;
                }
                error = "Invalid " + std::string(name) + " value: " + std::string(value);
                return nullptr;
            }
            return std::make_unique<CombLanePackPass>(std::move(options));
        }
        if (normalized == "expr-opt" || normalized == "used-bits" || normalized == "split-nodes" || normalized == "constant-analysis" ||
            normalized == "alias-analysis" || normalized == "pattern-detect" || normalized == "common-expr")
        {
            std::string top;
            std::string traceAliasMigrations;
            std::string traceInputSha256;
            bool twoState = false;
            const bool supportsSemantics = normalized != "alias-analysis" && normalized != "common-expr";
            for (const auto argument : args)
            {
                if (argument.starts_with("-top=")) top = argument.substr(5);
                else if (normalized == "alias-analysis" && argument.starts_with("-trace-alias-migrations="))
                    traceAliasMigrations = argument.substr(std::string_view("-trace-alias-migrations=").size());
                else if (normalized == "alias-analysis" && argument.starts_with("-trace-input-sha256="))
                    traceInputSha256 = argument.substr(std::string_view("-trace-input-sha256=").size());
                else if (supportsSemantics && argument == "-semantics=2state") twoState = true;
                else if (supportsSemantics && argument == "-semantics=4state") twoState = false;
                else { error = "Unknown " + normalized + " option: " + std::string(argument); return nullptr; }
            }
            if (normalized == "expr-opt") return std::make_unique<ExprOptPass>(ExprOptOptions{top, twoState});
            if (normalized == "used-bits") return std::make_unique<UsedBitsPass>(UsedBitsOptions{top, twoState});
            if (normalized == "split-nodes") return std::make_unique<SplitNodesPass>(SplitNodesOptions{top, twoState});
            if (normalized == "constant-analysis") return std::make_unique<ConstantAnalysisPass>(ConstantAnalysisOptions{top, twoState});
            if (normalized == "alias-analysis")
                return std::make_unique<AliasAnalysisPass>(AliasAnalysisOptions{
                    top, std::move(traceAliasMigrations), std::move(traceInputSha256)});
            if (normalized == "pattern-detect") return std::make_unique<PatternDetectPass>(PatternDetectOptions{top, twoState});
            if (normalized == "common-expr") return std::make_unique<CommonExprPass>(CommonExprOptions{top});
            throw std::logic_error("unreachable GRH transform factory branch");
        }
        if (normalized == "xmr-resolve")
        {
            if (!args.empty())
            {
                error = "xmr-resolve does not accept arguments";
                return nullptr;
            }
            return std::make_unique<XmrResolvePass>();
        }
        if (normalized == "multidriven-guard")
        {
            if (!args.empty())
            {
                error = "multidriven-guard does not accept arguments";
                return nullptr;
            }
            return std::make_unique<MultiDrivenGuardPass>();
        }
        if (normalized == "mux-tree-fold")
        {
            if (args.size() == 1 && args[0] == "-guarded-writes=2state")
                return std::make_unique<MuxTreeFoldPass>(true);
            if (!args.empty())
            {
                error = "mux-tree-fold accepts only -guarded-writes=2state";
                return nullptr;
            }
            return std::make_unique<MuxTreeFoldPass>();
        }
        if (normalized == "register-write-normalize")
        {
            bool twoState = false;
            bool foldScalarWrites = false;
            for (const std::string_view arg : args) {
                if (arg == "-semantics=2state") twoState = true;
                else if (arg == "-fold-scalar-writes") foldScalarWrites = true;
                else {
                    error = "unknown register-write-normalize option: " + std::string(arg);
                    return nullptr;
                }
            }
            if (!twoState) {
                error = "register-write-normalize requires -semantics=2state";
                return nullptr;
            }
            using Mode = RegisterWriteNormalizePass::Mode;
            return std::make_unique<RegisterWriteNormalizePass>(twoState,
                foldScalarWrites ? Mode::FoldScalarWrites : Mode::ExtractGuards);
        }
        if (normalized == "blackbox-guard")
        {
            if (!args.empty())
            {
                error = "blackbox-guard does not accept arguments";
                return nullptr;
            }
            return std::make_unique<BlackboxGuardPass>();
        }
        if (normalized == "grh.verify")
        {
            if (!args.empty())
            {
                error = "grh.verify does not accept arguments";
                return nullptr;
            }
            return std::make_unique<GrhVerifyPass>();
        }
        if (normalized == "slice-index-const")
        {
            if (!args.empty())
            {
                error = "slice-index-const does not accept arguments";
                return nullptr;
            }
            return std::make_unique<SliceIndexConstPass>();
        }
        if (normalized == "hier-flatten")
        {
            HierFlattenOptions options;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string_view arg = args[i];
                if (arg == "-preserve-modules")
                {
                    options.preserveFlattenedModules = true;
                }
                else if (arg == "-threads" || arg.starts_with("-threads="))
                {
                    std::string_view value;
                    if (arg == "-threads") {
                        if (++i >= args.size()) { error = "-threads expects a value"; return nullptr; }
                        value = args[i];
                    } else value = arg.substr(std::string_view("-threads=").size());
                    std::size_t threads = 0;
                    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), threads);
                    if (value.empty() || parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()) {
                        error = "-threads expects a non-negative integer";
                        return nullptr;
                    }
                    options.numThreads = threads;
                }
                else if (arg == "-sym-protect" || arg.starts_with("-sym-protect="))
                {
                    std::string_view value;
                    if (arg == "-sym-protect")
                    {
                        if (i + 1 >= args.size())
                        {
                            error = "-sym-protect expects a value";
                            return nullptr;
                        }
                        value = args[++i];
                    }
                    else
                    {
                        value = arg.substr(std::string_view("-sym-protect=").size());
                    }
                    if (value == "all")
                    {
                        options.symProtect = HierFlattenOptions::SymProtectMode::All;
                    }
                    else if (value == "hierarchy")
                    {
                        options.symProtect = HierFlattenOptions::SymProtectMode::Hierarchy;
                    }
                    else if (value == "stateful")
                    {
                        options.symProtect = HierFlattenOptions::SymProtectMode::Stateful;
                    }
                    else if (value == "none")
                    {
                        options.symProtect = HierFlattenOptions::SymProtectMode::None;
                    }
                    else
                    {
                        error = "unknown -sym-protect mode";
                        return nullptr;
                    }
                }
                else
                {
                    error = "unknown hier-flatten option";
                    return nullptr;
                }
            }
            return std::make_unique<HierFlattenPass>(options);
        }
        if (normalized == "instance-inline")
        {
            InstanceInlineOptions options;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string_view arg = args[i];
                if (arg == "-path")
                {
                    if (i + 1 >= args.size())
                    {
                        error = "-path expects a value";
                        return nullptr;
                    }
                    options.path = std::string(args[++i]);
                }
                else if (arg.starts_with("-path="))
                {
                    options.path = std::string(arg.substr(std::string_view("-path=").size()));
                }
                else
                {
                    error = "unknown instance-inline option";
                    return nullptr;
                }
            }
            if (options.path.empty())
            {
                error = "instance-inline requires -path";
                return nullptr;
            }
            return std::make_unique<InstanceInlinePass>(options);
        }
        if (normalized == "activity-schedule")
        {
            ActivityScheduleOptions options;
            constexpr std::pair<std::string_view, bool ActivityScheduleOptions::*> eventRegionOptions[] = {
                {"-event-regions", &ActivityScheduleOptions::eventRegions},
                {"-event-regions-shared", &ActivityScheduleOptions::eventRegionsShared},
                {"-event-regions-shared-cost-guard", &ActivityScheduleOptions::eventRegionsSharedCostGuard},
                {"-event-regions-shared-cycle-refinement", &ActivityScheduleOptions::eventRegionsSharedCycleRefinement},
                {"-event-regions-shared-connected", &ActivityScheduleOptions::eventRegionsSharedConnected},
            };
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string_view arg = args[i];
                auto parseStringArg = [&](std::string_view name, std::string &out) -> bool {
                    if (i + 1 >= args.size())
                    {
                        error = std::string(name) + " expects a value";
                        return false;
                    }
                    out = std::string(args[++i]);
                    return true;
                };
                auto parseSizeArg = [&](std::string_view name, std::size_t &out) -> bool {
                    if (i + 1 >= args.size())
                    {
                        error = std::string(name) + " expects a value";
                        return false;
                    }
                    try
                    {
                        out = static_cast<std::size_t>(std::stoull(std::string(args[++i])));
                    }
                    catch (const std::exception &)
                    {
                        error = std::string("invalid ") + std::string(name) + " value";
                        return false;
                    }
                    return true;
                };
                auto parseBoolValue = [&](std::string_view name, std::string_view text, bool &out) -> bool {
                    if (text == "true" || text == "1" || text == "on")
                    {
                        out = true;
                        return true;
                    }
                    if (text == "false" || text == "0" || text == "off")
                    {
                        out = false;
                        return true;
                    }
                    error = std::string("invalid ") + std::string(name) + " value";
                    return false;
                };
                auto parseBoolArg = [&](std::string_view name, bool &out) -> bool {
                    if (i + 1 >= args.size())
                    {
                        error = std::string(name) + " expects a value";
                        return false;
                    }
                    return parseBoolValue(name, args[++i], out);
                };

                if (arg == "-path")
                {
                    if (!parseStringArg("-path", options.path))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-path="))
                {
                    options.path = std::string(arg.substr(std::string_view("-path=").size()));
                }
                else if (arg == "-max-op-in-compute-supernode" ||
                         arg == "-max-compute-node-in-compute-supernode")
                {
                    if (!parseSizeArg(arg, options.maxOpInComputeSupernode))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-max-op-in-compute-supernode="))
                {
                    try
                    {
                        options.maxOpInComputeSupernode = static_cast<std::size_t>(std::stoull(std::string(
                            arg.substr(std::string_view("-max-op-in-compute-supernode=").size()))));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -max-op-in-compute-supernode value";
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-max-compute-node-in-compute-supernode="))
                {
                    try
                    {
                        options.maxOpInComputeSupernode = static_cast<std::size_t>(std::stoull(std::string(
                            arg.substr(std::string_view("-max-compute-node-in-compute-supernode=").size()))));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -max-compute-node-in-compute-supernode value";
                        return nullptr;
                    }
                }
                else if (arg == "-max-op-in-compute-node")
                {
                    if (!parseSizeArg("-max-op-in-compute-node", options.maxOpInComputeNode))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-max-op-in-compute-node="))
                {
                    try
                    {
                        options.maxOpInComputeNode = static_cast<std::size_t>(
                            std::stoull(std::string(arg.substr(std::string_view("-max-op-in-compute-node=").size()))));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -max-op-in-compute-node value";
                        return nullptr;
                    }
                }
                else if (arg == "-max-op-in-commit-supernode")
                {
                    if (!parseSizeArg("-max-op-in-commit-supernode", options.maxOpInCommitSupernode))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-max-op-in-commit-supernode="))
                {
                    try
                    {
                        options.maxOpInCommitSupernode = static_cast<std::size_t>(std::stoull(std::string(
                            arg.substr(std::string_view("-max-op-in-commit-supernode=").size()))));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -max-op-in-commit-supernode value";
                        return nullptr;
                    }
                }
                else if (arg == "-local-shared-compute-max-fanout")
                {
                    if (!parseSizeArg("-local-shared-compute-max-fanout",
                                      options.localSharedComputeMaxFanout))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-local-shared-compute-max-fanout="))
                {
                    try
                    {
                        options.localSharedComputeMaxFanout = static_cast<std::size_t>(std::stoull(std::string(
                            arg.substr(std::string_view("-local-shared-compute-max-fanout=").size()))));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -local-shared-compute-max-fanout value";
                        return nullptr;
                    }
                }
                else if (arg == "-local-shared-compute-max-width")
                {
                    if (!parseSizeArg("-local-shared-compute-max-width",
                                      options.localSharedComputeMaxWidth))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-local-shared-compute-max-width="))
                {
                    try
                    {
                        options.localSharedComputeMaxWidth = static_cast<std::size_t>(std::stoull(std::string(
                            arg.substr(std::string_view("-local-shared-compute-max-width=").size()))));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -local-shared-compute-max-width value";
                        return nullptr;
                    }
                }
                else if (arg == "-enable-coarsen")
                {
                    if (!parseBoolArg("-enable-coarsen", options.enableCoarsen))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-enable-coarsen="))
                {
                    const std::string_view text = arg.substr(std::string_view("-enable-coarsen=").size());
                    if (text == "true" || text == "1" || text == "on")
                    {
                        options.enableCoarsen = true;
                    }
                    else if (text == "false" || text == "0" || text == "off")
                    {
                        options.enableCoarsen = false;
                    }
                    else
                    {
                        error = "invalid -enable-coarsen value";
                        return nullptr;
                    }
                }
                else if (arg == "-enable-chain-merge")
                {
                    if (!parseBoolArg("-enable-chain-merge", options.enableChainMerge))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-enable-chain-merge="))
                {
                    const std::string_view text = arg.substr(std::string_view("-enable-chain-merge=").size());
                    if (text == "true" || text == "1" || text == "on")
                    {
                        options.enableChainMerge = true;
                    }
                    else if (text == "false" || text == "0" || text == "off")
                    {
                        options.enableChainMerge = false;
                    }
                    else
                    {
                        error = "invalid -enable-chain-merge value";
                        return nullptr;
                    }
                }
                else if (arg == "-commit-guard-event-buckets")
                {
                    if (!parseBoolArg("-commit-guard-event-buckets", options.commitGuardEventBuckets))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-commit-guard-event-buckets="))
                {
                    const std::string_view text =
                        arg.substr(std::string_view("-commit-guard-event-buckets=").size());
                    if (text == "true" || text == "1" || text == "on")
                    {
                        options.commitGuardEventBuckets = true;
                    }
                    else if (text == "false" || text == "0" || text == "off")
                    {
                        options.commitGuardEventBuckets = false;
                    }
                    else
                    {
                        error = "invalid -commit-guard-event-buckets value";
                        return nullptr;
                    }
                }
                else if (arg == "-enable-local-shared-compute")
                {
                    if (!parseBoolArg("-enable-local-shared-compute", options.enableLocalSharedCompute))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-enable-local-shared-compute="))
                {
                    const std::string_view text = arg.substr(std::string_view("-enable-local-shared-compute=").size());
                    if (text == "true" || text == "1" || text == "on")
                    {
                        options.enableLocalSharedCompute = true;
                    }
                    else if (text == "false" || text == "0" || text == "off")
                    {
                        options.enableLocalSharedCompute = false;
                    }
                    else
                    {
                        error = "invalid -enable-local-shared-compute value";
                        return nullptr;
                    }
                }
                else if (arg == "-split-oversize-compute-nodes")
                {
                    if (!parseBoolArg("-split-oversize-compute-nodes", options.splitOversizeComputeNodes))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-split-oversize-compute-nodes="))
                {
                    const std::string_view text =
                        arg.substr(std::string_view("-split-oversize-compute-nodes=").size());
                    if (text == "true" || text == "1" || text == "on")
                    {
                        options.splitOversizeComputeNodes = true;
                    }
                    else if (text == "false" || text == "0" || text == "off")
                    {
                        options.splitOversizeComputeNodes = false;
                    }
                    else
                    {
                        error = "invalid -split-oversize-compute-nodes value";
                        return nullptr;
                    }
                }
                else if (arg == "-declared-value-compute-node-boundary")
                {
                    if (!parseBoolArg("-declared-value-compute-node-boundary",
                                      options.declaredValueComputeNodeBoundary))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-declared-value-compute-node-boundary="))
                {
                    const std::string_view text =
                        arg.substr(std::string_view("-declared-value-compute-node-boundary=").size());
                    if (text == "true" || text == "1" || text == "on")
                    {
                        options.declaredValueComputeNodeBoundary = true;
                    }
                    else if (text == "false" || text == "0" || text == "off")
                    {
                        options.declaredValueComputeNodeBoundary = false;
                    }
                    else
                    {
                        error = "invalid -declared-value-compute-node-boundary value";
                        return nullptr;
                    }
                }
                else if (arg == "-final-topo-policy")
                {
                    if (!parseStringArg("-final-topo-policy", options.finalTopoPolicy))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-final-topo-policy="))
                {
                    options.finalTopoPolicy =
                        std::string(arg.substr(std::string_view("-final-topo-policy=").size()));
                }
                else if (arg == "-split-oversize-compute-node-max-ops")
                {
                    if (!parseSizeArg("-split-oversize-compute-node-max-ops",
                                      options.splitOversizeComputeNodeMaxOps))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-split-oversize-compute-node-max-ops="))
                {
                    try
                    {
                        options.splitOversizeComputeNodeMaxOps = static_cast<std::size_t>(std::stoull(std::string(
                            arg.substr(std::string_view("-split-oversize-compute-node-max-ops=").size()))));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -split-oversize-compute-node-max-ops value";
                        return nullptr;
                    }
                }
                else if (arg == "-export-compute-dag")
                {
                    if (!parseStringArg("-export-compute-dag", options.exportComputeDagPath))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-export-compute-dag="))
                {
                    options.exportComputeDagPath =
                        std::string(arg.substr(std::string_view("-export-compute-dag=").size()));
                }
                else if (arg.starts_with("-event-regions"))
                {
                    const auto equal = arg.find('=');
                    const auto name = arg.substr(0, equal);
                    bool found = false;
                    for (const auto &[flag, member] : eventRegionOptions)
                    {
                        if (flag != name)
                        {
                            continue;
                        }
                        found = true;
                        const bool parsed = equal == std::string_view::npos
                            ? parseBoolArg(name, options.*member)
                            : parseBoolValue(name, arg.substr(equal + 1), options.*member);
                        if (!parsed)
                        {
                            return nullptr;
                        }
                        break;
                    }
                    if (!found)
                    {
                        error = "unknown activity-schedule option";
                        return nullptr;
                    }
                }
                else
                {
                    error = "unknown activity-schedule option";
                    return nullptr;
                }
            }
            return std::make_unique<ActivitySchedulePass>(options);
        }
        if (normalized == "simplify")
        {
            SimplifyOptions options;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string_view arg = args[i];
                if (arg == "-max-iter")
                {
                    if (i + 1 >= args.size())
                    {
                        error = "-max-iter expects a value";
                        return nullptr;
                    }
                    try
                    {
                        options.maxIterations = std::stoi(std::string(args[++i]));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -max-iter value";
                        return nullptr;
                    }
                }
                else if (arg == "-x-fold" || arg.starts_with("-x-fold="))
                {
                    std::string_view value;
                    if (arg == "-x-fold")
                    {
                        if (i + 1 >= args.size())
                        {
                            error = "-x-fold expects a value";
                            return nullptr;
                        }
                        value = args[++i];
                    }
                    else
                    {
                        value = arg.substr(std::string_view("-x-fold=").size());
                    }
                    if (value == "strict")
                    {
                        options.xFold = ConstantFoldOptions::XFoldMode::Strict;
                    }
                    else if (value == "known")
                    {
                        options.xFold = ConstantFoldOptions::XFoldMode::Known;
                    }
                    else if (value == "propagate")
                    {
                        options.xFold = ConstantFoldOptions::XFoldMode::Propagate;
                    }
                    else
                    {
                        error = "unknown -x-fold mode";
                        return nullptr;
                    }
                }
                else if (arg == "-semantics" || arg.starts_with("-semantics="))
                {
                    std::string_view value;
                    if (arg == "-semantics")
                    {
                        if (i + 1 >= args.size())
                        {
                            error = "-semantics expects a value";
                            return nullptr;
                        }
                        value = args[++i];
                    }
                    else
                    {
                        value = arg.substr(std::string_view("-semantics=").size());
                    }
                    if (value == "2state")
                    {
                        options.semantics = ConstantFoldOptions::Semantics::TwoState;
                    }
                    else if (value == "4state")
                    {
                        options.semantics = ConstantFoldOptions::Semantics::FourState;
                    }
                    else
                    {
                        error = "unknown -semantics mode";
                        return nullptr;
                    }
                }
                else
                {
                    error = "unknown simplify option";
                    return nullptr;
                }
            }
            return std::make_unique<SimplifyPass>(options);
        }
        if (normalized == "remove-singleton-state-axis")
        {
            if (!args.empty())
            {
                error = "remove-singleton-state-axis does not accept options";
                return nullptr;
            }
            return std::make_unique<RemoveSingletonStateAxisPass>();
        }
        if (normalized == "split-static-array")
        {
            SplitStaticArrayOptions options;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string_view arg = args[i];
                if (arg == "-split-mixed-state-arrays") {
                    options.splitMixedStateArrays = true;
                    continue;
                }
                if (arg == "-trace-semantic-nodes" || arg == "-trace-node-evolution" || arg == "-trace-input-sha256" ||
                    arg == "-trace-source-endpoints") {
                    if (++i == args.size()) {
                        error = std::string(arg) + " expects a value";
                        return nullptr;
                    }
                    if (arg == "-trace-semantic-nodes") options.traceSemanticNodes = args[i];
                    else if (arg == "-trace-node-evolution") options.traceNodeEvolution = args[i];
                    else if (arg == "-trace-input-sha256") options.traceInputSha256 = args[i];
                    else if (args[i] == "true" || args[i] == "1") options.traceSourceEndpoints = true;
                    else if (args[i] == "false" || args[i] == "0") options.traceSourceEndpoints = false;
                    else {
                        error = "invalid -trace-source-endpoints value";
                        return nullptr;
                    }
                } else {
                    error = "unknown split-static-array option: " + std::string(arg);
                    return nullptr;
                }
            }
            if (!options.traceInputSha256.empty() &&
                (options.traceInputSha256.size() != 64 ||
                 options.traceInputSha256.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)) {
                error = "-trace-input-sha256 requires a 64-digit SHA256";
                return nullptr;
            }
            return std::make_unique<SplitStaticArrayPass>(std::move(options));
        }
        if (normalized == "dead-code-elim")
        {
            DeadCodeElimOptions options;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string_view arg = args[i];
                if (arg == "-trace-semantic-nodes" || arg == "-trace-input-sha256")
                {
                    if (i + 1 >= args.size())
                    {
                        error = std::string(arg) + " expects a value";
                        return nullptr;
                    }
                    auto &value = arg == "-trace-semantic-nodes" ? options.traceSemanticNodes : options.traceInputSha256;
                    value = args[++i];
                }
                else if (arg.starts_with("-trace-semantic-nodes="))
                    options.traceSemanticNodes = arg.substr(std::string_view("-trace-semantic-nodes=").size());
                else if (arg.starts_with("-trace-input-sha256="))
                    options.traceInputSha256 = arg.substr(std::string_view("-trace-input-sha256=").size());
                else if (arg == "-output-key")
                {
                    if (i + 1 >= args.size())
                    {
                        error = "-output-key expects a value";
                        return nullptr;
                    }
                    options.outputKey = std::string(args[++i]);
                }
                else if (arg.starts_with("-output-key="))
                {
                    options.outputKey = std::string(arg.substr(std::string_view("-output-key=").size()));
                }
                else if (arg == "-sample-limit")
                {
                    if (i + 1 >= args.size())
                    {
                        error = "-sample-limit expects a value";
                        return nullptr;
                    }
                    try
                    {
                        options.sampleLimit = static_cast<std::size_t>(std::stoull(std::string(args[++i])));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -sample-limit value";
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-sample-limit="))
                {
                    try
                    {
                        options.sampleLimit = static_cast<std::size_t>(
                            std::stoull(std::string(arg.substr(std::string_view("-sample-limit=").size()))));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -sample-limit value";
                        return nullptr;
                    }
                }
                else if (arg == "-drop-disabled-firrtl-assertions")
                {
                    options.dropDisabledFirrtlAssertions = true;
                }
                else
                {
                    error = "unknown dead-code-elim option";
                    return nullptr;
                }
            }
            if (!options.traceInputSha256.empty() &&
                (options.traceInputSha256.size() != 64 ||
                 options.traceInputSha256.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos))
            {
                error = "-trace-input-sha256 requires a 64-digit SHA256";
                return nullptr;
            }
            return std::make_unique<DeadCodeElimPass>(std::move(options));
        }
        if (normalized == "comb-loop-elim")
        {
            CombLoopElimOptions options;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string_view arg = args[i];
                if (arg == "-max-analysis-nodes" || arg == "-max-nodes" || arg.starts_with("-max-analysis-nodes=") ||
                    arg.starts_with("-max-nodes="))
                {
                    std::string_view value;
                    if (arg == "-max-analysis-nodes" || arg == "-max-nodes")
                    {
                        if (i + 1 >= args.size())
                        {
                            error = "-max-analysis-nodes expects a value";
                            return nullptr;
                        }
                        value = args[++i];
                    }
                    else if (arg.starts_with("-max-analysis-nodes="))
                    {
                        value = arg.substr(std::string_view("-max-analysis-nodes=").size());
                    }
                    else
                    {
                        value = arg.substr(std::string_view("-max-nodes=").size());
                    }
                    try
                    {
                        options.maxAnalysisNodes = static_cast<std::size_t>(std::stoull(std::string(value)));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -max-analysis-nodes value";
                        return nullptr;
                    }
                }
                else if (arg == "-num-threads" || arg == "-threads" || arg.starts_with("-num-threads=") ||
                         arg.starts_with("-threads="))
                {
                    std::string_view value;
                    if (arg == "-num-threads" || arg == "-threads")
                    {
                        if (i + 1 >= args.size())
                        {
                            error = "-num-threads expects a value";
                            return nullptr;
                        }
                        value = args[++i];
                    }
                    else if (arg.starts_with("-num-threads="))
                    {
                        value = arg.substr(std::string_view("-num-threads=").size());
                    }
                    else
                    {
                        value = arg.substr(std::string_view("-threads=").size());
                    }
                    try
                    {
                        options.numThreads = static_cast<std::size_t>(std::stoull(std::string(value)));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -num-threads value";
                        return nullptr;
                    }
                }
                else if (arg == "-fix-false-loops" || arg == "-no-fix-false-loops" ||
                         arg.starts_with("-fix-false-loops="))
                {
                    if (arg == "-fix-false-loops")
                    {
                        options.fixFalseLoops = true;
                    }
                    else if (arg == "-no-fix-false-loops")
                    {
                        options.fixFalseLoops = false;
                    }
                    else
                    {
                        std::string_view value = arg.substr(std::string_view("-fix-false-loops=").size());
                        if (value == "1" || value == "true" || value == "yes")
                        {
                            options.fixFalseLoops = true;
                        }
                        else if (value == "0" || value == "false" || value == "no")
                        {
                            options.fixFalseLoops = false;
                        }
                        else
                        {
                            error = "invalid -fix-false-loops value";
                            return nullptr;
                        }
                    }
                }
                else if (arg == "-max-fix-iter" || arg == "-max-fix-iterations" || arg.starts_with("-max-fix-iter=") ||
                         arg.starts_with("-max-fix-iterations="))
                {
                    std::string_view value;
                    if (arg == "-max-fix-iter" || arg == "-max-fix-iterations")
                    {
                        if (i + 1 >= args.size())
                        {
                            error = "-max-fix-iter expects a value";
                            return nullptr;
                        }
                        value = args[++i];
                    }
                    else if (arg.starts_with("-max-fix-iter="))
                    {
                        value = arg.substr(std::string_view("-max-fix-iter=").size());
                    }
                    else
                    {
                        value = arg.substr(std::string_view("-max-fix-iterations=").size());
                    }
                    try
                    {
                        options.maxFixIterations = static_cast<std::size_t>(std::stoull(std::string(value)));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -max-fix-iter value";
                        return nullptr;
                    }
                }
                else if (arg == "-fail-on-true-loop")
                {
                    options.failOnTrueLoop = true;
                }
                else if (arg == "-enable-array-fragmentation" || arg == "-array-fragmentation")
                {
                    options.enableArrayFragmentation = true;
                }
                else if (arg == "-no-array-fragmentation" || arg == "-disable-array-fragmentation")
                {
                    options.enableArrayFragmentation = false;
                }
                else if (arg == "-fix-dynamic-array-loops")
                {
                    options.fixDynamicArrayLoops = true;
                }
                else if (arg == "-no-fix-dynamic-array-loops")
                {
                    options.fixDynamicArrayLoops = false;
                }
                else if (arg == "-max-fragments-per-value" || arg.starts_with("-max-fragments-per-value="))
                {
                    std::string_view value;
                    if (arg == "-max-fragments-per-value")
                    {
                        if (i + 1 >= args.size())
                        {
                            error = "-max-fragments-per-value expects a value";
                            return nullptr;
                        }
                        value = args[++i];
                    }
                    else
                    {
                        value = arg.substr(std::string_view("-max-fragments-per-value=").size());
                    }
                    try
                    {
                        options.maxFragmentsPerValue = static_cast<std::size_t>(std::stoull(std::string(value)));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -max-fragments-per-value value";
                        return nullptr;
                    }
                }
                else if (arg == "-trace-semantic-nodes" || arg == "-trace-input-sha256")
                {
                    if (++i == args.size())
                    {
                        error = std::string(arg) + " expects a value";
                        return nullptr;
                    }
                    if (arg == "-trace-semantic-nodes") options.traceSemanticNodes = args[i];
                    else options.traceInputSha256 = args[i];
                }
                else if (arg == "-output-key")
                {
                    if (i + 1 >= args.size())
                    {
                        error = "-output-key expects a value";
                        return nullptr;
                    }
                    options.outputKey = std::string(args[++i]);
                }
                else if (arg.starts_with("-output-key="))
                {
                    options.outputKey = std::string(arg.substr(std::string_view("-output-key=").size()));
                }
                else if (arg == "-fragment-map-path")
                {
                    if (i + 1 >= args.size())
                    {
                        error = "-fragment-map-path expects a value";
                        return nullptr;
                    }
                    options.fragmentMapPath = std::string(args[++i]);
                }
                else if (arg.starts_with("-fragment-map-path="))
                {
                    options.fragmentMapPath = std::string(arg.substr(std::string_view("-fragment-map-path=").size()));
                }
                else
                {
                    error = "unknown comb-loop-elim option";
                    return nullptr;
                }
            }
            if (!options.traceInputSha256.empty() &&
                (options.traceInputSha256.size() != 64 ||
                 options.traceInputSha256.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos))
            {
                error = "-trace-input-sha256 requires a 64-digit SHA256";
                return nullptr;
            }
            return std::make_unique<CombLoopElimPass>(options);
        }
        if (normalized == "mem-to-reg")
        {
            MemToRegOptions options;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const auto arg = args[i];
                if (arg == "-strict-init" || arg == "-no-strict-init")
                {
                    options.strictInit = arg == "-strict-init";
                    continue;
                }
                const auto equals = arg.find('=');
                const auto key = arg.substr(0, equals);
                if (key != "-row-limit" && key != "-memory-symbol")
                {
                    error = "Unknown mem-to-reg option: " + std::string(arg);
                    return nullptr;
                }
                if (equals == std::string_view::npos && i + 1 == args.size())
                {
                    error = std::string(key) + " expects a value";
                    return nullptr;
                }
                const auto value = equals == std::string_view::npos ? args[++i] : arg.substr(equals + 1);
                if (value.empty())
                {
                    error = std::string(key) + " expects a non-empty value";
                    return nullptr;
                }
                if (key == "-memory-symbol")
                {
                    options.memorySymbols.emplace_back(value);
                    continue;
                }
                const auto end = value.data() + value.size();
                const auto parsed = std::from_chars(value.data(), end, options.rowLimit);
                if (parsed.ec != std::errc{} || parsed.ptr != end || options.rowLimit <= 0)
                {
                    error = "-row-limit expects a positive integer";
                    return nullptr;
                }
            }
            return std::make_unique<MemToRegPass>(std::move(options));
        }
        if (normalized == "memory-init-check")
        {
            if (!args.empty())
            {
                error = "memory-init-check does not accept arguments";
                return nullptr;
            }
            return std::make_unique<MemoryInitCheckPass>();
        }
        if (normalized == "memory-read-retime")
        {
            if (!args.empty())
            {
                error = "memory-read-retime does not accept arguments";
                return nullptr;
            }
            return std::make_unique<MemoryReadRetimePass>();
        }
        if (normalized == "memory-write-coalesce")
        {
            if (!args.empty())
            {
                error = "memory-write-coalesce does not accept arguments";
                return nullptr;
            }
            return std::make_unique<MemoryWriteCoalescePass>();
        }
        if (normalized == "reg-to-mem")
        {
            if (!args.empty())
            {
                error = "reg-to-mem does not accept arguments";
                return nullptr;
            }
            return std::make_unique<RegToMemPass>();
        }
        if (normalized == "latch-transparent-read")
        {
            if (!args.empty())
            {
                error = "latch-transparent-read does not accept arguments";
                return nullptr;
            }
            return std::make_unique<LatchTransparentReadPass>();
        }
        if (normalized == "strip-debug")
        {
            StripDebugOptions options;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string_view arg = args[i];
                if (arg == "-path")
                {
                    if (i + 1 >= args.size())
                    {
                        error = "-path expects a value";
                        return nullptr;
                    }
                    options.path = std::string(args[++i]);
                }
                else if (arg.starts_with("-path="))
                {
                    options.path = std::string(arg.substr(std::string_view("-path=").size()));
                }
                else
                {
                    error = "unknown strip-debug option";
                    return nullptr;
                }
            }
            return std::make_unique<StripDebugPass>(options);
        }
        if (normalized == "stats")
        {
            StatsOptions options;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string_view arg = args[i];
                if (arg == "-output-key")
                {
                    if (i + 1 >= args.size())
                    {
                        error = "-output-key expects a value";
                        return nullptr;
                    }
                    options.outputKey = std::string(args[++i]);
                }
                else if (arg.starts_with("-output-key="))
                {
                    options.outputKey = std::string(arg.substr(std::string_view("-output-key=").size()));
                }
                else
                {
                    error = "unknown stats option";
                    return nullptr;
                }
            }
            return std::make_unique<StatsPass>(options);
        }
        if (normalized == "repcut")
        {
            RepcutOptions options;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string_view arg = args[i];
                const auto separator = arg.find('=');
                const auto flag = arg.substr(0, separator);
                const auto optionValue = [&]() -> std::optional<std::string_view> {
                    if (separator != std::string_view::npos)
                        return arg.substr(separator + 1);
                    if (i + 1 != args.size())
                        return args[++i];
                    error = std::string(flag) + " expects a value";
                    return std::nullopt;
                };
                auto parseStringArg = [&](std::string_view name, std::string &out) -> bool {
                    if (i + 1 >= args.size())
                    {
                        error = std::string(name) + " expects a value";
                        return false;
                    }
                    out = std::string(args[++i]);
                    return true;
                };
                auto parseSizeArg = [&](std::string_view name, std::size_t &out) -> bool {
                    if (i + 1 >= args.size())
                    {
                        error = std::string(name) + " expects a value";
                        return false;
                    }
                    try
                    {
                        out = static_cast<std::size_t>(std::stoull(std::string(args[++i])));
                    }
                    catch (const std::exception &)
                    {
                        error = std::string("invalid ") + std::string(name) + " value";
                        return false;
                    }
                    return true;
                };
                auto parseDoubleArg = [&](std::string_view name, double &out) -> bool {
                    if (i + 1 >= args.size())
                    {
                        error = std::string(name) + " expects a value";
                        return false;
                    }
                    try
                    {
                        out = std::stod(std::string(args[++i]));
                    }
                    catch (const std::exception &)
                    {
                        error = std::string("invalid ") + std::string(name) + " value";
                        return false;
                    }
                    return true;
                };

                if (arg == "-path")
                {
                    if (!parseStringArg("-path", options.path))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-path="))
                {
                    options.path = std::string(arg.substr(std::string_view("-path=").size()));
                }
                else if (arg == "-partition-count")
                {
                    if (!parseSizeArg("-partition-count", options.partitionCount))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-partition-count="))
                {
                    try
                    {
                        options.partitionCount = static_cast<std::size_t>(
                            std::stoull(std::string(arg.substr(std::string_view("-partition-count=").size()))));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -partition-count value";
                        return nullptr;
                    }
                }
                else if (arg == "-imbalance-factor")
                {
                    if (!parseDoubleArg("-imbalance-factor", options.imbalanceFactor))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-imbalance-factor="))
                {
                    try
                    {
                        options.imbalanceFactor = std::stod(
                            std::string(arg.substr(std::string_view("-imbalance-factor=").size())));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -imbalance-factor value";
                        return nullptr;
                    }
                }
                else if (arg == "-work-dir")
                {
                    if (!parseStringArg("-work-dir", options.workDir))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-work-dir="))
                {
                    options.workDir = std::string(arg.substr(std::string_view("-work-dir=").size()));
                }
                else if (arg == "-partitioner")
                {
                    if (!parseStringArg("-partitioner", options.partitioner))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-partitioner="))
                {
                    options.partitioner = std::string(arg.substr(std::string_view("-partitioner=").size()));
                }
                else if (arg == "-mtkahypar-preset")
                {
                    if (!parseStringArg("-mtkahypar-preset", options.mtKaHyParPreset))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-mtkahypar-preset="))
                {
                    options.mtKaHyParPreset = std::string(arg.substr(std::string_view("-mtkahypar-preset=").size()));
                }
                else if (arg == "-mtkahypar-threads")
                {
                    if (!parseSizeArg("-mtkahypar-threads", options.mtKaHyParThreads))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-mtkahypar-threads="))
                {
                    try
                    {
                        options.mtKaHyParThreads = static_cast<std::size_t>(
                            std::stoull(std::string(arg.substr(std::string_view("-mtkahypar-threads=").size()))));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -mtkahypar-threads value";
                        return nullptr;
                    }
                }
                else if (arg == "-max-boundary-bundle-bits" || arg.starts_with("-max-boundary-bundle-bits="))
                {
                    std::string_view bits;
                    if (arg == "-max-boundary-bundle-bits")
                    {
                        if (i + 1 >= args.size())
                        {
                            error = "-max-boundary-bundle-bits expects a value";
                            return nullptr;
                        }
                        bits = args[++i];
                    }
                    else
                    {
                        bits = arg.substr(std::string_view("-max-boundary-bundle-bits=").size());
                    }
                    const auto end = bits.data() + bits.size();
                    const auto parsed = std::from_chars(bits.data(), end, options.maxBoundaryBundleBits);
                    if (parsed.ec != std::errc{} || parsed.ptr != end ||
                        options.maxBoundaryBundleBits > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
                    {
                        error = "invalid -max-boundary-bundle-bits value";
                        return nullptr;
                    }
                }
                else if (flag == "-cost-model")
                {
                    const auto model = optionValue();
                    if (!model) return nullptr;
                    bool found = false;
                    for (auto candidate : {RepcutCostModel::kLegacy, RepcutCostModel::kVerilatorV1,
                                           RepcutCostModel::kVerilatorLoweredV1, RepcutCostModel::kGrhsimV1})
                    {
                        if (*model != repcutCostModelName(candidate)) continue;
                        options.costModel = candidate;
                        found = true;
                        break;
                    }
                    if (!found)
                    {
                        error = "invalid -cost-model value; expected legacy, verilator-v1, verilator-lowered-v1, or grhsim-v1";
                        return nullptr;
                    }
                }
                else if (flag == "-weight-mode")
                {
                    const auto mode = optionValue();
                    if (!mode) return nullptr;
                    if (*mode == "baseline") options.weightMode = RepcutWeightMode::kBaseline;
                    else if (*mode == "closure-aware") options.weightMode = RepcutWeightMode::kClosureAware;
                    else
                    {
                        error = "invalid -weight-mode value; expected baseline or closure-aware";
                        return nullptr;
                    }
                }
                else if (flag == "-initial-assignment")
                {
                    const auto strategy = optionValue();
                    if (!strategy) return nullptr;
                    if (*strategy != "solver" && *strategy != "grhsim-terminal-v1" &&
                        *strategy != "grhsim-terminal-state-v1")
                    {
                        error = "invalid -initial-assignment value";
                        return nullptr;
                    }
                    options.initialAssignment = *strategy;
                }
                else if (flag == "-initial-core-imbalance-factor")
                {
                    const auto factor = optionValue();
                    if (!factor) return nullptr;
                    const auto end = factor->data() + factor->size();
                    const auto parsed = std::from_chars(factor->data(), end, options.initialCoreImbalanceFactor);
                    if (parsed.ec != std::errc{} || parsed.ptr != end ||
                        !std::isfinite(options.initialCoreImbalanceFactor) || options.initialCoreImbalanceFactor < 0.0)
                    {
                        error = "invalid -initial-core-imbalance-factor value";
                        return nullptr;
                    }
                }
                else if (flag == "-communication-weight-scale" || flag == "-communication-receiver-weight-scale" ||
                         flag == "-communication-value-edge-weight-scale")
                {
                    const auto scale = optionValue();
                    if (!scale) return nullptr;
                    auto &weight = flag == "-communication-weight-scale" ? options.communicationWeightScale
                        : flag == "-communication-receiver-weight-scale" ? options.communicationReceiverWeightScale
                        : options.communicationValueEdgeWeightScale;
                    const auto end = scale->data() + scale->size();
                    const auto parsed = std::from_chars(scale->data(), end, weight);
                    if (parsed.ec != std::errc{} || parsed.ptr != end ||
                        (flag == "-communication-weight-scale" && weight == 0))
                    {
                        error = "invalid " + std::string(flag) + " value";
                        return nullptr;
                    }
                }
                else if (arg == "-kahypar-path" || arg.starts_with("-kahypar-path="))
                {
                    error = "-kahypar-path has been removed; use -partitioner=mt-kahypar instead";
                    return nullptr;
                }
                else if (arg == "-keep-intermediate-files")
                {
                    options.keepIntermediateFiles = true;
                }
                else
                {
                    error = "unknown repcut option";
                    return nullptr;
                }
            }
            return std::make_unique<RepcutPass>(options);
        }
        if (normalized == "clock-gate-fold")
        {
            if (!args.empty())
            {
                error = "clock-gate-fold takes no options";
                return nullptr;
            }
            return std::make_unique<ClockGateFoldPass>();
        }
        error = "unknown pass: " + normalized;
        return nullptr;
    }

} // namespace wolvrix::lib::transform
