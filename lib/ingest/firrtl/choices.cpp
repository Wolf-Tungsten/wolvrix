#include "internal.hpp"

namespace wolvrix::lib::ingest::firrtl::detail {
namespace {
using Bindings = std::map<std::string_view, std::string_view>;

struct Variants {
    std::map<Bindings, std::string_view> byBinding;
    std::map<ChoiceTargets, std::string_view> byImplementation;
    bool active = false;
};

class Specializer {
public:
    Specializer(Source::Impl& source, const std::map<std::string_view, ChoicePlan>& plans)
        : source_(source), plans_(plans) {}

    void run() {
        if (source_.choicePorts.contains(source_.circuit))
            throw Error(module(source_.circuit).range, "unbound choice input on circuit top");
        for (const auto& [name, plan] : plans_)
            if (!source_.choicePorts.contains(name)) specialize(name, {}, 0);
        for (const auto& [name, ports] : source_.choicePorts)
            if (!variants_.contains(name)) throw Error(module(name).range, "module has no bound choice instance");
    }

private:
    const Module& module(std::string_view name) const {
        return source_.modules.at(source_.moduleNames.at(name));
    }

    std::string_view specialize(std::string_view name, const Bindings& bindings, std::size_t depth) {
        auto& variants = variants_[name];
        if (variants.active || depth > kMaxNesting)
            throw Error(module(name).range, "recursive or excessively deep choice instantiation");
        if (const auto found = variants.byBinding.find(bindings); found != variants.byBinding.end())
            return found->second;
        variants.active = true;
        const auto resolve = [&](const ChoiceValue& value) {
            return value.input.empty() ? value.literal : bindings.at(value.input);
        };
        ChoiceTargets targets;
        for (const auto& [instance, site] : plans_.at(name)) {
            if (!site.selector.domain.empty()) {
                const auto selected = site.alternatives.find(resolve(site.selector));
                targets.emplace(instance, selected == site.alternatives.end() ? site.target : selected->second);
            } else {
                Bindings child;
                for (const auto& [port, expression] : site.bindings) child.emplace(port, resolve(expression));
                targets.emplace(instance, specialize(site.target, child, depth + 1));
            }
        }
        variants.active = false;
        auto [implementation, inserted] = variants.byImplementation.try_emplace(targets, name);
        if (inserted) {
            if (variants.byImplementation.size() > 1) {
                auto variant = module(name);
                auto suffix = variants.byImplementation.size() - 1;
                std::string symbol;
                do {
                    symbol = std::string(name) + "__choice_" + std::to_string(suffix++);
                } while (source_.moduleNames.contains(symbol));
                const auto origin = source_.choiceOrigins.emplace(std::move(symbol), name).first;
                implementation->second = variant.name = variant.implementation = origin->first;
                source_.moduleNames.emplace(variant.name, source_.modules.size());
                source_.modules.push_back(std::move(variant));
            }
            if (!targets.empty()) source_.choiceTargets.emplace(implementation->second, std::move(targets));
        }
        variants.byBinding.emplace(bindings, implementation->second);
        return implementation->second;
    }

    Source::Impl& source_;
    const std::map<std::string_view, ChoicePlan>& plans_;
    std::map<std::string_view, Variants> variants_;
};
}

void specializeChoices(Source::Impl& source, const std::map<std::string_view, ChoicePlan>& plans) {
    Specializer(source, plans).run();
}
}
