#include "core/attributes.hpp"
#include "core/detail/serialization_ids.hpp"
#include "core/generation_options.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-guide/model.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::guide {
Model buildPredefinedModel(const core::Graph& graph);
Model buildBoolDiffModel(const core::Graph& graph, const BoolDiffOptions& options)
{
    return Model::buildBoolDiff(graph, options);
}

namespace {

constexpr std::string_view passName = "grhsim-guide";

bool parseSize(std::string_view text, std::size_t& out)
{
    if (text.empty())
        return false;
    const auto end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), end, out);
    return ec == std::errc{} && ptr == end;
}

bool parseDoubleStrict(std::string_view text, double& out)
{
    if (text.empty())
        return false;
    const auto end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), end, out);
    return ec == std::errc{} && ptr == end && std::isfinite(out);
}

bool parseWeightedTrace(std::string_view spec, WeightedTraceSpec& out)
{
    if (spec.empty())
        return false;
    double weight = 1.0;
    std::string_view pathSv = spec;
    const auto colon = spec.rfind(':');
    if (colon != std::string_view::npos && colon > 0 && colon + 1 < spec.size()) {
        double parsed = 0.0;
        if (parseDoubleStrict(spec.substr(colon + 1), parsed)) {
            if (parsed <= 0.0)
                return false;
            weight = parsed;
            pathSv = spec.substr(0, colon);
        }
    }
    if (pathSv.empty())
        return false;
    out.path = std::filesystem::path(pathSv);
    out.weight = weight;
    return true;
}

// The profile matcher sees logical symbols only. Never persist graph or task ordinals.
void exportProfileSymbols(const core::Graph& graph, const std::filesystem::path& path)
{
    std::ofstream out;
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.open(path, std::ios::binary);
    out.write("EvoSym01", 8);
    const auto emit = [&](std::string_view name, bool input, std::uint32_t width,
                          std::uint32_t leaves, bool array) {
        const std::array<std::uint32_t, 5> fields{
            static_cast<std::uint32_t>(name.size()), input, width, leaves, array};
        out.write(reinterpret_cast<const char*>(fields.data()), sizeof(fields));
        out.write(name.data(), static_cast<std::streamsize>(name.size()));
    };
    for (const auto& port : graph.inputPorts()) {
        const auto type = graph.valueLogicalType(port.value);
        if (type.kind == core::ValueType::Logic && type.shape.empty() && type.width > 0)
            emit(port.name, true, type.width, 1, false);
    }
    core::detail::forEachSerializedOperation(graph, [&](std::uint32_t, core::OperationId op) {
        const auto kind = graph.opKind(op);
        if (kind != dialect::grh::op::registerDecl && kind != dialect::grh::op::latch)
            return;
        const auto lanes = core::readAttribute<std::vector<std::string>>(graph, op, "grhsim.bitplane.names");
        if (lanes && !lanes->empty() && lanes->size() <= 64) {
            for (const auto& lane : *lanes)
                emit(lane, false, 1, 1, false);
            return;
        }
        const auto type = dialect::grh::stateLogicalType(graph, op);
        const auto width = std::max<std::int32_t>(1, type.leafWidth());
        emit(graph.operationDisplayName(op), false, width, std::max<std::int64_t>(1, type.width / width),
             !type.shape.empty());
    });
    out.close();
}

enum class GuidePassSource { None, Predefined, BoolDiff };

class GuideModelPass final : public core::Pass {
public:
    GuideModelPass(std::string top, GuidePassSource source, BoolDiffOptions boolDiff,
                   std::optional<GuideUse> explicitGuideUse, TargetTopology targetTopology,
                   std::filesystem::path profileSymbols)
        : Pass(std::string(passName), std::string(passName)), top_(std::move(top)),
          source_(source), boolDiff_(std::move(boolDiff)),
          explicitGuideUse_(explicitGuideUse), targetTopology_(targetTopology),
          profileSymbols_(std::move(profileSymbols))
    {
    }

    core::PassResult run() override
    {
        const core::Graph* graph = nullptr;
        if (!top_.empty()) {
            graph = design().findGraph(top_);
            if (!graph) {
                error("Unknown GRHSIM guide top " + top_);
                return {.failed = true};
            }
        } else if (design().topGraphs().size() == 1) {
            graph = design().findGraph(design().topGraphs().front());
        } else if (design().graphs().size() == 1) {
            graph = design().graphs().begin()->second.get();
        }
        if (!graph) {
            error("GRHSIM guide model requires a single top graph or -top=NAME");
            return {.failed = true};
        }
        try {
            if (!profileSymbols_.empty()) {
                exportProfileSymbols(*graph, profileSymbols_);
                return {};
            }
            Model model;
            if (source_ == GuidePassSource::Predefined) {
                model = buildPredefinedModel(*graph);
                model.setTargetTopology(targetTopology_);
            } else if (source_ == GuidePassSource::BoolDiff) {
                BoolDiffOptions opts = boolDiff_;
                opts.targetTopology = targetTopology_;
                if (explicitGuideUse_)
                    opts.guideUse = *explicitGuideUse_;
                model = buildBoolDiffModel(*graph, opts);
                info("Loaded Evolution bool-diff guide: traces=" + std::to_string(opts.traces.size()) +
                     " samples=" + std::to_string(model.sampleCount()) +
                     " portableScenarios=" + std::to_string(model.scenarioCount()) +
                     " coldFloor=" + std::to_string(opts.coldFloor));
            }
            if (explicitGuideUse_)
                model.setGuideUse(*explicitGuideUse_);

            if (core::generationFlag("joint-cover-audit") && model.supportsJointActivityCover()) {
                const auto t0 = std::chrono::steady_clock::now();
                JointCoverOptions jOpts;
                auto ws = model.makeJointActivityWorkspace(jOpts);
                const auto allOps = graph->operations();
                std::size_t maxIdx = 0;
                for (const auto op : allOps)
                    maxIdx = std::max<std::size_t>(maxIdx, op.index);
                constexpr std::uint32_t kNoCov = std::numeric_limits<std::uint32_t>::max();
                std::vector<std::uint32_t> opCover(maxIdx + 1, kNoCov);
                std::vector<core::OperationId> activePureOps;
                activePureOps.reserve(allOps.size() / 4);
                for (const auto op : allOps) {
                    const auto k = graph->opKind(op);
                    if (k == dialect::grh::op::registerDecl || k == dialect::grh::op::latch ||
                        k == dialect::grh::op::constant || dialect::grhsim::isWriter(k) ||
                        k == dialect::grh::op::dpicCall || k == dialect::grhsim::op::dpicCall ||
                        k == dialect::grh::op::systemTask || k == dialect::grhsim::op::systemTask ||
                        k == dialect::grhsim::op::edgeDetect)
                        continue;
                    if (graph->opResults(op).size() != 1)
                        continue;
                    if (model.opLiveTicks(op) <= 1e-6)
                        continue;
                    const std::array<core::OperationId, 1> single{op};
                    opCover[op.index] = ws.makeCover(single);
                    activePureOps.push_back(op);
                }
                std::size_t edgePairs = 0, edgePassCap = 0, edgeProf = 0, edgeExactEq = 0;
                std::size_t sibPairs = 0, sibPassCap = 0, sibProf = 0, sibExactEq = 0;
                double sumDispSave = 0.0, sumPubSave = 0.0, sumCompPen = 0.0, sumNetGain = 0.0;
                std::vector<std::uint8_t> claimed(activePureOps.size(), 0);
                std::unordered_map<std::uint32_t, std::size_t> opPos;
                opPos.reserve(activePureOps.size() * 2 + 1);
                for (std::size_t i = 0; i < activePureOps.size(); ++i)
                    opPos[activePureOps[i].index] = i;

                // Family A: Producer-consumer pure DAG edges (greedy disjoint matching upper-bound audit).
                for (std::size_t i = 0; i < activePureOps.size(); ++i) {
                    const auto u = activePureOps[i];
                    const auto res = graph->opResults(u).front();
                    const auto users = graph->valueUsers(res);
                    const bool singleUser = (users.size() == 1);
                    const double togP = model.toggleProb(res);
                    for (const auto user : users) {
                        const auto v = user.operation;
                        if (v.index > maxIdx || opCover[v.index] == kNoCov || v == u)
                            continue;
                        ++edgePairs;
                        const auto st0 = ws.compare(opCover[u.index], opCover[v.index], 0);
                        if (st0.onlyLeft == 0 && st0.onlyRight == 0)
                            ++edgeExactEq;
                        JointMergeContext ctx;
                        ctx.dispatchCheckTicks = 2.0;
                        ctx.dispatchEnterTicks = 2.5;
                        ctx.eliminatedNotifyTicks = singleUser ? 3.5 : 0.0;
                        ctx.internalEdgeToggleProb = {togP, togP, togP};
                        const auto sc = ws.scoreMerge(opCover[u.index], opCover[v.index], ctx);
                        if (sc.respectsCaps) ++edgePassCap;
                        if (sc.profitable) {
                            ++edgeProf;
                            const auto vi = opPos[v.index];
                            if (!claimed[i] && !claimed[vi]) {
                                claimed[i] = claimed[vi] = 1;
                                sumDispSave += sc.savedDispatch[0];
                                sumPubSave += sc.savedPublication[0];
                                sumCompPen += sc.companionPenalty[0];
                                sumNetGain += sc.robustGain;
                            }
                        }
                    }
                }
                // Family B: Structural siblings sharing first operand (bounded D=8 per bucket).
                std::unordered_map<std::uint64_t, std::vector<std::size_t>> buckets;
                for (std::size_t i = 0; i < activePureOps.size(); ++i) {
                    const auto opsIn = graph->opOperands(activePureOps[i]);
                    if (opsIn.empty())
                        continue;
                    const std::uint64_t key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(graph->opKind(activePureOps[i]))) << 32) ^
                                              static_cast<std::uint64_t>(opsIn.front().index);
                    auto& b = buckets[key];
                    if (b.size() < 8)
                        b.push_back(i);
                }
                for (const auto& [_, b] : buckets) {
                    for (std::size_t a = 0; a < b.size(); ++a) {
                        for (std::size_t c = a + 1; c < b.size(); ++c) {
                            const auto u = activePureOps[b[a]];
                            const auto v = activePureOps[b[c]];
                            ++sibPairs;
                            const auto st0 = ws.compare(opCover[u.index], opCover[v.index], 0);
                            if (st0.onlyLeft == 0 && st0.onlyRight == 0)
                                ++sibExactEq;
                            JointMergeContext ctx;
                            ctx.dispatchCheckTicks = 2.0;
                            ctx.dispatchEnterTicks = 2.5;
                            const auto sc = ws.scoreMerge(opCover[u.index], opCover[v.index], ctx);
                            if (sc.respectsCaps) ++sibPassCap;
                            if (sc.profitable) {
                                ++sibProf;
                                if (!claimed[b[a]] && !claimed[b[c]]) {
                                    claimed[b[a]] = claimed[b[c]] = 1;
                                    sumDispSave += sc.savedDispatch[0];
                                    sumCompPen += sc.companionPenalty[0];
                                    sumNetGain += sc.robustGain;
                                }
                            }
                        }
                    }
                }
                const double ms = std::chrono::duration<double, std::milli>(
                                      std::chrono::steady_clock::now() - t0)
                                      .count();
                info("[P8A-3-AUDIT] activePureOps=" + std::to_string(activePureOps.size()) +
                     " edgePairs=" + std::to_string(edgePairs) + " (exactEq=" + std::to_string(edgeExactEq) +
                     " passCap=" + std::to_string(edgePassCap) + " prof=" + std::to_string(edgeProf) + ")" +
                     " sibPairs=" + std::to_string(sibPairs) + " (exactEq=" + std::to_string(sibExactEq) +
                     " passCap=" + std::to_string(sibPassCap) + " prof=" + std::to_string(sibProf) + ")" +
                     " disjointMatchNetGain=" + std::to_string(static_cast<std::uint64_t>(sumNetGain)) +
                     "t (dispSave=" + std::to_string(static_cast<std::uint64_t>(sumDispSave)) +
                     " pubSave=" + std::to_string(static_cast<std::uint64_t>(sumPubSave)) +
                     " compPen=" + std::to_string(static_cast<std::uint64_t>(sumCompPen)) +
                     ") timeMs=" + std::to_string(static_cast<std::uint64_t>(ms)));
            }
            setSessionValue(modelSessionKey(*graph), std::move(model), std::string(passName));
        } catch (const std::exception& exception) {
            error(exception.what());
            return {.failed = true};
        }
        return {};
    }

private:
    std::string top_;
    GuidePassSource source_;
    BoolDiffOptions boolDiff_;
    std::optional<GuideUse> explicitGuideUse_;
    TargetTopology targetTopology_{};
    std::filesystem::path profileSymbols_;
};

} // namespace

std::unique_ptr<core::Pass> makeGuideModelPass(std::span<const std::string_view> arguments,
                                               std::string& error)
{
    constexpr std::string_view topPrefix = "-top=";
    constexpr std::string_view sourcePrefix = "-source=";
    constexpr std::string_view exportPrefix = "-export-profile-symbols=";
    constexpr std::string_view evolutionPrefix = "-evolution-observations=";
    constexpr std::string_view sketchPhasesPrefix = "-sketch-phases=";
    constexpr std::string_view portableScenariosPrefix = "-portable-scenarios=";
    constexpr std::string_view coldFloorPrefix = "-cold-floor=";
    constexpr std::string_view threadsPrefix = "-threads=";
    constexpr std::string_view guideUsePrefix = "-guide-use=";
    constexpr std::string_view targetThreadsPrefix = "-target-threads=";
    constexpr std::string_view ccdCountPrefix = "-ccd-count=";

    std::string top;
    std::optional<GuidePassSource> explicitSource;
    BoolDiffOptions boolDiff{};
    std::filesystem::path profileSymbols;
    bool seenSketchPhases = false;
    bool seenPortableScenarios = false;
    bool seenColdFloor = false;
    bool seenThreads = false;
    std::optional<GuideUse> explicitGuideUse;
    TargetTopology targetTopology{};
    bool seenTargetThreads = false;
    bool seenCcdCount = false;

    for (const auto argument : arguments) {
        if (argument.starts_with(topPrefix) && argument.size() > topPrefix.size() && top.empty()) {
            top = argument.substr(topPrefix.size());
        } else if (argument.starts_with(sourcePrefix) && !explicitSource) {
            const auto src = argument.substr(sourcePrefix.size());
            if (src == "predefined") {
                explicitSource = GuidePassSource::Predefined;
            } else if (src == "bool-diff") {
                explicitSource = GuidePassSource::BoolDiff;
            } else {
                error = std::string(passName) + " requires -source=predefined|bool-diff";
                return nullptr;
            }
        } else if (argument.starts_with(exportPrefix) && argument.size() > exportPrefix.size() &&
                   profileSymbols.empty()) {
            profileSymbols = argument.substr(exportPrefix.size());
        } else if (argument.starts_with(evolutionPrefix)) {
            WeightedTraceSpec spec;
            if (!parseWeightedTrace(argument.substr(evolutionPrefix.size()), spec)) {
                error = std::string(passName) + " invalid -evolution-observations=PATH[:WEIGHT]";
                return nullptr;
            }
            boolDiff.traces.push_back(std::move(spec));
        } else if (argument.starts_with(sketchPhasesPrefix) && !seenSketchPhases) {
            std::size_t n = 0;
            if (!parseSize(argument.substr(sketchPhasesPrefix.size()), n) || n == 0 || n > 65536) {
                error = std::string(passName) + " requires -sketch-phases in 1..65536";
                return nullptr;
            }
            boolDiff.sketchPhases = n;
            seenSketchPhases = true;
        } else if (argument.starts_with(portableScenariosPrefix) && !seenPortableScenarios) {
            std::size_t n = 0;
            if (!parseSize(argument.substr(portableScenariosPrefix.size()), n) || n > 256) {
                error = std::string(passName) + " requires -portable-scenarios to be an integer in 0..256";
                return nullptr;
            }
            boolDiff.portableScenarios = n;
            seenPortableScenarios = true;
        } else if (argument.starts_with(coldFloorPrefix) && !seenColdFloor) {
            double f = 0.0;
            if (!parseDoubleStrict(argument.substr(coldFloorPrefix.size()), f) || f < 0.0 || f > 1.0) {
                error = std::string(passName) + " requires -cold-floor in [0, 1]";
                return nullptr;
            }
            boolDiff.coldFloor = f;
            seenColdFloor = true;
        } else if (argument.starts_with(threadsPrefix) && !seenThreads) {
            std::size_t t = 0;
            if (!parseSize(argument.substr(threadsPrefix.size()), t) || t == 0 || t > 256) {
                error = std::string(passName) + " requires -threads in 1..256";
                return nullptr;
            }
            boolDiff.threads = t;
            seenThreads = true;
        } else if (argument.starts_with(guideUsePrefix) && !explicitGuideUse) {
            const auto mode = argument.substr(guideUsePrefix.size());
            if (mode == "placement-only") {
                explicitGuideUse = GuideUse::PlacementOnly;
            } else if (mode == "full") {
                explicitGuideUse = GuideUse::Full;
            } else {
                error = std::string(passName) + " requires -guide-use=placement-only|full";
                return nullptr;
            }
        } else if (argument.starts_with(targetThreadsPrefix) && !seenTargetThreads) {
            std::size_t t = 0;
            if (!parseSize(argument.substr(targetThreadsPrefix.size()), t) || t == 0 || t > 256) {
                error = std::string(passName) + " requires -target-threads in 1..256";
                return nullptr;
            }
            targetTopology.simThreads = static_cast<std::uint32_t>(t);
            seenTargetThreads = true;
        } else if (argument.starts_with(ccdCountPrefix) && !seenCcdCount) {
            std::size_t c = 0;
            if (!parseSize(argument.substr(ccdCountPrefix.size()), c) || c == 0 || c > 256) {
                error = std::string(passName) + " requires -ccd-count in 1..256";
                return nullptr;
            }
            targetTopology.ccdCount = static_cast<std::uint32_t>(c);
            seenCcdCount = true;
        } else {
            error = std::string(passName) +
                    " accepts -top=NAME, -source=predefined|bool-diff, -evolution-observations=PATH[:WEIGHT], "
                    "-sketch-phases=N, -portable-scenarios=N, -cold-floor=F, -threads=N, -target-threads=N, -ccd-count=C "
                    "and -guide-use=placement-only|full";
            return nullptr;
        }
    }

    GuidePassSource source = GuidePassSource::None;
    if (explicitSource) {
        source = *explicitSource;
    } else if (!boolDiff.traces.empty()) {
        source = GuidePassSource::BoolDiff;
    }

    if (!profileSymbols.empty() && source != GuidePassSource::None) {
        error = "profile symbol export requires a separate guide invocation";
        return nullptr;
    }
    if (source != GuidePassSource::BoolDiff &&
        (!boolDiff.traces.empty() || seenSketchPhases || seenPortableScenarios || seenColdFloor || seenThreads)) {
        error = std::string(passName) +
                " accepts -evolution-observations, -sketch-phases, -portable-scenarios, -cold-floor and -threads only with -source=bool-diff";
        return nullptr;
    }
    if (source == GuidePassSource::BoolDiff && boolDiff.traces.empty()) {
        error = std::string(passName) +
                " with -source=bool-diff requires at least one -evolution-observations=PATH[:WEIGHT]";
        return nullptr;
    }

    if ((seenCcdCount && !seenTargetThreads) || targetTopology.simThreads % targetTopology.ccdCount) {
        error = std::string(passName) + " requires -ccd-count to divide -target-threads";
        return nullptr;
    }
    if (seenTargetThreads)
        targetTopology.coresPerCcd = targetTopology.simThreads / targetTopology.ccdCount;
    return std::make_unique<GuideModelPass>(std::move(top), source, std::move(boolDiff),
                                            explicitGuideUse, targetTopology, std::move(profileSymbols));
}

} // namespace wolvrix::lib::transform::guide
