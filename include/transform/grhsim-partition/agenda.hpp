#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_AGENDA_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_AGENDA_HPP

#include "transform/grhsim-partition/partition.hpp"

#include <optional>

namespace wolvrix::lib::transform::partition {

struct ActionContext {
    const Schedule& partition; // Includes the current partition parameters.
    const guide::Model& model;
};

// A step enumerates candidates in its own order and passes them to an action.
// Checks may prepare scratch state, but must leave the partition intact.
template <typename Legal, typename Score, typename Apply>
struct Action {
    std::string_view name;
    Legal legal;
    Score score;
    Apply apply;
};

inline constexpr auto alwaysWorthwhile = [](const ActionContext&, const auto&) { return 1.0L; };

template <typename Action, typename Candidate>
bool tryAction(const ActionContext& context, const Action& action, const Candidate& candidate)
{
    if (!(action.score(context, candidate) > 0) || !action.legal(context, candidate))
        return false;
    action.apply(candidate);
    return true;
}

inline constexpr auto alwaysLegal = [](const ActionContext&, const auto&) { return true; };

enum class CandidateSelection { All, Best };
enum class AgendaStop { AfterScan, NoApplicableCandidate };

template <typename Work>
struct AgendaStep {
    Work work;
    std::span<const std::string_view> actions;
    CandidateSelection selection;
    AgendaStop stop;

    bool enables(std::string_view action) const
    {
        for (const auto name : actions)
            if (name == action)
                return true;
        return false;
    }
};

// The enumerator visits candidates in schedule order. A true result from the
// visitor means the candidate has been applied and the current partition changed.
template <typename Candidate, typename Step, typename Action, typename Enumerate>
void runCandidates(const Step& step, const ActionContext& context,
                   const Action& action, Enumerate enumerate)
{
    if (!step.enables(action.name))
        return;
    bool applied;
    do {
        applied = false;
        if (step.selection == CandidateSelection::All) {
            enumerate([&](const Candidate& candidate) {
                const bool accepted = tryAction(context, action, candidate);
                applied = applied || accepted;
                return accepted;
            });
        } else {
            std::optional<Candidate> best;
            long double bestScore = 0;
            enumerate([&](const Candidate& candidate) {
                const auto score = action.score(context, candidate);
                if (score > bestScore && action.legal(context, candidate)) {
                    best = candidate;
                    bestScore = score;
                }
                return false;
            });
            // Keep the first candidate on ties. Restore its legality scratch
            // state after the scan, as other checks may have overwritten it.
            if (best && action.legal(context, *best)) {
                action.apply(*best);
                applied = true;
            }
        }
    } while (step.stop == AgendaStop::NoApplicableCandidate && applied);
}

template <typename Step, typename Execute>
void runAgenda(std::span<const Step> agenda, Execute execute)
{
    for (const auto& step : agenda)
        execute(step);
}

} // namespace wolvrix::lib::transform::partition

#endif
