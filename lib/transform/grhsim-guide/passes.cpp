#include "transform/grhsim-guide/model.hpp"

#include <utility>

namespace wolvrix::lib::transform::guide {
namespace {

constexpr std::string_view passName = "grhsim-guide-model";

class GuideModelPass final : public core::Pass {
public:
    explicit GuideModelPass(std::string top)
        : Pass(std::string(passName), std::string(passName)), top_(std::move(top))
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
        setSessionValue(modelSessionKey(*graph), Model{}, std::string(passName));
        return {};
    }

private:
    std::string top_;
};

} // namespace

std::unique_ptr<core::Pass> makeGuideModelPass(std::span<const std::string_view> arguments,
                                               std::string& error)
{
    if (arguments.empty())
        return std::make_unique<GuideModelPass>(std::string{});

    constexpr std::string_view topPrefix = "-top=";
    const auto argument = arguments.front();
    if (arguments.size() == 1 && argument.starts_with(topPrefix) && argument.size() > topPrefix.size())
        return std::make_unique<GuideModelPass>(std::string(argument.substr(topPrefix.size())));

    error = std::string(passName) + " accepts only an optional -top=NAME";
    return nullptr;
}

} // namespace wolvrix::lib::transform::guide
