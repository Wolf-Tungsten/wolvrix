#include "verify-events.hpp"
#include "effect-census.hpp"
#include "transform/grhsim-partition/war-policy.hpp"

#include "core/attributes.hpp"
#include "dialect/grh/ops.hpp"

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <unordered_map>

namespace wolvrix::lib::transform::partition {
namespace {
using namespace core;
namespace grh = dialect::grh;

enum class Phase { Compute, Nba };

struct Position {
    Phase phase;
    std::size_t index;

    bool operator<(const Position& other) const
    {
        return std::tie(phase, index) < std::tie(other.phase, other.index);
    }
};

struct StateAccess {
    struct Port {
        NodeId node;
        OperationId operation;
    };

    struct Writer {
        OperationId operation;
        int64_t order;
    };

    OperationId declaration;
    std::vector<Port> readers;
    std::vector<Port> writers;
    std::vector<Writer> writeOrder;
    std::vector<const State*> rows;
};

class EventOrderVerifier {
public:
    EventOrderVerifier(const Graph& graph, const Schedule& schedule,
                       const EventScheduleView& view, EventVerification& result)
        : graph_(graph), schedule_(schedule), view_(view), result_(result),
          computePositions_(view.owners.size(), noNode)
    {
    }

    void run()
    {
        collectPositions();
        checkDataOrder();
        collectStateAccess();
        checkStateOrderAndActivation();
        OperationId previous;
        for (const auto operation : orderedEffects(graph_)) {
            if (computePosition(operation) == noNode ||
                (schedule_.simThreads > 1 && relaxEffectOrder(graph_, operation, schedule_.threadsDpi)))
                continue;
            if (previous && computePosition(previous) >= computePosition(operation))
                reportEdge("external-effect-order", previous, operation);
            previous = operation;
        }
    }

private:
    NodeId owner(OperationId operation) const
    {
        return operation.index < view_.owners.size() ? view_.owners[operation.index] : noNode;
    }

    std::size_t computePosition(OperationId operation) const
    {
        return operation.index < computePositions_.size() ? computePositions_[operation.index] : noNode;
    }

    std::string member(NodeId node, OperationId operation) const
    {
        return describeMember(graph_, view_, node, operation);
    }

    std::string member(NodeId node) const
    {
        OperationId operation;
        if (node < schedule_.nodes.size() && !schedule_.nodes[node].members.empty())
            operation = schedule_.nodes[node].members.front();
        return member(node, operation);
    }

    void reportEdge(std::string_view reason, OperationId before, OperationId after,
                    std::string detail = {})
    {
        result_.add(EventCheck::Rule3, reason, member(owner(before), before) +
                    " must precede " + member(owner(after), after) + detail);
    }

    void collectPositions()
    {
        std::vector<bool> visited(schedule_.nodes.size());
        std::size_t position = 0;
        for (const auto node : schedule_.compute) {
            if (node >= visited.size()) {
                result_.add(EventCheck::Rule3, "compute-order", member(node) + " is absent");
                continue;
            }
            if (visited[node]) {
                result_.add(EventCheck::Rule3, "compute-order", member(node) + " is repeated in Compute order");
                continue;
            }
            visited[node] = true;
            for (const auto operation : schedule_.nodes[node].members) {
                if (view_.analysis.find(operation) && computePosition(operation) == noNode)
                    computePositions_[operation.index] = position++;
            }
        }
        for (NodeId node = 0; node < visited.size(); ++node) {
            if (!visited[node] && !schedule_.nodes[node].members.empty())
                result_.add(EventCheck::Rule3, "compute-order", member(node) + " is absent from Compute order");
        }
        position = 0;
        for (const auto& state : schedule_.states)
            for (const auto operation : state.nba)
                if (view_.analysis.find(operation))
                    nbaPositions_.try_emplace(operation, position++);
    }

    std::optional<Position> position(OperationId operation) const
    {
        const auto compute = computePosition(operation);
        if (compute != noNode)
            return Position{Phase::Compute, compute};
        if (const auto found = nbaPositions_.find(operation); found != nbaPositions_.end())
            return Position{Phase::Nba, found->second};
        return std::nullopt;
    }

    void checkDataOrder()
    {
        const auto check = [&](OperationId consumer, Position consumerPosition) {
            auto operands = graph_.opOperands(consumer);
            if (isDelayedDisplay(graph_, consumer))
                operands = operands.first(std::min<std::size_t>(2, operands.size()));
            for (const auto operand : operands) {
                const auto producer = graph_.valueDef(operand);
                if (!producer)
                    continue;
                if (const auto source = position(producer)) {
                    if (!(*source < consumerPosition))
                        reportEdge("data", producer, consumer, " for value " + graph_.valueDisplayName(operand));
                } else if (const auto cone = schedule_.cones.operations.find(producer);
                           cone != schedule_.cones.operations.end() && cone->second == Cone::Output) {
                    result_.add(EventCheck::Rule3, "data", "sn=none phase=Output op=" +
                                graph_.operationDisplayName(producer) + " event=" + describeEvent(graph_, view_, topEvent) +
                                " must produce " + graph_.valueDisplayName(operand) + " before " +
                                member(owner(consumer), consumer));
                }
            }
        };
        for (const auto operation : graph_.operations())
            if (const auto consumer = position(operation))
                check(operation, *consumer);
    }

    StateAccess* access(OperationId declaration)
    {
        if (const auto found = stateByOperation_.find(declaration); found != stateByOperation_.end())
            return &states_[found->second];
        return nullptr;
    }

    OperationId target(OperationId operation) const
    {
        try {
            return stateDeclaration(graph_, operation);
        } catch (const std::invalid_argument&) {
            return {};
        }
    }

    void collectStateAccess()
    {
        const auto operations = graph_.operations();
        states_.reserve(schedule_.states.size());
        stateByOperation_.reserve(schedule_.states.size());
        for (const auto operation : operations) {
            const auto kind = graph_.opKind(operation);
            if (kind == grh::op::registerDecl || kind == grh::op::latch) {
                stateByOperation_.emplace(operation, states_.size());
                states_.push_back({operation, {}, {}, {}, {}});
            }
        }
        for (const auto operation : operations) {
            if (!isWrite(graph_.opKind(operation)))
                continue;
            auto* state = access(target(operation));
            if (!state) {
                result_.add(EventCheck::Rule3, "writer-order", member(owner(operation), operation) +
                            " has no valid state declaration");
                continue;
            }
            const auto order = readAttribute<int64_t>(graph_, operation, "writerOrder").value_or(-1);
            if (order < 0)
                result_.add(EventCheck::Rule3, "writer-order", member(owner(operation), operation) +
                            " has no valid writerOrder");
            state->writeOrder.push_back({operation, order});
        }
        for (NodeId node = 0; node < schedule_.nodes.size(); ++node) {
            OperationId firstWrite;
            for (const auto operation : schedule_.nodes[node].members) {
                if (!view_.analysis.find(operation))
                    continue;
                const auto kind = graph_.opKind(operation);
                const bool write = isWrite(kind);
                if (!write && !isRead(kind))
                    continue;
                if (write && !firstWrite)
                    firstWrite = operation;
                if (!write && firstWrite)
                    result_.add(EventCheck::Rule3, "member-read-before-write", member(node, operation) +
                                " must precede " + member(node, firstWrite));
                auto* state = access(target(operation));
                if (!state) {
                    result_.add(EventCheck::Activation, "state-record", member(node, operation) +
                                " has no valid state declaration");
                    continue;
                }
                auto& ports = write ? state->writers : state->readers;
                if (ports.empty() || ports.back().node != node)
                    ports.push_back({node, operation});
            }
        }
        for (const auto& row : schedule_.states) {
            if (auto* state = access(row.declaration)) {
                state->rows.push_back(&row);
            } else {
                result_.add(EventCheck::Activation, "state-record", rowSite(row) +
                            " records an invalid state declaration " + member(noNode, row.declaration));
                checkNba(row, nullptr);
            }
        }
    }

    std::string rowSite(const State& row) const
    {
        if (!row.readers.empty())
            return member(row.readers.front());
        if (!row.writers.empty())
            return member(row.writers.front());
        return member(noNode, row.nba.empty() ? row.declaration : row.nba.front());
    }

    void checkActivation(const StateAccess& state, const State& row, bool writer)
    {
        const auto& expected = writer ? state.writers : state.readers;
        auto actual = writer ? row.writers : row.readers;
        std::ranges::sort(actual);
        const auto reason = writer ? "writer-set" : "reader-set";
        const auto suffix = " for state " + graph_.operationDisplayName(state.declaration);
        auto port = expected.begin();
        for (auto listed = actual.begin(); listed != actual.end(); ++listed) {
            while (port != expected.end() && port->node < *listed) {
                result_.add(EventCheck::Activation, reason, "missing " + member(port->node, port->operation) + suffix);
                ++port;
            }
            if (listed != actual.begin() && *listed == *(listed - 1)) {
                result_.add(EventCheck::Activation, reason, "repeats " + member(*listed) + suffix);
            } else if (port == expected.end() || port->node != *listed) {
                result_.add(EventCheck::Activation, reason, "unexpected " + member(*listed) + suffix);
            } else {
                ++port;
            }
        }
        for (; port != expected.end(); ++port)
            result_.add(EventCheck::Activation, reason, "missing " + member(port->node, port->operation) + suffix);
    }

    void checkNba(const State& row, const StateAccess* state)
    {
        for (const auto operation : row.nba) {
            if (!state || !view_.analysis.find(operation) || !isWrite(graph_.opKind(operation)) ||
                target(operation) != row.declaration || owner(operation) != noNode) {
                result_.add(EventCheck::Rule3, "nba-writer", member(noNode, operation) +
                            " must be an NBA-only writer of " + member(noNode, row.declaration));
            }
        }
        if (!state || row.nba.empty())
            return;
        const auto& writers = state->writeOrder;
        const auto stateName = graph_.operationDisplayName(state->declaration);
        if (row.nba.size() > writers.size()) {
            result_.add(EventCheck::Rule3, "nba-suffix", member(noNode, row.nba.front()) +
                        " starts an NBA list longer than the writerOrder sequence of " + stateName);
            return;
        }
        const auto start = writers.size() - row.nba.size();
        for (std::size_t i = 0; i < row.nba.size(); ++i) {
            const auto expected = writers[start + i].operation;
            if (row.nba[i] != expected) {
                result_.add(EventCheck::Rule3, "nba-suffix", member(noNode, row.nba[i]) +
                            " occupies the NBA suffix position of " + member(owner(expected), expected) +
                            " for state " + stateName);
            }
        }
    }

    void checkStateOrderAndActivation()
    {
        for (auto& state : states_) {
            auto& writers = state.writeOrder;
            std::ranges::sort(writers, [](const auto& left, const auto& right) {
                return std::tie(left.order, left.operation.index) < std::tie(right.order, right.operation.index);
            });
            OperationId first, previous;
            for (std::size_t i = 0; i < writers.size(); ++i) {
                const auto& writer = writers[i];
                if (i > 0 && writer.order >= 0 && writer.order == writers[i - 1].order)
                    result_.add(EventCheck::Rule3, "writer-order", member(owner(writer.operation), writer.operation) +
                                " repeats writerOrder of " + member(owner(writers[i - 1].operation), writers[i - 1].operation));
                const auto position = computePosition(writer.operation);
                if (position == noNode)
                    continue;
                if (!first)
                    first = writer.operation;
                if (previous && computePosition(previous) >= position)
                    reportEdge("writer-order", previous, writer.operation,
                               " for state " + graph_.operationDisplayName(state.declaration));
                previous = writer.operation;
            }
            if (first) {
                // Wave 13 P2-A (Astra §4.1): Cross-node intra-island read-before-write may be
                // relaxed ONLY for proven deferred exported states whose Phase-1 Compute writes
                // never mutate canonical storage (`!requiresComputeWar`). Intra-node
                // `member-read-before-write` and writer-order checks remain strictly enforced.
                bool skipCrossNodeWar = false;
                if (state.rows.size() == 1 && !schedule_.states.empty()) {
                    const State* base = schedule_.states.data();
                    const State* rowPtr = state.rows.front();
                    if (rowPtr >= base && rowPtr < base + schedule_.states.size()) {
                        const auto stateIdx = static_cast<std::size_t>(rowPtr - base);
                        skipCrossNodeWar = !requiresComputeWar(graph_, schedule_, stateIdx);
                    }
                }
                // The writer chain needs only one incoming edge from each reader node.
                if (!skipCrossNodeWar) {
                    for (const auto& reader : state.readers) {
                        if (schedule_.stateCut && schedule_.stateCut->operation[reader.operation.index] !=
                            schedule_.stateCut->operation[first.index]) continue;
                        const auto position = computePosition(reader.operation);
                        if (reader.node != owner(first) && position != noNode && position >= computePosition(first))
                            reportEdge("read-before-write", reader.operation, first,
                                       " for state " + graph_.operationDisplayName(state.declaration));
                    }
                }
            }
            if (state.rows.empty()) {
                const auto site = !state.readers.empty() ? member(state.readers.front().node, state.readers.front().operation) :
                                  !state.writers.empty() ? member(state.writers.front().node, state.writers.front().operation) :
                                  member(noNode, state.declaration);
                result_.add(EventCheck::Activation, "state-record", site + " has no state record for " +
                            graph_.operationDisplayName(state.declaration));
            }
            for (std::size_t i = 0; i < state.rows.size(); ++i) {
                const auto& row = *state.rows[i];
                if (i != 0)
                    result_.add(EventCheck::Activation, "state-record", rowSite(row) +
                                " repeats the state record for " + graph_.operationDisplayName(state.declaration));
                checkActivation(state, row, false);
                checkActivation(state, row, true);
                checkNba(row, &state);
            }
        }
    }

    const Graph& graph_;
    const Schedule& schedule_;
    const EventScheduleView& view_;
    EventVerification& result_;
    std::vector<std::size_t> computePositions_;
    std::unordered_map<OperationId, std::size_t, OperationIdHash> nbaPositions_;
    std::unordered_map<OperationId, std::size_t, OperationIdHash> stateByOperation_;
    std::vector<StateAccess> states_;
};

} // namespace

void verifyEventOrder(const Graph& graph, const Schedule& schedule,
                      const EventScheduleView& view, EventVerification& result)
{
    EventOrderVerifier(graph, schedule, view, result).run();
}

} // namespace wolvrix::lib::transform::partition
