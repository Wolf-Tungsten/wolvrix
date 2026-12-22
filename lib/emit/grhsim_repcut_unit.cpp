#include "grhsim_repcut_unit.hpp"

#include "emit/grhsim_cpp.hpp"
#include "transform/accumulate_sink.hpp"
#include "transform/activity_schedule.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::emit::detail
{
    namespace
    {
        using wolvrix::lib::grh::ValueId;
        using wolvrix::lib::grh::ValueIdHash;

        bool isIdentifier(std::string_view text)
        {
            if (text.empty() || (!std::isalpha(static_cast<unsigned char>(text.front())) &&
                                 text.front() != '_'))
            {
                return false;
            }
            for (unsigned char ch : text)
            {
                if (!std::isalnum(ch) && ch != '_')
                {
                    return false;
                }
            }
            return true;
        }

        std::string portType(std::int64_t width)
        {
            if (width <= 1) return "bool";
            if (width <= 8) return "std::uint8_t";
            if (width <= 16) return "std::uint16_t";
            if (width <= 32) return "std::uint32_t";
            if (width <= 64) return "std::uint64_t";
            return "std::array<std::uint64_t, " + std::to_string((width + 63) / 64) + ">";
        }

        // Only the private simulation clone has no observable internal names.
        // Snapshot the IDs because removing an op invalidates graph.operations().
        void propagateLogicCopies(wolvrix::lib::grh::Graph &graph)
        {
            using namespace wolvrix::lib::grh;
            const auto ids = graph.operations();
            const std::vector<OperationId> ops(ids.begin(), ids.end());
            for (const OperationId id : ops)
            {
                if (graph.opKind(id) != OperationKind::kAssign || !graph.opAttrs(id).empty())
                    continue;
                const auto operands = graph.opOperands(id);
                const auto results = graph.opResults(id);
                if (operands.size() != 1u || results.size() != 1u) continue;
                const ValueId source = operands.front();
                const ValueId result = results.front();
                if (source == result || graph.valueType(source) != ValueType::Logic ||
                    graph.valueType(result) != ValueType::Logic || graph.valueIsInput(result) ||
                    graph.valueIsOutput(result) || graph.valueIsInout(result) ||
                    graph.valueWidth(source) != graph.valueWidth(result) ||
                    graph.valueSigned(source) != graph.valueSigned(result))
                    continue;
                // Keep the consumer sets of storage-intent producers intact.
                const OperationId def = graph.valueDef(source);
                if (def.valid() && graph.opAttr(def, "regToMem.intent.group")) continue;
                if (graph.eraseOp(id, std::array<ValueId, 1>{source}))
                    graph.eraseValue(result);
            }
        }

        struct UnitCloneGuard
        {
            wolvrix::lib::grh::Design &design;
            std::string name;
            ~UnitCloneGuard() { design.deleteGraph(name); }
        };

        void forwardPassDiagnostics(const wolvrix::lib::transform::PassDiagnostics &source,
                                    EmitDiagnostics *destination)
        {
            if (!destination) return;
            for (const auto &diagnostic : source.messages())
            {
                const std::string text = "GrhSIM RepCut activity-schedule: " + diagnostic.message;
                switch (diagnostic.kind)
                {
                case EmitDiagnosticKind::Error: destination->error(text, diagnostic.context); break;
                case EmitDiagnosticKind::Warning: destination->warning(text, diagnostic.context); break;
                case EmitDiagnosticKind::Info: destination->info(text, diagnostic.context); break;
                case EmitDiagnosticKind::Debug: destination->debug(text, diagnostic.context); break;
                }
            }
        }
    }

    EmitResult emitGrhSimRepCutUnit(wolvrix::lib::grh::Design &clonedDesign,
                                    std::string_view graphName,
                                    std::string_view adapterName,
                                    std::span<const GrhSimRepCutPort> ports,
                                    const std::filesystem::path &packageDir,
                                    const EmitOptions &options,
                                    EmitDiagnostics *diagnostics)
    {
        EmitResult result;
        try
        {
            if (!isIdentifier(adapterName))
            {
                throw std::runtime_error("invalid GrhSIM RepCut adapter identifier");
            }
            const auto *source = clonedDesign.findGraph(graphName);
            if (!source) throw std::runtime_error("GrhSIM RepCut unit graph not found");
            if (!source->inoutPorts().empty())
            {
                throw std::runtime_error("GrhSIM RepCut units do not support inout ports");
            }
            if (ports.size() != source->inputPorts().size() + source->outputPorts().size())
            {
                throw std::runtime_error("GrhSIM RepCut adapter must map every graph port");
            }

            const std::string modelName = std::string(adapterName) + "_model";
            const auto dirtyTrackingIt = options.attributes.find("input_dirty_tracking");
            const bool inputDirtyTracking = dirtyTrackingIt != options.attributes.end() &&
                                            (dirtyTrackingIt->second == "1" ||
                                             dirtyTrackingIt->second == "true" ||
                                             dirtyTrackingIt->second == "on");
            std::vector<std::size_t> trackedPorts;
            if (inputDirtyTracking)
            {
                const auto names = options.attributes.find("tracked_input_ports");
                if (names == options.attributes.end()) throw std::runtime_error("missing tracked_input_ports");
                std::istringstream list(names->second);
                std::string member;
                while (std::getline(list, member, ','))
                {
                    const auto port = std::find_if(ports.begin(), ports.end(), [&](const auto &entry) {
                        return entry.input && entry.memberName == member;
                    });
                    if (port == ports.end()) throw std::runtime_error("invalid tracked input: " + member);
                    trackedPorts.push_back(static_cast<std::size_t>(port - ports.begin()));
                }
            }
            auto &graph = clonedDesign.cloneGraph(graphName, modelName);
            UnitCloneGuard guard{clonedDesign, modelName};
            std::vector<ValueId> values;
            std::vector<std::string> modelMembers;
            std::unordered_set<std::string> usedAdapterMembers;
            std::unordered_set<std::string> usedGraphPorts;
            values.reserve(ports.size());
            modelMembers.reserve(ports.size());
            for (const auto &port : ports)
            {
                const std::string direction = port.input ? "input:" : "output:";
                const std::string memberPrefix = port.input ? "in_" : "out_";
                if (!isIdentifier(port.memberName) || !port.memberName.starts_with(memberPrefix) ||
                    !usedAdapterMembers.insert(port.memberName).second ||
                    !usedGraphPorts.insert(direction + port.graphName).second)
                {
                    throw std::runtime_error("invalid or duplicate GrhSIM RepCut port mapping: " + port.graphName);
                }
                const ValueId value = port.input ? graph.inputPortValue(port.graphName)
                                                 : graph.outputPortValue(port.graphName);
                if (!value.valid() || graph.valueType(value) != wolvrix::lib::grh::ValueType::Logic ||
                    port.width <= 0 || graph.valueWidth(value) != port.width)
                {
                    throw std::runtime_error("GrhSIM RepCut port is missing or has incompatible shape: " + port.graphName);
                }
                values.push_back(value);
            }
            // Canonical names on the private clone avoid C++ keyword/sanitizer
            // collisions in arbitrary RTL port names. The source graph is intact.
            for (const auto &port : ports)
            {
                if (port.input) graph.removeInputPort(port.graphName);
                else graph.removeOutputPort(port.graphName);
            }
            std::unordered_map<ValueId, std::string, ValueIdHash> inputMemberByValue;
            for (std::size_t i = 0; i < ports.size(); ++i)
            {
                const auto &port = ports[i];
                std::string member = "repcut_port_" + std::to_string(i);
                if (port.input)
                {
                    // GrhSIM exposes one public input per ValueId. Preserve
                    // aliases in the adapter without duplicate model fields.
                    auto [entry, inserted] = inputMemberByValue.emplace(values[i], member);
                    member = entry->second;
                    if (inserted) graph.bindInputPort(member, values[i]);
                }
                else graph.bindOutputPort(member, values[i]);
                modelMembers.push_back(std::move(member));
            }

            const auto parseBoolFlag = [&](std::string_view attrKey, const char *envName)
            {
                if (const auto it = options.attributes.find(std::string(attrKey)); it != options.attributes.end())
                {
                    return it->second == "1" || it->second == "true" ||
                           it->second == "yes" || it->second == "on";
                }
                const char *env = std::getenv(envName);
                return env != nullptr &&
                       (std::string_view(env) == "1" || std::string_view(env) == "true" ||
                        std::string_view(env) == "yes" || std::string_view(env) == "on");
            };
            // Preserve the training graph and its operation-to-profile mapping.
            const bool probe = parseBoolFlag("emit_pgo_probe_hooks", "WOLVRIX_GRHSIM_EMIT_PGO_HOOKS");
            if (!probe && parseBoolFlag("repcut_propagate_copies", "WOLVRIX_REPCUT_PROPAGATE_COPIES"))
                propagateLogicCopies(graph);
            if (const auto it = options.attributes.find("repcut_dedup_logic");
                !probe && it != options.attributes.end() && it->second == "1")
            {
                const auto counts = deduplicateRepCutLogic(graph);
                if (diagnostics)
                    diagnostics->info("GrhSIM RepCut logic dedup " + modelName +
                                      " identities=" + std::to_string(counts.identities) +
                                      " duplicates=" + std::to_string(counts.duplicates));
            }

            const auto accumulateBankIt = options.attributes.find("accumulate_bank");
            const char *accumulateBankEnv = std::getenv("WOLVRIX_GRHSIM_ACCUMULATE_BANK");
            const bool accumulateBank = accumulateBankIt != options.attributes.end()
                ? (accumulateBankIt->second == "1" || accumulateBankIt->second == "true" ||
                   accumulateBankIt->second == "yes" || accumulateBankIt->second == "on")
                : (accumulateBankEnv == nullptr ||
                   (std::string_view(accumulateBankEnv) != "0" &&
                    std::string_view(accumulateBankEnv) != "false" &&
                    std::string_view(accumulateBankEnv) != "no" &&
                    std::string_view(accumulateBankEnv) != "off"));

            wolvrix::lib::transform::SessionStore session;
            wolvrix::lib::transform::PassManager manager;
            manager.options().session = &session;
            if (accumulateBank)
            {
                manager.options().keepDeclaredSymbols = false;
                wolvrix::lib::transform::AccumulateSinkOptions bankOptions;
                bankOptions.mode = wolvrix::lib::transform::AccumulateSinkOptions::Mode::Bank;
                bankOptions.path = modelName;
                manager.addPass(std::make_unique<wolvrix::lib::transform::AccumulateSinkPass>(bankOptions));
            }
            wolvrix::lib::transform::ActivityScheduleOptions scheduleOptions;
            scheduleOptions.path = modelName;
            if (const auto it = options.attributes.find("repcut_activity_pack");
                !probe && it != options.attributes.end() && it->second == "1")
            {
                configureActivityPacking(options, scheduleOptions);
                // Leave room to coalesce peers that fire together. The DP
                // charges the extra work of mixing hot and cold clusters.
                scheduleOptions.maxOpInComputeSupernode *= 2;
            }
            manager.addPass(std::make_unique<wolvrix::lib::transform::ActivitySchedulePass>(scheduleOptions));
            wolvrix::lib::transform::PassDiagnostics scheduleDiagnostics;
            const auto scheduled = manager.run(clonedDesign, scheduleDiagnostics);
            forwardPassDiagnostics(scheduleDiagnostics, diagnostics);
            if (!scheduled.success || scheduleDiagnostics.hasError())
            {
                result.success = false;
                return result;
            }

            const auto modelDir = packageDir / "grhsim" / adapterName;
            EmitOptions modelOptions = options;
            modelOptions.attributes.erase("accumulate_bank");
            modelOptions.attributes.erase("repcut_propagate_copies");
            modelOptions.attributes.erase("repcut_dedup_logic");
            modelOptions.attributes.erase("repcut_activity_pack");
            modelOptions.attributes.erase("repcut_producer_order");
            if (!probe && parseBoolFlag("repcut_producer_order", "WOLVRIX_REPCUT_PRODUCER_ORDER"))
                modelOptions.attributes["producer_order"] = "1";
            modelOptions.outputDir = modelDir.string();
            modelOptions.outputFilename.reset();
            modelOptions.topOverrides = {modelName};
            modelOptions.session = &session;
            modelOptions.sessionPathPrefix = modelName;
            modelOptions.attributes["waveform"] = "off";
            // Package emission keeps per-model counters disabled by default,
            // but a private diagnostic run may opt into the same eval trace
            // used by the direct GrhSIM emitter.  The environment escape hatch
            // is deliberately narrow so normal package behavior is unchanged.
            const char *diagnosticPerf = std::getenv("WOLVRIX_GRHSIM_REPCUT_PERF");
            modelOptions.attributes["perf"] =
                diagnosticPerf != nullptr && std::string_view(diagnosticPerf) == "eval" ? "eval" : "off";
            if (inputDirtyTracking)
            {
                std::string canonical;
                for (std::size_t index : trackedPorts)
                {
                    if (!canonical.empty()) canonical += ',';
                    canonical += modelMembers.at(index);
                }
                modelOptions.attributes["tracked_input_ports"] = canonical;
            }
            std::size_t trackedOutputCount = 0;
            std::string canonicalOutputs;
            if (const auto it = options.attributes.find("tracked_output_ports"); it != options.attributes.end())
            {
                std::istringstream list(it->second);
                std::string member;
                while (std::getline(list, member, ','))
                {
                    const auto port = std::find_if(ports.begin(), ports.end(), [&](const auto &entry) {
                        return !entry.input && entry.memberName == member;
                    });
                    if (port == ports.end()) throw std::runtime_error("invalid tracked output: " + member);
                    if (!canonicalOutputs.empty()) canonicalOutputs += ',';
                    canonicalOutputs += modelMembers.at(static_cast<std::size_t>(port - ports.begin()));
                    ++trackedOutputCount;
                }
            }
            modelOptions.attributes["tracked_output_ports"] = canonicalOutputs;
            modelOptions.attributes.erase("fused_posedge_clock_port");
            bool hasFusedPosedgeClock = false;
            if (const auto clockIt = options.attributes.find("fused_posedge_clock_port");
                clockIt != options.attributes.end() && !clockIt->second.empty())
            {
                const auto port = std::find_if(ports.begin(), ports.end(), [&](const auto &entry) {
                    return entry.input && entry.memberName == clockIt->second;
                });
                if (port == ports.end())
                {
                    throw std::runtime_error("invalid fused_posedge_clock_port: " + clockIt->second);
                }
                modelOptions.attributes["fused_posedge_clock_port"] =
                    modelMembers.at(static_cast<std::size_t>(port - ports.begin()));
                hasFusedPosedgeClock = true;
            }
            EmitGrhSimCpp emitter(diagnostics);
            result = emitter.emit(clonedDesign, modelOptions);
            if (!result.success) return result;

            // grhsim.mk tracks sources at package root. Names include the
            // unique adapter/model stem, so independent units cannot collide.
            // Move only artifacts from this emit (with copy fallback on EXDEV),
            // eliminating ~1.6 GB of duplicate source writes and disk usage.
            for (auto &artifact : result.artifacts)
            {
                const std::filesystem::path path(artifact);
                if (path.extension() != ".cpp" && path.extension() != ".hpp" && path.extension() != ".bin") continue;
                const auto flatPath = packageDir / path.filename();
                std::error_code ec;
                std::filesystem::rename(path, flatPath, ec);
                if (ec)
                {
                    std::filesystem::copy_file(path, flatPath,
                                               std::filesystem::copy_options::overwrite_existing);
                    std::filesystem::remove(path, ec);
                }
                artifact = flatPath.string();
            }

            const bool skipEmptyUpdate =
                parseBoolFlag("repcut_skip_empty_update", "WOLVRIX_REPCUT_SKIP_EMPTY_UPDATE");
            const bool repcutInputSummary =
                parseBoolFlag("repcut_input_summary", "WOLVRIX_REPCUT_INPUT_SUMMARY");
            const bool compactInputChanges =
                parseBoolFlag("compact_input_changes", "WOLVRIX_GRHSIM_COMPACT_INPUT_CHANGES");
            const bool repcutBitmaskBoundary =
                parseBoolFlag("repcut_bitmask_boundary", "WOLVRIX_REPCUT_BITMASK_BOUNDARY");
            const bool useBitmaskOutputs =
                repcutBitmaskBoundary && skipEmptyUpdate && trackedOutputCount > 0u;
            const bool useBitmaskInputWords =
                repcutBitmaskBoundary && repcutInputSummary && inputDirtyTracking;
            const std::size_t trackedOutputWords = (trackedOutputCount + 63u) / 64u;
            const std::size_t trackedInputWords =
                std::max<std::size_t>(1u, (trackedPorts.size() + 63u) / 64u);
            const std::size_t inputChangeStride = compactInputChanges ? 1u : 64u;

            const auto headerPath = packageDir / (std::string(adapterName) + ".h");
            const auto sourcePath = packageDir / (std::string(adapterName) + ".cpp");
            const std::string modelClass = "GrhSIM_" + modelName;
            std::ofstream header(headerPath);
            std::ofstream implementation(sourcePath);
            if (!header || !implementation)
            {
                throw std::runtime_error("cannot open GrhSIM RepCut adapter outputs");
            }
            header << "#pragma once\n\n#include <array>\n";
            header << "#include <cstdint>\n#include <memory>\n\n";
            header << "class " << modelClass << ";\n\n";
            header << "class " << adapterName << " final {\n";
            header << "  std::unique_ptr<" << modelClass << "> model_;\npublic:\n";
            header << "  " << adapterName << "();\n  ~" << adapterName << "();\n";
            header << "  " << adapterName << "(const " << adapterName << " &) = delete;\n";
            header << "  " << adapterName << " &operator=(const " << adapterName << " &) = delete;\n";
            header << "  void init();\n  void eval();\n";
            if (inputDirtyTracking)
            {
                header << "  void eval_tracked();\n";
                if (repcutInputSummary)
                {
                    header << "  void eval_tracked_repcut(bool anyChanged);\n";
                    if (hasFusedPosedgeClock)
                    {
                        header << "  void eval_fused_posedge_repcut(bool anyChanged);\n";
                    }
                }
            }
            if (skipEmptyUpdate)
            {
                if (trackedOutputCount)
                {
                    header << "  [[nodiscard]] bool any_output_changed() const noexcept;\n";
                }
                else
                {
                    header << "  [[nodiscard]] bool any_output_changed() const noexcept { return false; }\n";
                }
            }
            header << "  void set_runtime_profile_enabled(bool enabled);\n";
            header << "  void dump_runtime_profile() const;\n";
            for (const auto &port : ports)
            {
                header << "  " << portType(port.width) << " &" << port.memberName << ";\n";
            }
            if (trackedOutputCount)
            {
                if (useBitmaskOutputs)
                {
                    header << "  const std::array<std::uint64_t, " << trackedOutputWords << ">& output_change_words_;\n";
                    header << "  const bool& output_changes_first_eval_;\n";
                }
                else
                {
                    header << "  const std::array<std::uint8_t, " << trackedOutputCount << ">& output_changes_;\n";
                }
            }
            if (inputDirtyTracking)
            {
                if (useBitmaskInputWords)
                {
                    header << "  alignas(64) std::array<std::uint64_t, "
                           << trackedInputWords
                           << "> input_change_words_{};\n";
                }
                else
                {
                    header << "  alignas(64) std::array<std::int8_t, "
                           << trackedPorts.size() * inputChangeStride
                           << "> input_changes_{};\n";
                }
            }
            header << "};\n";
            // Keep each model's runtime helper definitions in a separate TU.
            implementation << "#include \"" << adapterName << ".h\"\n";
            implementation << "#include \"grhsim_" << modelName << ".hpp\"\n\n";
            implementation << adapterName << "::" << adapterName << "()\n"
                           << "    : model_(std::make_unique<" << modelClass << ">())";
            for (std::size_t i = 0; i < ports.size(); ++i)
            {
                implementation << ",\n      " << ports[i].memberName << "(model_->" << modelMembers[i] << ")";
            }
            if (trackedOutputCount)
            {
                if (useBitmaskOutputs)
                {
                    implementation << ",\n      output_change_words_(model_->output_change_words_)"
                                   << ",\n      output_changes_first_eval_(model_->output_changes_first_eval_)";
                }
                else
                {
                    implementation << ",\n      output_changes_(model_->output_changes_)";
                }
            }
            implementation << " {\n  model_->init();\n";
            implementation << "}\n\n";
            implementation << adapterName << "::~" << adapterName << "() = default;\n\n";
            implementation << "void " << adapterName << "::init() { model_->init();";
            if (inputDirtyTracking)
            {
                implementation << (useBitmaskInputWords ? " input_change_words_.fill(0);" : " input_changes_.fill(0);");
            }
            implementation << " }\n";
            implementation << "void " << adapterName << "::eval() { model_->eval(); }\n";
            if (inputDirtyTracking)
            {
                if (useBitmaskInputWords)
                {
                    implementation << "void " << adapterName << "::eval_tracked() {\n"
                                   << "  model_->eval_with_input_change_words(input_change_words_.data(), true);\n"
                                   << "  input_change_words_.fill(0);\n"
                                   << "}\n";
                    implementation << "void " << adapterName << "::eval_tracked_repcut(bool anyChanged) {\n"
                                   << "  model_->eval_with_input_change_words(input_change_words_.data(), anyChanged);\n"
                                   << "  if (anyChanged) {\n"
                                   << "    input_change_words_.fill(0);\n"
                                   << "  }\n"
                                   << "}\n";
                    if (hasFusedPosedgeClock)
                    {
                        implementation << "void " << adapterName << "::eval_fused_posedge_repcut(bool anyChanged) {\n"
                                       << "  model_->eval_with_fused_posedge_words(input_change_words_.data(), anyChanged);\n"
                                       << "  if (anyChanged) {\n"
                                       << "    input_change_words_.fill(0);\n"
                                       << "  }\n"
                                       << "}\n";
                    }
                }
                else
                {
                    implementation << "void " << adapterName << "::eval_tracked() {\n"
                                   << "  model_->eval_with_input_changes(input_changes_.data());\n";
                    if (compactInputChanges)
                    {
                        implementation << "  input_changes_.fill(0);\n";
                    }
                    else
                    {
                        implementation << "  for (std::size_t i = 0; i < input_changes_.size(); i += 64u) {\n"
                                       << "    if (input_changes_[i]) input_changes_[i] = 0;\n"
                                       << "  }\n";
                    }
                    implementation << "}\n";
                    if (repcutInputSummary)
                    {
                        implementation << "void " << adapterName << "::eval_tracked_repcut(bool anyChanged) {\n"
                                       << "  model_->eval_with_input_changes(input_changes_.data(), anyChanged);\n"
                                       << "  if (anyChanged) {\n";
                        if (compactInputChanges)
                        {
                            implementation << "    input_changes_.fill(0);\n";
                        }
                        else
                        {
                            implementation << "    for (std::size_t i = 0; i < input_changes_.size(); i += 64u) {\n"
                                           << "      if (input_changes_[i]) input_changes_[i] = 0;\n"
                                           << "    }\n";
                        }
                        implementation << "  }\n"
                                       << "}\n";
                        if (hasFusedPosedgeClock)
                        {
                            implementation << "void " << adapterName << "::eval_fused_posedge_repcut(bool anyChanged) {\n"
                                           << "  model_->eval_with_fused_posedge(input_changes_.data(), anyChanged);\n"
                                           << "  if (anyChanged) {\n";
                            if (compactInputChanges)
                            {
                                implementation << "    input_changes_.fill(0);\n";
                            }
                            else
                            {
                                implementation << "    for (std::size_t i = 0; i < input_changes_.size(); i += 64u) {\n"
                                               << "      if (input_changes_[i]) input_changes_[i] = 0;\n"
                                               << "    }\n";
                            }
                            implementation << "  }\n"
                                           << "}\n";
                        }
                    }
                }
            }
            if (skipEmptyUpdate && trackedOutputCount)
            {
                implementation << "bool " << adapterName
                               << "::any_output_changed() const noexcept { return model_->any_output_changed_; }\n";
            }
            implementation << "void " << adapterName
                           << "::set_runtime_profile_enabled(bool enabled) { model_->set_runtime_profile_enabled(enabled); }\n";
            implementation << "void " << adapterName
                           << "::dump_runtime_profile() const { model_->dump_runtime_profile(); }\n";
            header.close();
            implementation.close();
            if (!header || !implementation)
            {
                throw std::runtime_error("failed writing GrhSIM RepCut adapter outputs");
            }
            result.artifacts.push_back(headerPath.string());
            result.artifacts.push_back(sourcePath.string());
        }
        catch (const std::exception &error)
        {
            result.success = false;
            if (diagnostics) diagnostics->error(error.what(), std::string(graphName));
        }
        return result;
    }
}
