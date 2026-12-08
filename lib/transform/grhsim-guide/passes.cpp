#include "transform/grhsim-guide/model.hpp"

#include <utility>

namespace wolvrix::lib::transform::guide {
Model buildPredefinedModel(const core::Graph& graph);

namespace {

constexpr std::string_view passName = "grhsim-guide";

enum class Source { Profile, Predefined };

class GuideModelPass final : public core::Pass {
public:
    GuideModelPass(std::string top, Source source, std::string samplePrefix)
        : Pass(std::string(passName), std::string(passName)), top_(std::move(top)),
          source_(source), samplePrefix_(std::move(samplePrefix))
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
            auto model = source_ == Source::Predefined ? buildPredefinedModel(*graph) :
                         samplePrefix_.empty() ? Model{} : Model::load(*graph, samplePrefix_);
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
};

} // namespace

std::unique_ptr<core::Pass> makeGuideModelPass(std::span<const std::string_view> arguments,
                                               std::string& error)
{
    constexpr std::string_view topPrefix = "-top=";
    constexpr std::string_view samplePrefix = "-sample-signatures=";
    constexpr std::string_view sourcePrefix = "-source=";
    std::string top;
    std::string samples;
    std::string_view source;
    for (const auto argument : arguments) {
        if (argument.starts_with(topPrefix) && argument.size() > topPrefix.size() && top.empty()) {
            top = argument.substr(topPrefix.size());
        } else if (argument.starts_with(samplePrefix) && argument.size() > samplePrefix.size() && samples.empty()) {
            samples = argument.substr(samplePrefix.size());
        } else if (argument.starts_with(sourcePrefix) && argument.size() > sourcePrefix.size() && source.empty()) {
            source = argument.substr(sourcePrefix.size());
        } else {
            error = std::string(passName) +
                    " accepts optional -top=NAME, -source=profile|predefined and -sample-signatures=PREFIX";
            return nullptr;
        }
    }
    if (!source.empty() && source != "profile" && source != "predefined") {
        error = std::string(passName) + " requires -source=profile|predefined";
        return nullptr;
    }
    if (source == "predefined" && !samples.empty()) {
        error = std::string(passName) + " accepts -sample-signatures only with the profile source";
        return nullptr;
    }
    return std::make_unique<GuideModelPass>(std::move(top), source == "predefined" ? Source::Predefined : Source::Profile,
                                            std::move(samples));
}

} // namespace wolvrix::lib::transform::guide
