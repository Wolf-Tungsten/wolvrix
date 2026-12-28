#pragma once

#include "transform/pass_factory.hpp"

#include <stdexcept>
#include <vector>

namespace {

class TestGeneration {
public:
    explicit TestGeneration(std::initializer_list<std::string> arguments)
        : previous_(active_), scope_(&options_) {
        if (previous_) arguments_ = previous_->arguments_;
        arguments_.insert(arguments_.end(), arguments.begin(), arguments.end());
        std::string error;
        for (const auto& argument : arguments_) {
            if (!options_.parse(argument, error)) throw std::runtime_error(error);
        }
        active_ = this;
    }

    ~TestGeneration() { active_ = previous_; }

    static auto makePass(std::string_view name, std::span<const std::string_view> arguments,
                         std::string& error) {
        std::vector<std::string_view> combined(arguments.begin(), arguments.end());
        if (active_) {
            for (const auto& argument : active_->arguments_) combined.push_back(argument);
        }
        return wolvrix::lib::transform::makePass(name, combined, error);
    }

private:
    inline static thread_local const TestGeneration* active_ = nullptr;
    const TestGeneration* previous_;
    std::vector<std::string> arguments_;
    wolvrix::lib::core::GenerationOptions options_;
    wolvrix::lib::core::GenerationScope scope_;
};

}
