#include "event-packing-cost.hpp"

#include "../rewrite.hpp"
#include "dialect/grhsim/ops.hpp"
#include "shape-decisions.hpp"
#include "transform/grhsim-guide/size.hpp"
#include "transform/grhsim-partition/shape.hpp"

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace wolvrix::lib::transform::partition {

EventPackingCost::EventPackingCost(const guide::Model& model, std::size_t clusters)
    : model_(model), work_(clusters), wake_(clusters * ((model.sampleCount() + 63) / 64)),
      window_((model.sampleCount() + 63) / 64)
{
}

namespace {

struct Predicate {
    core::ValueId enable;
    core::ValueId mask;
};

template <typename Measure, typename Charge>
void chargeWork(const core::Graph& graph, const Node& node, const LocalValues& phaseValues,
                const LocalValues& decoderValues, bool hasWrites, Measure measure, Charge charge)
{
    const auto writePredicate = [&](core::OperationId write) {
        const auto kind = graph.opKind(write);
        using namespace dialect::grhsim;
        const bool masked = (kind == op::latchWritePort && graph.opOperands(write).size() == 3) ||
                            kind == op::registerWriteMaskPort ||
                            kind == op::registerWriteArrayMaskPort;
        return Predicate{shape_detail::writeEnable(graph, write), masked ? graph.opOperands(write).back() : core::ValueId{}};
    };
    std::vector<Predicate> enclosing;
    std::vector<bool> sharedTest;
    if (hasWrites) {
        // Keep the canonical packing cost independent of Stage-three code motion.
        const auto plan = planGuardedWrites(graph, node, phaseValues, true, &decoderValues, GuardPurpose::PackingCost);
        enclosing.resize(node.members.size());
        sharedTest.resize(node.members.size());
        for (const auto& run : plan.runs) {
            for (const auto i : run.producers)
                enclosing[i] = {run.enable, {}};
            std::fill(sharedTest.begin() + run.begin + 1, sharedTest.begin() + run.end, true);
        }
        for (const auto& [write, producers] : plan.producers)
            for (const auto i : producers)
                enclosing[i] = writePredicate(write);
    }
    for (std::size_t i = 0; i < node.members.size(); ++i) {
        const auto op = node.members[i];
        const auto kind = graph.opKind(op);
        auto size = measure(op);
        auto guard = hasWrites ? enclosing[i] : Predicate{};
        if (isWrite(kind) || isCall(kind)) {
            guard = isWrite(kind) ? writePredicate(op) : Predicate{graph.opOperands(op)[1], {}};
            if (!hasWrites || !sharedTest[i])
                charge({}, 1);
            // Canonical writer sizes include an enable test. Unmeasured bodies
            // (including calls) have the guide's default unit size.
            if (guard.mask)
                charge({guard.enable, {}}, 2); // mask nonzero test and conjunction
            if (isWrite(kind)) {
                const std::size_t tests = guard.mask ? 3 : 1;
                size = size > tests ? size - tests : 1;
            }
        }
        charge(guard, size);
    }
}

} // namespace

double structuralWork(const core::Graph& graph, const Node& node, const LocalValues& phaseValues,
                      const LocalValues& decoderValues, bool hasWrites)
{
    const auto measure = [&](core::OperationId op) {
        return guide::estimateEmissionSize(graph.opKind(op), guide::emissionSizeWidth(graph, op)).value_or(1);
    };
    const auto active = [&](core::ValueId value) {
        if (!value)
            return 1.0;
        if (const auto bits = detail::constantBits(graph, value); bits && !bits->hasUnknown())
            return detail::isZero(*bits) ? 0.0 : 1.0;
        // Uniform bits give an unknown enable weight 1/2. A wider mask
        // enables the body whenever at least one of its bits is set.
        return 1.0 - std::ldexp(1.0, -graph.valueWidth(value));
    };
    double work = 0;
    chargeWork(graph, node, phaseValues, decoderValues, hasWrites, measure, [&](Predicate guard, std::size_t size) {
        const auto mask = guard.mask == guard.enable ? 1.0 : active(guard.mask);
        work += active(guard.enable) * mask * size;
    });
    return work;
}

void EventPackingCost::summarize(const core::Graph& graph, std::size_t rank, const Node& node,
                                 const LocalValues& phaseValues, const LocalValues& decoderValues, bool hasWrites)
{
    auto wake = std::span(wake_).subspan(rank * window_.size(), window_.size());
    auto& work = work_[rank];
    struct Weight {
        Predicate predicate;
        std::uint64_t size = 0;
    };
    std::unordered_map<std::uint64_t, Weight> weights;
    const auto charge = [&](Predicate predicate, std::uint64_t size) {
        if (predicate.enable) {
            const auto key = (std::uint64_t{predicate.enable.index} << 32) | predicate.mask.index;
            weights.try_emplace(key, Weight{predicate}).first->second.size += size;
        } else {
            work.unconditional += size;
        }
    };
    const auto measure = [&](core::OperationId op) {
        const auto need = model_.need(op);
        for (std::size_t j = 0; j < wake.size(); ++j)
            wake[j] |= need.words[j];
        return model_.size(op);
    };
    chargeWork(graph, node, phaseValues, decoderValues, hasWrites, measure, charge);
    for (const auto& [key, entry] : weights) {
        Guard guard{model_.tru(entry.predicate.enable), entry.size, {}};
        if (entry.predicate.mask) {
            const auto mask = model_.tru(entry.predicate.mask);
            guard.conjunction.resize(window_.size());
            for (std::size_t i = 0; i < guard.conjunction.size(); ++i)
                guard.conjunction[i] = guard.condition.words[i] & mask.words[i];
        }
        const auto truth = guard.truth();
        const auto active = guide::count(truth);
        if (active == truth.samples)
            work.unconditional += guard.weight;
        else if (active)
            work.guarded.push_back(std::move(guard));
    }
}

void EventPackingCost::reset()
{
    std::ranges::fill(window_, 0);
    unconditional_ = 0;
}

long double EventPackingCost::prepend(std::size_t begin, std::size_t end, const Schedule& schedule)
{
    const auto cluster = std::span(wake_).subspan(begin * window_.size(), window_.size());
    for (std::size_t i = 0; i < window_.size(); ++i)
        window_[i] |= cluster[i];
    unconditional_ += work_[begin].unconditional;
    const guide::BitView run{window_, model_.sampleCount()};
    const auto hits = guide::count(run);
    long double body = static_cast<long double>(unconditional_) * hits;
    for (const auto& member : std::span(work_).subspan(begin, end - begin))
        for (const auto& guard : member.guarded)
            body += static_cast<long double>(guard.weight) * guide::countAnd(run, guard.truth());
    return static_cast<long double>(schedule.fixedCost) * hits + schedule.wakeCost * body;
}

} // namespace wolvrix::lib::transform::partition
