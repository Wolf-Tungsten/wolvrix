#include "transform/grhsim-guide/model.hpp"

#include <utility>

namespace wolvrix::lib::transform::guide {
namespace {

constexpr std::string_view passName = "grhsim-guide";

class GuideModelPass final : public core::Pass {
public:
    GuideModelPass(std::string top, std::string samplePrefix)
        : Pass(std::string(passName), std::string(passName)), top_(std::move(top)),
          samplePrefix_(std::move(samplePrefix))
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
            auto model = samplePrefix_.empty() ? Model{} : Model::load(*graph, samplePrefix_);
            setSessionValue(modelSessionKey(*graph), std::move(model), std::string(passName));
        } catch (const std::exception& exception) {
            error(exception.what());
            return {.failed = true};
        }
        return {};
    }

private:
    std::string top_;
    std::string samplePrefix_;
};

} // namespace

std::unique_ptr<core::Pass> makeGuideModelPass(std::span<const std::string_view> arguments,
                                               std::string& error)
{
    constexpr std::string_view topPrefix = "-top=";
    constexpr std::string_view samplePrefix = "-sample-signatures=";
    std::string top;
    std::string samples;
    for (const auto argument : arguments) {
        if (argument.starts_with(topPrefix) && argument.size() > topPrefix.size() && top.empty()) {
            top = argument.substr(topPrefix.size());
        } else if (argument.starts_with(samplePrefix) && argument.size() > samplePrefix.size() && samples.empty()) {
            samples = argument.substr(samplePrefix.size());
        } else {
            error = std::string(passName) + " accepts optional -top=NAME and -sample-signatures=PREFIX";
            return nullptr;
        }
    }
    return std::make_unique<GuideModelPass>(std::move(top), std::move(samples));
}

} // namespace wolvrix::lib::transform::guide
