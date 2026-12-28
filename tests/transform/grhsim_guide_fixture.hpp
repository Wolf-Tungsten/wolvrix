#pragma once

#include "transform/grhsim-guide/model.hpp"

namespace wolvrix::lib::transform::guide {

Model buildPredefinedModel(const core::Graph& graph);

struct GuideModelFixture {
    static constexpr auto load = &Model::load;
    static constexpr auto buildBoolDiff = &Model::buildBoolDiff;

    static void publish(core::SessionStore& session, const core::Graph& graph, Model model) {
        session.insert_or_assign(modelSessionKey(graph),
                                 std::make_unique<core::SessionSlotValue<Model>>(std::move(model), "grhsim-guide"));
    }

    static void loadTicks(Model& model, const core::Graph& graph, const std::filesystem::path& path) {
        model.loadRdtscWeights(graph, path);
    }

    static ScenarioLoadStats loadScenarios(Model& model, const core::Graph& graph,
                                            const std::filesystem::path& path, double blend, bool allowCross) {
        return model.loadScenarioWeights(graph, path, blend, allowCross);
    }

    static SiliconCalibrationStats calibrate(Model& model, const core::Graph& graph,
                                              const std::filesystem::path& path,
                                              const SiliconCalibrationOptions& options) {
        return model.loadSiliconCalibration(graph, path, options);
    }
};

}
