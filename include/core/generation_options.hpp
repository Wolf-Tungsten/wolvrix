#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <string_view>

namespace wolvrix::lib::core {

class GenerationOptions {
public:
    bool parse(std::string_view argument, std::string& error);
    const char* find(std::string_view key) const noexcept;
    bool empty() const noexcept { return values_.empty(); }

private:
    std::map<std::string, std::string, std::less<>> values_;
};

class GenerationScope {
public:
    explicit GenerationScope(const GenerationOptions* options) noexcept;
    ~GenerationScope();
    GenerationScope(const GenerationScope&) = delete;
    GenerationScope& operator=(const GenerationScope&) = delete;
    static const GenerationOptions* current() noexcept;

private:
    const GenerationOptions* previous_;
};

inline const char* generationOption(std::string_view key) noexcept {
    const auto* options = GenerationScope::current();
    return options ? options->find(key) : nullptr;
}

inline bool generationFlag(std::string_view key, bool fallback = false) noexcept {
    const auto* value = generationOption(key);
    return value ? *value == '1' : fallback;
}

std::size_t generationSize(std::string_view key, std::size_t fallback) noexcept;
double generationFraction(std::string_view key, double fallback) noexcept;

}
