#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-guide/model.hpp"

#include <charconv>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::guide {
Model buildPredefinedModel(const core::Graph& graph);

namespace {

constexpr std::string_view passName = "grhsim-guide";

enum class Source { Unspecified, Profile, Predefined, BoolDiff };

bool parseSize(std::string_view text, std::size_t& out)
{
    if (text.empty())
        return false;
    const auto end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), end, out);
    return ec == std::errc{} && ptr == end;
}

bool parseDouble(std::string_view text, double& out)
{
    if (text.empty())
        return false;
    std::string copy(text);
    char* end = nullptr;
    out = std::strtod(copy.c_str(), &end);
    return end != copy.c_str() && *end == '\0';
}

bool parseWeightedTrace(std::string_view value, WeightedTraceSpec& out)
{
    if (value.empty())
        return false;
    // Allow PATH or PATH:WEIGHT (splitting on the last ':' if suffix parses as a positive number).
    const auto colon = value.rfind(':');
    if (colon != std::string_view::npos && colon > 0 && colon + 1 < value.size()) {
        double weight = 0.0;
        if (parseDouble(value.substr(colon + 1), weight)) {
            if (weight <= 0.0)
                return false;
            out.path = std::filesystem::path(value.substr(0, colon));
            out.weight = weight;
            return true;
        }
    }
    out.path = std::filesystem::path(value);
    out.weight = 1.0;
    return true;
}

class GuideModelPass final : public core::Pass {
public:
    GuideModelPass(std::string top, Source source, std::string samplePrefix,
                   BoolDiffOptions boolDiff, std::optional<GuideUse> explicitGuideUse,
                   std::filesystem::path rdtscWeights, double rdtscBlend,
                   std::filesystem::path scenarioWeights, double scenarioBlend,
                   TargetTopology targetTopology, std::size_t portableScenarios,
                   bool allowCrossTopologyTsv,
                   std::filesystem::path siliconCalPath, double siliconCalTrust)
        : Pass(std::string(passName), std::string(passName)), top_(std::move(top)),
          source_(source), samplePrefix_(std::move(samplePrefix)),
          boolDiff_(std::move(boolDiff)), explicitGuideUse_(explicitGuideUse),
          rdtscWeights_(std::move(rdtscWeights)), rdtscBlend_(rdtscBlend),
          scenarioWeights_(std::move(scenarioWeights)), scenarioBlend_(scenarioBlend),
          targetTopology_(targetTopology), portableScenarios_(portableScenarios),
          allowCrossTopologyTsv_(allowCrossTopologyTsv),
          siliconCalPath_(std::move(siliconCalPath)), siliconCalTrust_(siliconCalTrust)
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
            Model model;
            boolDiff_.targetTopology = targetTopology_;
            boolDiff_.portableScenarios = 0; // Build explicitly below after topology guard resolves.
            if (source_ == Source::Predefined) {
                model = buildPredefinedModel(*graph);
                model.setTargetTopology(targetTopology_);
            } else if (source_ == Source::BoolDiff) {
                model = Model::buildBoolDiff(*graph, boolDiff_);
            } else if (!samplePrefix_.empty()) {
                model = Model::load(*graph, samplePrefix_);
                model.setTargetTopology(targetTopology_);
            }
            if (explicitGuideUse_)
                model.setGuideUse(*explicitGuideUse_);

            // Wave 5.0/5.1 P0.15 + P0.24 Cross-Topology Guard:
            // Never silently transfer incompatible (e.g. 64T xCCD-polluted) external RDTSC/scenario
            // TSVs into single-CCD (8T) builds! If a TSV carries an explicit matching #topology
            // header (threads=N ccds=1), allow it; otherwise block and fall back to portable scenarios.
            const bool envAllowCross = [] {
                const char* v = std::getenv("GRHSIM_ALLOW_CROSS_TOPOLOGY_TSV");
                return v && v[0] == '1' && v[1] == '\0';
            }();
            const bool allowCross = allowCrossTopologyTsv_ || envAllowCross;
            const auto tsvHasMatchingSingleCcdHeader = [&](const std::filesystem::path& p) -> bool {
                if (p.empty())
                    return true;
                std::ifstream in(p);
                if (!in)
                    return false;
                std::string line;
                for (int i = 0; i < 16 && std::getline(in, line); ++i) {
                    if (!line.empty() && line.back() == '\r')
                        line.pop_back();
                    if (line.empty())
                        continue;
                    if (line[0] != '#')
                        break;
                    if (line.starts_with("#topology")) {
                        const std::string wantT = "threads=" + std::to_string(targetTopology_.simThreads);
                        const std::string wantC = "ccds=" + std::to_string(targetTopology_.ccdCount);
                        return line.find(wantT) != std::string::npos && line.find(wantC) != std::string::npos;
                    }
                }
                return false;
            };
            const bool blockExternalTsv = targetTopology_.isSingleCcd() && !allowCross &&
                                          (!tsvHasMatchingSingleCcdHeader(rdtscWeights_) ||
                                           !tsvHasMatchingSingleCcdHeader(scenarioWeights_));
            if (blockExternalTsv && (!rdtscWeights_.empty() || !scenarioWeights_.empty())) {
                info("Single-CCD target (threads=" + std::to_string(targetTopology_.simThreads) +
                     ", ccds=" + std::to_string(targetTopology_.ccdCount) +
                     "): skipping external cross-topology RDTSC/scenario TSV to prevent 64T->8T cost pollution "
                     "(pass -allow-cross-topology-tsv or tag TSV with matching #topology header)");
                rdtscWeights_.clear();
                scenarioWeights_.clear();
                if (source_ == Source::BoolDiff && portableScenarios_ == 0)
                    portableScenarios_ = 96;
            }

            if (!rdtscWeights_.empty()) {
                const auto st = model.loadRdtscWeights(*graph, rdtscWeights_, rdtscBlend_, allowCross);
                info("Loaded RDTSC weights: entries=" + std::to_string(st.entriesParsed) +
                     " states=" + std::to_string(st.stateMatches) +
                     " readStates=" + std::to_string(st.readStateMatches) +
                     " dpis=" + std::to_string(st.dpiMatches) +
                     " values=" + std::to_string(st.valueMatches) +
                     " ops=" + std::to_string(st.opsWeighted) +
                     " totalTicks=" + std::to_string(static_cast<std::uint64_t>(st.totalTicks)) +
                     " scale=" + std::to_string(st.modelToTickScale));
            }
            if (!scenarioWeights_.empty()) {
                const auto st = model.loadScenarioWeights(*graph, scenarioWeights_, scenarioBlend_, allowCross);
                info("Loaded scenario weights: K=" + std::to_string(st.scenarioCount) +
                     " entries=" + std::to_string(st.entriesParsed) +
                     " states=" + std::to_string(st.stateMatches) +
                     " readStates=" + std::to_string(st.readStateMatches) +
                     " dpis=" + std::to_string(st.dpiMatches) +
                     " values=" + std::to_string(st.valueMatches) +
                     " ops=" + std::to_string(st.opsWeighted) +
                     " meanTotalTicks=" + std::to_string(static_cast<std::uint64_t>(st.meanTotalTicks)));
            } else if (portableScenarios_ > 0 && source_ == Source::BoolDiff) {
                const auto st = model.buildPortableScenarios(portableScenarios_, &targetTopology_);
                info("Built portable BoolDiff scenarios: K=" + std::to_string(st.scenarioCount) +
                     " risingCandidates=" + std::to_string(st.risingCandidates) +
                     " workloads=" + std::to_string(st.workloadsCovered) +
                     " opsModeled=" + std::to_string(st.opsModeled) +
                     " opsUnmodeled=" + std::to_string(st.opsUnmodeled) +
                     " targetThreads=" + std::to_string(targetTopology_.simThreads) +
                     " ccds=" + std::to_string(targetTopology_.ccdCount) +
                     " meanBodyTicks=" + std::to_string(static_cast<std::uint64_t>(st.meanTotalTicks)));
            }
            std::filesystem::path calPath = siliconCalPath_;
            double calTrust = siliconCalTrust_;
            if (calPath.empty()) {
                if (const char* envCal = std::getenv("GRHSIM_REPCUT_SILICON_CAL"); envCal && *envCal)
                    calPath = std::filesystem::path(envCal);
            }
            if (const char* envTrust = std::getenv("GRHSIM_REPCUT_CAL_TRUST"); envTrust && *envTrust) {
                double t = calTrust;
                if (parseDouble(envTrust, t))
                    calTrust = std::clamp(t, 0.0, 1.0);
            }
            if (!calPath.empty()) {
                SiliconCalibrationOptions calOpts;
                calOpts.residualTrust = calTrust;
                if (const char* envMin = std::getenv("GRHSIM_REPCUT_CAL_MIN"); envMin && *envMin) {
                    double v = calOpts.minMultiplier;
                    if (parseDouble(envMin, v) && v >= 0.1 && v <= 1.0)
                        calOpts.minMultiplier = v;
                }
                if (const char* envMax = std::getenv("GRHSIM_REPCUT_CAL_MAX"); envMax && *envMax) {
                    double v = calOpts.maxMultiplier;
                    if (parseDouble(envMax, v) && v >= 1.0 && v <= 8.0)
                        calOpts.maxMultiplier = v;
                }
                const auto cst = model.loadSiliconCalibration(*graph, calPath, calOpts);
                if (!cst.valid) {
                    info("Rejected or unreadable P8A silicon calibration: " + calPath.string() +
                         " (falling back to analytical cost model)");
                } else {
                    info("Loaded P8A silicon calibration: valid=1"
                         " regions=" + std::to_string(cst.regionsLoaded) +
                         " states=" + std::to_string(cst.statesLoaded) +
                         " matchedDecls=" + std::to_string(cst.stateDeclsMatched) +
                         " opsCalibrated=" + std::to_string(cst.opsCalibrated) +
                         " meanMult=" + std::to_string(cst.meanMultiplier) +
                         " range=[" + std::to_string(cst.minAppliedMultiplier) + "," +
                         std::to_string(cst.maxAppliedMultiplier) + "]");
                }
            }
            if (const char* envAudit = std::getenv("GRHSIM_JOINT_COVER_AUDIT");
                envAudit && envAudit[0] == '1' && model.supportsJointActivityCover()) {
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
    Source source_;
    std::string samplePrefix_;
    BoolDiffOptions boolDiff_;
    std::optional<GuideUse> explicitGuideUse_;
    std::filesystem::path rdtscWeights_;
    double rdtscBlend_ = 0.85;
    std::filesystem::path scenarioWeights_;
    double scenarioBlend_ = 0.85;
    TargetTopology targetTopology_{};
    std::size_t portableScenarios_ = 0;
    bool allowCrossTopologyTsv_ = false;
    std::filesystem::path siliconCalPath_;
    double siliconCalTrust_ = 1.0;
};

} // namespace

std::unique_ptr<core::Pass> makeGuideModelPass(std::span<const std::string_view> arguments,
                                               std::string& error)
{
    constexpr std::string_view topPrefix = "-top=";
    constexpr std::string_view samplePrefix = "-sample-signatures=";
    constexpr std::string_view sourcePrefix = "-source=";
    constexpr std::string_view stateTracePrefix = "-state-trace=";
    constexpr std::string_view sketchPhasesPrefix = "-sketch-phases=";
    constexpr std::string_view coldFloorPrefix = "-cold-floor=";
    constexpr std::string_view guideUsePrefix = "-guide-use=";
    constexpr std::string_view threadsPrefix = "-threads=";
    constexpr std::string_view rdtscWeightsPrefix = "-rdtsc-weights=";
    constexpr std::string_view rdtscBlendPrefix = "-rdtsc-blend=";
    constexpr std::string_view scenarioWeightsPrefix = "-scenario-weights=";
    constexpr std::string_view scenarioBlendPrefix = "-scenario-blend=";
    constexpr std::string_view targetThreadsPrefix = "-target-threads=";
    constexpr std::string_view ccdCountPrefix = "-ccd-count=";
    constexpr std::string_view portableScenariosPrefix = "-portable-scenarios=";
    constexpr std::string_view allowCrossTsvFlag = "-allow-cross-topology-tsv";
    constexpr std::string_view siliconCalPrefix = "-silicon-cal=";
    constexpr std::string_view siliconCalTrustPrefix = "-silicon-cal-trust=";

    std::string top;
    std::string samples;
    std::string_view sourceStr;
    BoolDiffOptions boolDiff;
    std::optional<GuideUse> explicitGuideUse;
    std::filesystem::path rdtscWeights;
    double rdtscBlend = 0.85;
    std::filesystem::path scenarioWeights;
    double scenarioBlend = 0.85;
    TargetTopology targetTopology{};
    std::size_t portableScenarios = 0;
    bool allowCrossTopologyTsv = false;
    std::filesystem::path siliconCalPath;
    double siliconCalTrust = 1.0;
    bool seenSiliconCalTrust = false;
    bool seenSketchPhases = false;
    bool seenColdFloor = false;
    bool seenThreads = false;
    bool seenRdtscBlend = false;
    bool seenScenarioBlend = false;
    bool seenTargetThreads = false;
    bool seenCcdCount = false;
    bool seenPortableScenarios = false;

    for (const auto argument : arguments) {
        if (argument.starts_with(topPrefix) && argument.size() > topPrefix.size() && top.empty()) {
            top = argument.substr(topPrefix.size());
        } else if (argument.starts_with(samplePrefix) && argument.size() > samplePrefix.size() && samples.empty()) {
            samples = argument.substr(samplePrefix.size());
        } else if (argument.starts_with(sourcePrefix) && argument.size() > sourcePrefix.size() && sourceStr.empty()) {
            sourceStr = argument.substr(sourcePrefix.size());
        } else if (argument.starts_with(stateTracePrefix) && argument.size() > stateTracePrefix.size()) {
            WeightedTraceSpec spec;
            if (!parseWeightedTrace(argument.substr(stateTracePrefix.size()), spec)) {
                error = std::string(passName) + " invalid -state-trace=PATH[:WEIGHT]";
                return nullptr;
            }
            boolDiff.traces.push_back(std::move(spec));
        } else if (argument.starts_with(sketchPhasesPrefix) && !seenSketchPhases) {
            std::size_t phases = 0;
            if (!parseSize(argument.substr(sketchPhasesPrefix.size()), phases)) {
                error = std::string(passName) + " invalid -sketch-phases=N";
                return nullptr;
            }
            boolDiff.sketchPhases = phases;
            seenSketchPhases = true;
        } else if (argument.starts_with(coldFloorPrefix) && !seenColdFloor) {
            double floorVal = 0.0;
            if (!parseDouble(argument.substr(coldFloorPrefix.size()), floorVal) || floorVal < 0.0 || floorVal > 1.0) {
                error = std::string(passName) + " requires -cold-floor in [0, 1]";
                return nullptr;
            }
            boolDiff.coldFloor = floorVal;
            seenColdFloor = true;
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
        } else if (argument.starts_with(threadsPrefix) && !seenThreads) {
            std::size_t n = 0;
            if (!parseSize(argument.substr(threadsPrefix.size()), n)) {
                error = std::string(passName) + " invalid -threads=N";
                return nullptr;
            }
            boolDiff.threads = n;
            seenThreads = true;
        } else if (argument.starts_with(rdtscWeightsPrefix) && argument.size() > rdtscWeightsPrefix.size() &&
                   rdtscWeights.empty()) {
            rdtscWeights = std::filesystem::path(argument.substr(rdtscWeightsPrefix.size()));
        } else if (argument.starts_with(rdtscBlendPrefix) && !seenRdtscBlend) {
            double b = 0.0;
            if (!parseDouble(argument.substr(rdtscBlendPrefix.size()), b) || b < 0.0 || b > 1.0) {
                error = std::string(passName) + " requires -rdtsc-blend in [0, 1]";
                return nullptr;
            }
            rdtscBlend = b;
            seenRdtscBlend = true;
        } else if (argument.starts_with(scenarioWeightsPrefix) && argument.size() > scenarioWeightsPrefix.size() &&
                   scenarioWeights.empty()) {
            scenarioWeights = std::filesystem::path(argument.substr(scenarioWeightsPrefix.size()));
        } else if (argument.starts_with(scenarioBlendPrefix) && !seenScenarioBlend) {
            double b = 0.0;
            if (!parseDouble(argument.substr(scenarioBlendPrefix.size()), b) || b < 0.0 || b > 1.0) {
                error = std::string(passName) + " requires -scenario-blend in [0, 1]";
                return nullptr;
            }
            scenarioBlend = b;
            seenScenarioBlend = true;
        } else if (argument.starts_with(targetThreadsPrefix) && !seenTargetThreads) {
            std::size_t t = 0;
            if (!parseSize(argument.substr(targetThreadsPrefix.size()), t) || t == 0) {
                error = std::string(passName) + " requires positive -target-threads=N";
                return nullptr;
            }
            const auto prevCcds = targetTopology.ccdCount;
            targetTopology = TargetTopology::forThreads(static_cast<std::uint32_t>(t));
            if (seenCcdCount)
                targetTopology.ccdCount = prevCcds;
            seenTargetThreads = true;
        } else if (argument.starts_with(ccdCountPrefix) && !seenCcdCount) {
            std::size_t c = 0;
            if (!parseSize(argument.substr(ccdCountPrefix.size()), c) || c == 0) {
                error = std::string(passName) + " requires positive -ccd-count=C";
                return nullptr;
            }
            targetTopology.ccdCount = static_cast<std::uint32_t>(c);
            seenCcdCount = true;
        } else if (argument.starts_with(portableScenariosPrefix) && !seenPortableScenarios) {
            std::size_t k = 0;
            if (!parseSize(argument.substr(portableScenariosPrefix.size()), k)) {
                error = std::string(passName) + " invalid -portable-scenarios=K";
                return nullptr;
            }
            portableScenarios = k;
            seenPortableScenarios = true;
        } else if (argument == allowCrossTsvFlag && !allowCrossTopologyTsv) {
            allowCrossTopologyTsv = true;
        } else if (argument.starts_with(siliconCalPrefix) && argument.size() > siliconCalPrefix.size() &&
                   siliconCalPath.empty()) {
            siliconCalPath = std::filesystem::path(argument.substr(siliconCalPrefix.size()));
        } else if (argument.starts_with(siliconCalTrustPrefix) && !seenSiliconCalTrust) {
            double t = 1.0;
            if (!parseDouble(argument.substr(siliconCalTrustPrefix.size()), t) || t < 0.0 || t > 1.0) {
                error = std::string(passName) + " requires -silicon-cal-trust in [0, 1]";
                return nullptr;
            }
            siliconCalTrust = t;
            seenSiliconCalTrust = true;
        } else {
            error = std::string(passName) +
                    " accepts optional -top=NAME, -source=profile|predefined|bool-diff, "
                    "-sample-signatures=PREFIX, -state-trace=PATH[:WEIGHT], -sketch-phases=N, "
                    "-cold-floor=F, -threads=N, -rdtsc-weights=PATH, -rdtsc-blend=F, "
                    "-scenario-weights=PATH, -scenario-blend=F, -target-threads=N, "
                    "-ccd-count=C, -portable-scenarios=K, -allow-cross-topology-tsv and "
                    "-guide-use=placement-only|full";
            return nullptr;
        }
    }

    Source source = Source::Unspecified;
    if (!sourceStr.empty()) {
        if (sourceStr == "profile") {
            source = Source::Profile;
        } else if (sourceStr == "predefined") {
            source = Source::Predefined;
        } else if (sourceStr == "bool-diff") {
            source = Source::BoolDiff;
        } else {
            error = std::string(passName) + " requires -source=profile|predefined|bool-diff";
            return nullptr;
        }
    }

    if (!samples.empty() && !boolDiff.traces.empty()) {
        error = std::string(passName) + " cannot combine -sample-signatures and -state-trace";
        return nullptr;
    }
    if (source == Source::Unspecified)
        source = boolDiff.traces.empty() ? Source::Profile : Source::BoolDiff;

    if (source != Source::Profile && !samples.empty()) {
        error = std::string(passName) + " accepts -sample-signatures only with the profile source";
        return nullptr;
    }
    if (source != Source::BoolDiff && (!boolDiff.traces.empty() || seenSketchPhases || seenColdFloor)) {
        error = std::string(passName) + " accepts -state-trace, -sketch-phases and -cold-floor only with -source=bool-diff";
        return nullptr;
    }
    if (source == Source::BoolDiff && boolDiff.traces.empty()) {
        error = std::string(passName) + " with -source=bool-diff requires at least one -state-trace=PATH[:WEIGHT]";
        return nullptr;
    }
    if (explicitGuideUse)
        boolDiff.guideUse = *explicitGuideUse;
    if (seenRdtscBlend && rdtscWeights.empty()) {
        error = std::string(passName) + " requires -rdtsc-weights=PATH when -rdtsc-blend is set";
        return nullptr;
    }
    if (seenScenarioBlend && scenarioWeights.empty()) {
        error = std::string(passName) + " requires -scenario-weights=PATH when -scenario-blend is set";
        return nullptr;
    }

    return std::make_unique<GuideModelPass>(std::move(top), source, std::move(samples),
                                            std::move(boolDiff), explicitGuideUse,
                                            std::move(rdtscWeights), rdtscBlend,
                                            std::move(scenarioWeights), scenarioBlend,
                                            targetTopology, portableScenarios,
                                            allowCrossTopologyTsv,
                                            std::move(siliconCalPath), siliconCalTrust);
}

} // namespace wolvrix::lib::transform::guide
