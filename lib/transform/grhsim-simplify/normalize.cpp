#include "transform/grhsim-simplify/simplify.hpp"

#include "../constant_index.hpp"
#include "core/attributes.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::simplify {
namespace {

using namespace core;
namespace grh = dialect::grh;
namespace op = dialect::grh::op;

constexpr std::string_view bodyAttribute = "bodyGraph";
constexpr std::string_view latchReadsNormalized = "grhsim.simplify.latch-reads-normalized";

using Component = std::vector<OperationId>;

bool aTrueMetadata(const Graph& graph, std::string_view key) {
    const auto value = graph.metadata(key);
    return value && std::get_if<bool>(&*value) && std::get<bool>(*value);
}

} // namespace

// An iterative search keeps deep generated datapaths off the host call stack.
std::vector<Component> cyclicComponents(const Graph& graph, std::size_t threads) {
    const auto ops = graph.operations();
    if (ops.empty()) return {};
    std::vector<uint32_t> nodes(
        static_cast<std::size_t>(std::ranges::max(ops, {}, &OperationId::index).index) + 1);
    for (std::size_t i = 0; i < ops.size(); ++i)
        nodes[ops[i].index] = static_cast<uint32_t>(i);

    std::vector<std::size_t> offsets(ops.size() + 1);
    parallelFor(ops.size(), threads, [&](std::size_t i) {
        offsets[i + 1] = graph.opOperands(ops[i]).size();
    });
    for (std::size_t i = 0; i < ops.size(); ++i)
        offsets[i + 1] += offsets[i];
    constexpr auto noProducer = std::numeric_limits<uint32_t>::max();
    std::vector<uint32_t> dependencies(offsets.back());
    parallelFor(ops.size(), threads, [&](std::size_t i) {
        auto out = offsets[i];
        for (const auto operand : graph.opOperands(ops[i])) {
            const auto producer = graph.valueDef(operand);
            dependencies[out++] = producer ? nodes[producer.index] : noProducer;
        }
    });

    // Path-based SCC search. A back edge joins every open root after its
    // destination. Completed components leave the path before siblings run.
    struct Frame {
        uint32_t node;
        std::size_t cursor;
    };
    std::vector<Component> components;
    std::vector<Frame> stack;
    std::vector<uint32_t> path;
    std::vector<std::size_t> roots;
    const auto closed = ops.size();
    constexpr auto unseen = std::numeric_limits<std::size_t>::max();
    std::vector<std::size_t> position(ops.size(), unseen);
    const auto enter = [&](uint32_t node) {
        stack.push_back({node, offsets[node]});
        position[node] = path.size();
        roots.push_back(path.size());
        path.push_back(node);
    };
    for (std::size_t i = 0; i < ops.size(); ++i) {
        if (position[i] != unseen) continue;
        enter(static_cast<uint32_t>(i));
        while (!stack.empty()) {
            auto& [node, cursor] = stack.back();
            if (cursor < offsets[node + 1]) {
                const auto next = dependencies[cursor++];
                if (next == noProducer || position[next] == closed) continue;
                if (position[next] == unseen) {
                    enter(next);
                } else {
                    while (roots.back() > position[next]) roots.pop_back();
                }
                continue;
            }
            if (roots.back() == position[node]) {
                roots.pop_back();
                const auto begin = position[node];
                const auto members = std::span(path).subspan(begin);
                const auto edges = std::span(dependencies).subspan(offsets[node], cursor - offsets[node]);
                if (members.size() > 1 || std::ranges::find(edges, node) != edges.end()) {
                    std::ranges::sort(members);
                    auto& component = components.emplace_back();
                    component.reserve(members.size());
                    for (const auto member : members) component.push_back(ops[member]);
                }
                for (const auto member : members) position[member] = closed;
                path.resize(begin);
            }
            stack.pop_back();
        }
    }
    std::ranges::sort(components, [](const auto& left, const auto& right) {
        return left.front().index < right.front().index;
    });
    return components;
}

namespace {
// A one-to-one dependency between packed bit intervals. Array element zero
// starts at bit zero, including when the logical type has multiple axes.
struct Route {
    ValueId source;
    int32_t sourceBegin;
    int32_t begin;
    int32_t end;
};

struct Selection {
    ValueId index;
    uint64_t coordinate;
};

struct ArrayWrite {
    ValueId enable;
    bool unconditional;
    Route data;
    std::vector<Selection> selection;
};

enum class ProjectionKind { Copy, Pointwise, Mux, ArraySelect, ArrayUpdate, Shift, DynamicShift, Arithmetic };

struct DynamicShift {
    ValueId data;
    ValueId offset;
    int32_t maxOffset;
    bool left;
};

struct Projection {
    OperationId operation;
    ValueId result;
    ProjectionKind kind;
    std::vector<Route> routes;
    std::vector<ArrayWrite> writes;
    ValueId selector;
    ValueId signSource;
    ValueId arraySource;
    std::vector<ValueId> indices;
    std::optional<DynamicShift> dynamicShift;
};

std::optional<DynamicShift> dynamicShiftPlan(const Graph& graph, ValueId data, ValueId offset, bool left) {
    if (graph.valueType(data) != ValueType::Logic || graph.valueType(offset) != ValueType::Logic ||
        graph.valueWidth(data) <= 0 || graph.valueWidth(offset) <= 0) return std::nullopt;
    const auto dataWidth = graph.valueWidth(data);
    const auto offsetWidth = graph.valueWidth(offset);
    const auto maxOffset = offsetWidth < 31 ? (uint64_t{1} << offsetWidth) - 1 : static_cast<uint64_t>(dataWidth);
    return DynamicShift{data, offset, static_cast<int32_t>(std::min(maxOffset, static_cast<uint64_t>(dataWidth))), left};
}

std::optional<int32_t> arrayOffset(const Graph& graph, ValueId array, std::span<const ValueId> indices) {
    const auto shape = graph.valueShape(array);
    if (indices.size() > shape.size()) return std::nullopt;
    int64_t stride = graph.valueWidth(array);
    int64_t offset = 0;
    for (std::size_t axis = 0; axis < indices.size(); ++axis) {
        const auto index = detail::boundedConstantIndex(graph, indices[axis]);
        if (!index || *index >= static_cast<uint64_t>(shape[axis])) return std::nullopt;
        stride /= shape[axis];
        offset += static_cast<int64_t>(*index) * stride;
    }
    return static_cast<int32_t>(offset);
}

// A row that the index bits cannot represent contributes no data dependency.
// Work in the original flattened prefix geometry so out-of-range positions
// keep the same behavior when the array is reassembled with narrower rows.
std::vector<uint8_t> possibleArrayRows(const Graph& graph, ValueId base, std::span<const ValueId> indices,
                                       int32_t blocks) {
    const auto shape = graph.valueShape(base);
    std::vector<uint8_t> reachable(static_cast<std::size_t>(blocks), false);
    reachable.front() = true;
    for (std::size_t axis = 0; axis < indices.size(); ++axis) {
        const auto index = indices[axis];
        const auto known = detail::boundedConstantIndex(graph, index);
        const auto width = graph.valueWidth(index);
        const uint64_t max = width < 31 ? (uint64_t{1} << width) - 1 : static_cast<uint64_t>(blocks - 1);
        const auto first = std::min(known.value_or(0), static_cast<uint64_t>(blocks));
        const auto last = std::min(known.value_or(max), static_cast<uint64_t>(blocks - 1));
        std::vector<int64_t> changes(static_cast<std::size_t>(blocks) + 1, 0);
        if (first <= last) {
            for (int32_t row = 0; row < blocks; ++row) {
                if (!reachable[row]) continue;
                const auto offset = static_cast<uint64_t>(row) * static_cast<uint64_t>(shape[axis]);
                if (offset + first >= static_cast<uint64_t>(blocks)) break;
                ++changes[offset + first];
                --changes[std::min(offset + last + 1, static_cast<uint64_t>(blocks))];
            }
        }
        int64_t count = 0;
        for (int32_t row = 0; row < blocks; ++row) {
            count += changes[row];
            reachable[row] = count != 0;
        }
    }
    return reachable;
}

void planArrayWrites(const Graph& graph, Projection& projection) {
    const grh::CombArrayUpdateView view(graph, projection.operation);
    const auto shape = graph.valueShape(view.base());
    const auto width = graph.valueWidth(view.base());
    projection.routes.push_back({view.base(), 0, 0, width});

    for (const auto entry : view) {
        const auto enabled = detail::constantIndex(graph, entry.enable);
        if (enabled == 0) continue;
        std::vector<ArrayWrite> prefixes{{entry.enable, enabled == 1, {entry.data, 0, 0, width}, {}}};
        int64_t stride = width;
        for (std::size_t axis = 0; axis < entry.indices.size(); ++axis) {
            const auto index = entry.indices[axis];
            const auto extent = static_cast<uint64_t>(shape[axis]);
            stride /= shape[axis];
            const auto constant = detail::boundedConstantIndex(graph, index);
            if (constant && *constant >= extent) {
                prefixes.clear();
                break;
            }

            const auto indexWidth = graph.valueWidth(index);
            const auto limit = indexWidth < 63 ? std::min(extent, uint64_t{1} << indexWidth) : extent;
            const auto begin = constant.value_or(0);
            const auto end = constant ? *constant + 1 : limit;
            std::vector<ArrayWrite> next;
            for (const auto& prefix : prefixes) {
                for (uint64_t coordinate = begin; coordinate < end; ++coordinate) {
                    auto& write = next.emplace_back(prefix);
                    write.data.begin += static_cast<int32_t>(coordinate * stride);
                    write.data.end = write.data.begin + static_cast<int32_t>(stride);
                    if (!constant) write.selection.push_back({index, coordinate});
                }
            }
            prefixes = std::move(next);
        }
        for (auto& prefix : prefixes) {
            projection.routes.push_back(prefix.data);
            projection.writes.push_back(std::move(prefix));
        }
    }
}

std::optional<Projection> planProjection(const Graph& graph, OperationId operation) {
    const auto results = graph.opResults(operation);
    if (results.size() != 1 || graph.valueType(results.front()) != ValueType::Logic) return std::nullopt;
    const auto result = results.front();
    const auto width = graph.valueWidth(result);
    if (width <= 0) return std::nullopt;
    const auto operands = graph.opOperands(operation);
    const auto kind = graph.opKind(operation);
    Projection plan{operation, result, ProjectionKind::Copy, {}, {}, {}, {}, {}, {}, {}};
    switch (kind) {
    case op::assign:
        if (operands.size() != 1 || graph.valueWidth(operands[0]) != width) return std::nullopt;
        plan.routes.push_back({operands[0], 0, 0, width});
        break;
    case op::concat:
    case op::arrayCreate: {
        int32_t end = width;
        for (std::size_t i = 0; i < operands.size(); ++i) {
            const auto operand = operands[kind == op::concat ? i : operands.size() - 1 - i];
            const auto span = graph.valueWidth(operand);
            if (span <= 0 || span > end || graph.valueType(operand) != ValueType::Logic) return std::nullopt;
            plan.routes.push_back({operand, 0, end - span, end});
            end -= span;
        }
        if (end != 0) return std::nullopt;
        break;
    }
    case op::replicate: {
        if (operands.size() != 1) return std::nullopt;
        const auto size = graph.valueWidth(operands[0]);
        if (size <= 0 || width % size != 0) return std::nullopt;
        for (int32_t i = 0; i < width; i += size) plan.routes.push_back({operands[0], 0, i, i + size});
        break;
    }
    case op::sliceStatic:
    case op::sliceDynamic:
    case op::sliceArray: {
        if (operands.empty()) return std::nullopt;
        std::optional<int64_t> offset;
        if (kind == op::sliceStatic) {
            const auto end = readAttribute<int64_t>(graph, operation, "sliceEnd");
            offset = readAttribute<int64_t>(graph, operation, "sliceStart");
            if (!end || !offset || *offset < 0 || *end < *offset || *end - *offset != width - 1)
                return std::nullopt;
        } else if (kind == op::sliceDynamic && operands.size() == 2) {
            const auto constant = detail::boundedConstantIndex(graph, operands[1]);
            if (constant && graph.valueWidth(operands[0]) >= width &&
                *constant <= static_cast<uint64_t>(graph.valueWidth(operands[0]) - width)) {
                offset = static_cast<int64_t>(*constant);
            } else if (!constant && graph.valueWidth(operands[0]) >= width) {
                plan.dynamicShift = dynamicShiftPlan(graph, operands[0], operands[1], false);
                if (!plan.dynamicShift) return std::nullopt;
                plan.kind = ProjectionKind::DynamicShift;
                break;
            }
        } else if (kind == op::sliceArray) {
            offset = arrayOffset(graph, operands.front(), operands.subspan(1));
            if (!offset) {
                const auto base = operands.front();
                const auto baseWidth = graph.valueWidth(base);
                const auto shape = graph.valueShape(base);
                if (operands.size() < 2 || operands.size() - 1 > shape.size() || baseWidth < width || baseWidth % width != 0)
                    return std::nullopt;
                const auto indices = operands.subspan(1);
                int64_t expectedWidth = baseWidth;
                for (const auto extent : shape.first(indices.size())) expectedWidth /= extent;
                if (expectedWidth != width) return std::nullopt;
                plan.kind = ProjectionKind::ArraySelect;
                plan.arraySource = base;
                const auto reachable = possibleArrayRows(graph, base, indices, baseWidth / width);
                for (int32_t begin = 0; begin < baseWidth; begin += width)
                    plan.routes.push_back({reachable[begin / width] ? base : ValueId{}, begin, 0, width});
                plan.indices.assign(indices.begin(), indices.end());
                break;
            }
        }
        if (!offset || *offset > graph.valueWidth(operands.front()) - width) return std::nullopt;
        plan.routes.push_back({operands.front(), static_cast<int32_t>(*offset), 0, width});
        break;
    }
    case op::bitAnd:
    case op::bitOr:
    case op::bitXor:
    case op::bitXnor:
    case op::bitNot:
        if (!std::ranges::all_of(operands, [&](ValueId value) {
                return graph.valueType(value) == ValueType::Logic && graph.valueWidth(value) == width;
            })) return std::nullopt;
        plan.kind = ProjectionKind::Pointwise;
        for (const auto operand : operands) plan.routes.push_back({operand, 0, 0, width});
        break;
    case op::mux:
        if (operands.size() != 3 || graph.valueWidth(operands[0]) != 1 ||
            graph.valueWidth(operands[1]) != width || graph.valueWidth(operands[2]) != width)
            return std::nullopt;
        plan.kind = ProjectionKind::Mux;
        plan.selector = operands[0];
        plan.routes.push_back({operands[1], 0, 0, width});
        plan.routes.push_back({operands[2], 0, 0, width});
        break;
    case op::combArrayUpdate:
        if (const auto error = grh::verifyCombArrayUpdate(graph, operation); !error.empty())
            throw std::runtime_error(graph.operationDisplayName(operation) + " " + error);
        plan.kind = ProjectionKind::ArrayUpdate;
        planArrayWrites(graph, plan);
        break;
    case op::add:
    case op::sub:
    case op::mul:
        // Unknown bits anywhere in a four-state arithmetic operand can make
        // the low bits unknown too. Only two-state arithmetic has prefix-local
        // dependence with no separate unknown propagation logic.
        if (operands.size() != 2 ||
            !std::ranges::all_of(operands, [&](ValueId value) {
                return graph.valueType(value) == ValueType::Logic && graph.valueDomain(value) == LogicDomain::TwoState &&
                       graph.valueWidth(value) > 0;
            })) return std::nullopt;
        plan.kind = ProjectionKind::Arithmetic;
        for (const auto operand : operands) plan.routes.push_back({operand, 0, 0, std::min(width, graph.valueWidth(operand))});
        break;
    case op::div:
    case op::mod: {
        // Unsigned division by a known power of two selects a shifted bit
        // range. Other word division forms retain whole-operand dependence.
        if (operands.size() != 2 || graph.valueWidth(operands[0]) != width || graph.valueSigned(operands[0]) ||
            graph.valueDomain(operands[0]) != LogicDomain::TwoState || graph.valueDomain(operands[1]) != LogicDomain::TwoState ||
            graph.valueWidth(operands[1]) > width) return std::nullopt;
        const auto divisor = detail::constantIndex(graph, operands[1]);
        if (!divisor || !std::has_single_bit(*divisor)) return std::nullopt;
        const auto shift = std::countr_zero(*divisor);
        plan.kind = ProjectionKind::Shift;
        if (kind == op::div) plan.routes.push_back({operands[0], shift, 0, width - shift});
        else if (shift > 0) plan.routes.push_back({operands[0], 0, 0, shift});
        break;
    }
    case op::shl:
    case op::lShr:
    case op::aShr: {
        if (operands.size() != 2 || graph.valueWidth(operands[0]) != width) return std::nullopt;
        const auto amount = detail::boundedConstantIndex(graph, operands[1]);
        if (!amount) {
            if (kind == op::aShr || graph.valueDomain(operands[0]) != graph.valueDomain(result)) return std::nullopt;
            plan.dynamicShift = dynamicShiftPlan(graph, operands[0], operands[1], kind == op::shl);
            if (!plan.dynamicShift) return std::nullopt;
            plan.kind = ProjectionKind::DynamicShift;
            break;
        }
        const auto shift = static_cast<int32_t>(std::min(*amount, static_cast<uint64_t>(width)));
        plan.kind = ProjectionKind::Shift;
        if (shift < width) {
            if (kind == op::shl) plan.routes.push_back({operands[0], 0, shift, width});
            else plan.routes.push_back({operands[0], shift, 0, width - shift});
        }
        if (kind == op::aShr && graph.valueSigned(operands[0]) && shift != 0) plan.signSource = operands[0];
        break;
    }
    default:
        return std::nullopt;
    }
    return plan;
}

using Cuts = std::unordered_map<ValueId, std::set<int32_t>, ValueIdHash>;

struct SplitPlan {
    std::vector<Projection> projections;
    Cuts cuts;
    bool useful = false;
};

struct MapCuts {
    ValueId to;
    int32_t fromBegin;
    int32_t toBegin;
    int32_t width;
};

struct MapDynamicCuts {
    ValueId to;
    int32_t minimumDelta;
    int32_t maximumDelta;
};

// Dynamic shift aliases can add whole intervals of boundaries. Merge the
// intervals while scheduling each newly introduced boundary only once.
class AddedCuts {
public:
    template <typename Add>
    void add(int64_t first, int64_t last, Add&& insert) {
        if (first > last) return;
        auto next = ranges_.lower_bound(first);
        if (next != ranges_.begin() && std::prev(next)->second + 1 >= first) --next;
        if (next != ranges_.end() && next->first <= first && next->second >= last) return;
        auto cursor = first;
        auto low = first;
        auto high = last;
        while (next != ranges_.end() && next->first <= high + 1) {
            for (; cursor < next->first && cursor <= last; ++cursor) insert(static_cast<int32_t>(cursor));
            cursor = std::max(cursor, next->second + 1);
            low = std::min(low, next->first);
            high = std::max(high, next->second);
            next = ranges_.erase(next);
        }
        for (; cursor <= last; ++cursor) insert(static_cast<int32_t>(cursor));
        ranges_.emplace_hint(next, low, high);
    }

private:
    std::map<int64_t, int64_t> ranges_;
};

SplitPlan planSplit(const Graph& graph, const Component& component) {
    SplitPlan plan;
    for (const auto operation : component) {
        if (auto projection = planProjection(graph, operation)) {
            const auto result = projection->result;
            plan.cuts.emplace(result, std::set<int32_t>{0, graph.valueWidth(result)});
            plan.projections.push_back(std::move(*projection));
        }
    }

    // Propagate known boundaries across one-to-one ranges until their
    // partitions agree. Each newly discovered boundary is visited once.
    std::vector<std::pair<ValueId, int32_t>> work;
    std::unordered_map<ValueId, std::vector<MapCuts>, ValueIdHash> edges;
    std::unordered_map<ValueId, std::vector<MapDynamicCuts>, ValueIdHash> dynamicEdges;
    std::unordered_map<ValueId, AddedCuts, ValueIdHash> dynamicCuts;
    const auto add = [&](ValueId value, int32_t offset) {
        const auto it = plan.cuts.find(value);
        if (it == plan.cuts.end() || !it->second.insert(offset).second) return;
        work.emplace_back(value, offset);
        plan.useful = true;
    };
    for (const auto& projection : plan.projections) {
        for (const auto& route : projection.routes) {
            if (!route.source) {
                plan.useful = true;
                continue;
            }
            const auto width = route.end - route.begin;
            add(projection.result, route.begin);
            add(projection.result, route.end);
            add(route.source, route.sourceBegin);
            add(route.source, route.sourceBegin + width);
            if (!plan.cuts.contains(route.source)) continue;
            edges[route.source].push_back({projection.result, route.sourceBegin, route.begin, width});
            edges[projection.result].push_back({route.source, route.begin, route.sourceBegin, width});
        }
        if (projection.signSource) add(projection.signSource, graph.valueWidth(projection.signSource) - 1);
        if (projection.dynamicShift && plan.cuts.contains(projection.dynamicShift->data)) {
            const auto& shift = *projection.dynamicShift;
            const auto left = shift.left ? 0 : -shift.maxOffset;
            const auto right = shift.left ? shift.maxOffset : 0;
            dynamicEdges[shift.data].push_back({projection.result, left, right});
            dynamicEdges[projection.result].push_back({shift.data, -right, -left});
        }
        if (projection.kind == ProjectionKind::ArrayUpdate ||
            (projection.kind == ProjectionKind::Shift && projection.routes.empty())) plan.useful = true;
    }
    const auto propagateInterval = [&](const MapDynamicCuts& edge, int32_t boundary) {
        const int64_t low = static_cast<int64_t>(boundary) + edge.minimumDelta;
        const int64_t high = static_cast<int64_t>(boundary) + edge.maximumDelta;
        const int64_t limit = graph.valueWidth(edge.to);
        dynamicCuts[edge.to].add(std::max(low, int64_t{1}), std::min(high, limit - 1),
                                [&](int32_t offset) { add(edge.to, offset); });
    };
    // The outside bounds of each value already exist in its cut table.
    // Explicitly propagate them through the shifted dependencies as well.
    for (const auto& projection : plan.projections) {
        const auto found = dynamicEdges.find(projection.result);
        if (found == dynamicEdges.end()) continue;
        for (const auto& edge : found->second) {
            propagateInterval(edge, 0);
            propagateInterval(edge, graph.valueWidth(projection.result));
        }
    }
    for (std::size_t i = 0; i < work.size(); ++i) {
        const auto [value, offset] = work[i];
        if (const auto found = edges.find(value); found != edges.end()) {
            for (const auto& edge : found->second) {
                const auto distance = offset - edge.fromBegin;
                if (distance > 0 && distance < edge.width) add(edge.to, edge.toBegin + distance);
            }
        }
        if (const auto found = dynamicEdges.find(value); found != dynamicEdges.end())
            for (const auto& edge : found->second) propagateInterval(edge, offset);
    }
    return plan;
}

struct Fragment {
    int32_t begin;
    int32_t end;
    ValueId value;
};

class ValueSources {
public:
    ValueSources() = default;

    explicit ValueSources(const Graph& graph) {
        const auto metadata = graph.metadata();
        const auto annotation = std::ranges::find(metadata, valueSourcesMetadata, &AttrKV::key);
        if (annotation == metadata.end()) return;
        const auto* rows = std::get_if<std::vector<std::string>>(&annotation->value);
        if (!rows || rows->size() % 2 != 0)
            throw std::runtime_error("Invalid stage-one value source annotations");
        paths_.reserve(rows->size() / 2);
        for (std::size_t i = 0; i < rows->size(); i += 2)
            paths_[(*rows)[i]].push_back((*rows)[i + 1]);
    }

    bool contains(const Graph& graph, ValueId value) const {
        return !paths_.empty() && paths_.contains(graph.valueDisplayName(value));
    }

    void copy(Graph& destination, ValueId target, const Graph& source, ValueId origin, const ValueSources& annotations) {
        if (annotations.paths_.empty()) return;
        const auto entry = annotations.paths_.find(source.valueDisplayName(origin));
        if (entry == annotations.paths_.end()) return;
        paths_.emplace(destination.valueDisplayName(target), entry->second);
    }

    void erase(const Graph& graph, ValueId value) {
        if (!paths_.empty()) paths_.erase(graph.valueDisplayName(value));
    }

    void publish(Graph& graph) {
        if (paths_.empty()) {
            graph.eraseMetadata(valueSourcesMetadata);
            return;
        }
        // Sort once at publication, preserving source order within each name.
        std::vector<Paths::value_type*> sorted;
        sorted.reserve(paths_.size());
        std::size_t count = 0;
        for (auto& entry : paths_) {
            sorted.push_back(&entry);
            count += entry.second.size();
        }
        std::ranges::sort(sorted, {}, &Paths::value_type::first);
        std::vector<std::string> rows;
        rows.reserve(count * 2);
        for (auto* entry : sorted) {
            for (auto& path : entry->second) {
                rows.push_back(entry->first);
                rows.push_back(std::move(path));
            }
        }
        graph.setMetadata(valueSourcesMetadata, std::move(rows));
    }

private:
    using Paths = std::unordered_map<std::string, std::vector<std::string>>;
    Paths paths_;
};

class FeedbackEdits {
public:
    explicit FeedbackEdits(Graph& graph) : graph_(graph) {}

    OperationId operation(OperationKind kind) {
        const auto id = graph_.createTemporaryOperation(kind);
        operations_.push_back(id);
        return id;
    }

    ValueId value(const LogicalType& type, bool named = false) {
        const auto id = named ? graph_.createValue(type) : graph_.createTemporaryValue(type);
        values_.push_back(id);
        return id;
    }

    void save(OperationId id) {
        if (saved_.insert(id).second)
            previous_.push_back(graph_.getOperation(id));
    }

    void rollback() {
        for (auto entry = previous_.rbegin(); entry != previous_.rend(); ++entry) {
            const auto id = entry->id();
            std::vector<std::string> keys;
            for (const auto attr : graph_.opAttrRange(id))
                keys.emplace_back(attr.key());
            for (const auto& key : keys)
                graph_.eraseAttr(id, key);
            graph_.setOpKind(id, entry->kind());
            graph_.replaceOperands(id, entry->operands());
            for (const auto& attr : entry->attrs())
                graph_.setAttr(id, attr.key, attr.value);
        }
        for (auto entry = operations_.rbegin(); entry != operations_.rend(); ++entry)
            graph_.eraseOpUnchecked(*entry);
        for (auto entry = values_.rbegin(); entry != values_.rend(); ++entry)
            graph_.eraseValue(*entry);
    }

private:
    Graph& graph_;
    std::vector<OperationId> operations_;
    std::vector<ValueId> values_;
    std::unordered_set<OperationId, OperationIdHash> saved_;
    std::vector<Operation> previous_;
};

class Materializer {
public:
    Materializer(Graph& graph, ValueSources& sources, FeedbackEdits& edits)
        : graph_(graph), sources_(sources), edits_(edits) {}

    void split(const SplitPlan& plan) {
        if (!plan.useful) return;
        for (const auto& projection : plan.projections) {
            const auto& cuts = plan.cuts.at(projection.result);
            auto& pieces = fragments_[projection.result];
            for (auto begin = cuts.begin(), end = std::next(begin); end != cuts.end(); ++begin, ++end) {
                auto target = projection.result;
                if (cuts.size() > 2) {
                    const auto type = flatType(projection.result, *end - *begin);
                    target = edits_.value(type, sources_.contains(graph_, projection.result));
                    graph_.copyValueSrcLoc(target, graph_, projection.result);
                    sources_.copy(graph_, target, graph_, projection.result, sources_);
                }
                pieces.push_back({*begin, *end, target});
            }
        }

        for (const auto& projection : plan.projections) {
            const auto& pieces = fragments_.at(projection.result);
            std::vector<ValueId> packed;
            packed.reserve(pieces.size());
            for (const auto& piece : pieces) {
                const auto replacement = project(projection, piece, pieces.size() == 1 ? projection.operation : OperationId{});
                packed.push_back(replacement);
            }
            if (packed.size() > 1) {
                std::ranges::reverse(packed);
                emit(op::concat, packed, projection.result, projection.operation, projection.operation);
            }
        }
    }

private:
    LogicalType flatType(ValueId value, int32_t width) const {
        return {ValueType::Logic, width, false, graph_.valueDomain(value), {}};
    }

    OperationId emit(OperationKind kind, std::span<const ValueId> operands, ValueId result,
                     OperationId source, OperationId reuse = {}) {
        const auto operation = reuse ? reuse : edits_.operation(kind);
        if (reuse) {
            edits_.save(operation);
            std::vector<std::string> obsolete;
            for (const auto attribute : graph_.opAttrRange(operation)) {
                const auto key = attribute.key();
                if (key != sourceAttr && key != "originModules" && !key.starts_with("firrtl.node.") &&
                    !core::detail::isFirrtlProvenanceKey(key))
                    obsolete.emplace_back(key);
            }
            for (const auto& key : obsolete) graph_.eraseAttr(operation, key);
            graph_.setOpKind(operation, kind);
            graph_.replaceOperands(operation, operands);
        } else {
            graph_.copyOpSrcLoc(operation, graph_, source);
            if (const auto provenance = graph_.opAttrRange(source).find(sourceAttr))
                graph_.setAttrView(operation, sourceAttr, provenance->value());
            for (const auto operand : operands) graph_.addOperand(operation, operand);
        }
        if (!reuse) graph_.addResult(operation, result);
        return operation;
    }

    ValueId constant(LogicalType type, uint64_t value, OperationId source, ValueId result = {}, OperationId reuse = {}) {
        if (!result) result = edits_.value(type);
        const auto producer = emit(op::constant, {}, result, source, reuse);
        graph_.setAttr(producer, "constValue", std::to_string(type.width) + "'d" + std::to_string(value));
        return result;
    }

    ValueId view(ValueId value, int32_t begin, int32_t width, OperationId source) {
        auto type = flatType(value, width);
        const bool whole = begin == 0 && width == graph_.valueWidth(value);
        if (whole) type.isSigned = graph_.valueSigned(value);
        const auto found = fragments_.find(value);
        if (found != fragments_.end()) {
            const auto& pieces = found->second;
            const auto piece = std::ranges::lower_bound(pieces, begin, {}, &Fragment::begin);
            if (piece != pieces.end() && piece->begin == begin && piece->end == begin + width) return piece->value;
            // Arithmetic prefixes span all preceding fragments. Rebuild
            // them from those fragments so no edge back to the full view is
            // introduced.
            if (piece != pieces.end() && piece->begin == begin) {
                std::vector<ValueId> packed;
                for (auto next = piece; next != pieces.end() && next->end <= begin + width; ++next) {
                    packed.push_back(next->value);
                    if (next->end != begin + width) continue;
                    std::ranges::reverse(packed);
                    const auto result = edits_.value(type);
                    emit(op::concat, packed, result, source);
                    return result;
                }
            }
        }
        if (whole && graph_.valueShape(value).empty()) return value;
        const auto result = edits_.value(type);
        graph_.copyValueSrcLoc(result, graph_, value);
        const ValueId operands[]{value};
        if (whole) {
            emit(op::assign, operands, result, source);
        } else {
            const auto slice = emit(op::sliceStatic, operands, result, source);
            graph_.setAttr(slice, "sliceStart", static_cast<int64_t>(begin));
            graph_.setAttr(slice, "sliceEnd", static_cast<int64_t>(begin) + width - 1);
        }
        return result;
    }

    ValueId view(const Route& route, const Fragment& piece, OperationId source) {
        return view(route.source, route.sourceBegin + (piece.begin - route.begin), piece.end - piece.begin, source);
    }

    void forward(ValueId input, ValueId output, OperationId source, OperationId reuse) {
        const ValueId operands[]{input};
        emit(graph_.valueDomain(input) == graph_.valueDomain(output) ? op::assign : op::concat,
             operands, output, source, reuse);
    }

    void update(const Projection& projection, const Fragment& piece, OperationId reuse) {
        const auto operation = projection.operation;
        std::vector<const ArrayWrite*> applicable;
        for (auto it = projection.writes.rbegin(); it != projection.writes.rend(); ++it) {
            if (it->data.begin > piece.begin || it->data.end < piece.end) continue;
            applicable.push_back(&*it);
            if (it->unconditional && it->selection.empty()) break;
        }
        ValueId prior;
        if (!applicable.empty() && applicable.back()->unconditional && applicable.back()->selection.empty()) {
            prior = view(applicable.back()->data, piece, operation);
            applicable.pop_back();
        } else {
            prior = view(projection.routes.front(), piece, operation);
        }
        if (applicable.empty()) {
            forward(prior, piece.value, operation, reuse);
            return;
        }
        for (auto it = applicable.rbegin(); it != applicable.rend(); ++it) {
            const auto& write = **it;
            auto condition = write.enable;
            for (const auto& [index, coordinate] : write.selection) {
                const auto coordinateValue = constant(flatType(index, graph_.valueWidth(index)), coordinate, operation);
                const auto match = edits_.value(flatType(index, 1));
                const ValueId comparison[]{index, coordinateValue};
                emit(op::eq, comparison, match, operation);
                const LogicalType conjunctionType{ValueType::Logic, 1, false,
                    graph_.valueDomain(condition) == LogicDomain::FourState ||
                    graph_.valueDomain(match) == LogicDomain::FourState ? LogicDomain::FourState : LogicDomain::TwoState, {}};
                const auto both = edits_.value(conjunctionType);
                const ValueId conjunction[]{condition, match};
                emit(op::bitAnd, conjunction, both, operation);
                condition = both;
            }
            const auto data = view(write.data, piece, operation);
            const bool last = std::next(it) == applicable.rend();
            const auto target = last ? piece.value : edits_.value(flatType(piece.value, piece.end - piece.begin));
            const ValueId mux[]{condition, data, prior};
            emit(op::mux, mux, target, operation, last ? reuse : OperationId{});
            prior = target;
        }
    }

    ValueId project(const Projection& projection, const Fragment& piece, OperationId reuse) {
        const auto operation = projection.operation;
        const auto width = piece.end - piece.begin;
        switch (projection.kind) {
        case ProjectionKind::ArrayUpdate:
            update(projection, piece, reuse);
            break;
        case ProjectionKind::ArraySelect: {
            std::vector<ValueId> packed;
            packed.reserve(projection.routes.size());
            const auto base = projection.arraySource;
            ValueId unreachable;
            for (auto route = projection.routes.rbegin(); route != projection.routes.rend(); ++route) {
                if (route->source) packed.push_back(view(*route, piece, operation));
                else {
                    if (!unreachable) unreachable = constant(flatType(base, width), 0, operation);
                    packed.push_back(unreachable);
                }
            }
            const auto shape = graph_.valueShape(base).first(projection.indices.size());
            auto arrayType = flatType(base, static_cast<int32_t>(packed.size() * width));
            arrayType.shape.assign(shape.begin(), shape.end());
            const auto assembly = edits_.value(arrayType);
            emit(op::concat, packed, assembly, operation);
            std::vector<ValueId> operands{assembly};
            operands.insert(operands.end(), projection.indices.begin(), projection.indices.end());
            if (graph_.valueShape(piece.value).empty()) {
                emit(op::sliceArray, operands, piece.value, operation, reuse);
            } else {
                const auto selected = edits_.value(flatType(piece.value, width));
                emit(op::sliceArray, operands, selected, operation);
                forward(selected, piece.value, operation, reuse);
            }
            break;
        }
        case ProjectionKind::Arithmetic: {
            std::vector<ValueId> operands;
            for (const auto& route : projection.routes)
                operands.push_back(view(route.source, 0, std::min(piece.end, route.end), operation));
            if (piece.begin == 0) {
                emit(graph_.opKind(operation), operands, piece.value, operation, reuse);
            } else {
                const auto prefix = edits_.value(flatType(piece.value, piece.end));
                emit(graph_.opKind(operation), operands, prefix, operation);
                const ValueId slices[]{prefix};
                const auto slice = emit(op::sliceStatic, slices, piece.value, operation, reuse);
                graph_.setAttr(slice, "sliceStart", static_cast<int64_t>(piece.begin));
                graph_.setAttr(slice, "sliceEnd", static_cast<int64_t>(piece.end) - 1);
            }
            break;
        }
        case ProjectionKind::DynamicShift: {
            const auto& shift = *projection.dynamicShift;
            const auto dataWidth = graph_.valueWidth(shift.data);
            const auto begin = shift.left ? std::max(0, piece.begin - shift.maxOffset) : piece.begin;
            const auto end = shift.left ? piece.end : static_cast<int32_t>(
                std::min<int64_t>(dataWidth, static_cast<int64_t>(piece.end) + shift.maxOffset));
            const auto data = view(shift.data, begin, end - begin, operation);
            const ValueId operands[]{data, shift.offset};
            const auto kind = graph_.opKind(operation);
            if (kind == op::sliceDynamic) {
                const auto selected = emit(kind, operands, piece.value, operation, reuse);
                graph_.setAttr(selected, "sliceWidth", static_cast<int64_t>(width));
            } else if (end - begin == width) {
                emit(kind, operands, piece.value, operation, reuse);
            } else {
                const auto shifted = edits_.value(flatType(piece.value, end - begin));
                emit(kind, operands, shifted, operation);
                const ValueId slices[]{shifted};
                const auto part = emit(op::sliceStatic, slices, piece.value, operation, reuse);
                const auto offset = static_cast<int64_t>(piece.begin) - begin;
                graph_.setAttr(part, "sliceStart", offset);
                graph_.setAttr(part, "sliceEnd", offset + width - 1);
            }
            break;
        }
        case ProjectionKind::Copy:
        case ProjectionKind::Shift: {
            const auto route = std::ranges::find_if(projection.routes, [&](const Route& candidate) {
                return candidate.begin <= piece.begin && piece.end <= candidate.end;
            });
            if (route != projection.routes.end()) {
                forward(view(*route, piece, operation), piece.value, operation, reuse);
            } else if (projection.signSource) {
                const auto sign = view(projection.signSource, graph_.valueWidth(projection.signSource) - 1, 1, operation);
                if (width == 1) {
                    forward(sign, piece.value, operation, reuse);
                } else {
                    const ValueId operands[]{sign};
                    const auto fill = emit(op::replicate, operands, piece.value, operation, reuse);
                    graph_.setAttr(fill, "rep", static_cast<int64_t>(width));
                }
            } else {
                constant(graph_.valueLogicalType(piece.value), 0, operation, piece.value, reuse);
            }
            break;
        }
        case ProjectionKind::Pointwise:
        case ProjectionKind::Mux: {
            std::vector<ValueId> operands;
            if (projection.selector) operands.push_back(projection.selector);
            for (const auto& route : projection.routes) operands.push_back(view(route, piece, operation));
            emit(graph_.opKind(operation), operands, piece.value, operation, reuse);
            break;
        }
        }
        return piece.value;
    }

    Graph& graph_;
    ValueSources& sources_;
    FeedbackEdits& edits_;
    std::unordered_map<ValueId, std::vector<Fragment>, ValueIdHash> fragments_;
};

bool externalValue(const Graph& graph, ValueId value) {
    return graph.valueIsInput(value) || graph.valueIsOutput(value) || graph.valueIsInout(value) ||
           graph.isDeclaredSymbol(graph.valueSymbol(value));
}

bool isFullLatchMask(const Graph& graph, ValueId value) {
    const auto producer = graph.valueDef(value);
    if (!producer || graph.opKind(producer) != op::constant) return false;
    const auto literal = readAttribute<std::string>(graph, producer, "constValue").value();
    if (literal == "'1") return true;
    if (literal == "'0" || literal == "x" || literal == "X" || literal == "'x" || literal == "'X" ||
        literal == "z" || literal == "Z" || literal == "'z" || literal == "'Z" || literal == "?") return false;
    const auto width = graph.valueWidth(value);
    auto bits = slang::SVInt::fromString(literal);
    bits.setSigned(graph.valueSigned(value));
    bits = bits.resize(width);
    return !bits.hasUnknown() && bits.countOnes() == static_cast<unsigned>(width);
}

class TransparentLatchRead {
public:
    TransparentLatchRead(Graph& graph, ValueSources& sources, FeedbackEdits& edits, OperationId read)
        : graph_(graph), sources_(sources), edits_(edits), read_(read), result_(graph.opResults(read).front()),
          type_(graph.valueLogicalType(result_)) {}

    void expand(OperationId writer, bool fullMask) {
        const auto operands = graph_.opOperands(writer);
        auto enable = operands[0];
        const auto data = operands[1];
        const auto mask = operands[2];
        const auto target = readAttribute<std::string>(graph_, read_, "latchSymbol").value();
        const auto saved = emit(op::latchReadPort, type_, {});
        graph_.setAttr(graph_.valueDef(saved), "latchSymbol", target);

        ValueId updated = data;
        if (type_.domain == LogicDomain::TwoState) {
            if (!fullMask) {
                // Change just the selected bits, using three packed operations.
                const auto difference = emit(op::bitXor, type_, {data, saved});
                const auto selected = emit(op::bitAnd, type_, {difference, mask});
                updated = emit(op::bitXor, type_, {saved, selected});
            }
        } else {
            const auto one = emit(op::constant, bitType(), {});
            graph_.setAttr(graph_.valueDef(one), "constValue", std::string("1'b1"));
            enable = emit(op::caseEq, bitType(), {enable, one});
            if (!fullMask) {
                // Procedural writes hold on X/Z masks and preserve Z data.
                std::vector<ValueId> lanes;
                lanes.reserve(type_.width);
                for (int32_t bit = type_.width; bit-- > 0;) {
                    const auto writeLane = emit(op::caseEq, bitType(), {slice(mask, bit), one});
                    lanes.push_back(emit(op::mux, bitType(), {writeLane, slice(data, bit), slice(saved, bit)}));
                }
                updated = emit(op::concat, type_, lanes);
            }
        }

        // Preserve the original value and all of its consumers. A latch whose
        // data depends on this value now exposes its feedback to SCC analysis.
        edits_.save(read_);
        graph_.eraseAttr(read_, "latchSymbol");
        graph_.setOpKind(read_, op::mux);
        const ValueId select[]{enable, updated, saved};
        graph_.replaceOperands(read_, select);
    }

private:
    LogicalType bitType() const {
        return {ValueType::Logic, 1, false, type_.domain, {}};
    }

    ValueId slice(ValueId value, int32_t bit) {
        if (type_.width == 1) return value;
        const auto part = emit(op::sliceStatic, bitType(), {value});
        graph_.setAttr(graph_.valueDef(part), "sliceStart", static_cast<int64_t>(bit));
        graph_.setAttr(graph_.valueDef(part), "sliceEnd", static_cast<int64_t>(bit));
        return part;
    }

    ValueId emit(OperationKind kind, const LogicalType& type, std::span<const ValueId> operands) {
        const auto value = edits_.value(type);
        const auto operation = edits_.operation(kind);
        for (const auto operand : operands) graph_.addOperand(operation, operand);
        graph_.addResult(operation, value);
        graph_.copyOpSrcLoc(operation, graph_, read_);
        graph_.copyValueSrcLoc(value, graph_, result_);
        if (const auto source = graph_.opAttrRange(read_).find(sourceAttr))
            graph_.setAttrView(operation, sourceAttr, source->value());
        sources_.copy(graph_, value, graph_, result_, sources_);
        return value;
    }

    ValueId emit(OperationKind kind, const LogicalType& type, std::initializer_list<ValueId> operands) {
        return emit(kind, type, std::span(operands.begin(), operands.size()));
    }

    Graph& graph_;
    ValueSources& sources_;
    FeedbackEdits& edits_;
    OperationId read_;
    ValueId result_;
    LogicalType type_;
};

struct LatchReadPlan {
    OperationId read;
    OperationId writer;
    bool fullMask;
};

std::vector<LatchReadPlan> planTransparentLatchReads(const Graph& graph, std::size_t threads) {
    if (aTrueMetadata(graph, latchReadsNormalized)) return {};

    namespace sim = dialect::grhsim;
    std::unordered_map<OperationId, OperationId, OperationIdHash> writers;
    std::vector<OperationId> reads;
    for (const auto operation : graph.operations()) {
        const auto kind = graph.opKind(operation);
        if (kind == op::latchReadPort) reads.push_back(operation);
        if (kind != sim::op::latchWritePort) continue;
        const auto target = sim::writerTarget(graph, operation);
        if (!writers.emplace(target, operation).second)
            throw std::runtime_error(graph.operationDisplayName(target) + " has multiple latch write ports");
    }

    std::vector<LatchReadPlan> plan(reads.size());
    parallelFor(reads.size(), threads, [&](std::size_t index) {
        const auto read = reads[index];
        const auto name = readAttribute<std::string>(graph, read, "latchSymbol").value();
        const auto found = std::as_const(writers).find(graph.findOperation(name));
        if (found == writers.end()) return;
        if (const auto problem = verifyOpDefinition(graph, read); !problem.empty())
            throw std::runtime_error(graph.operationDisplayName(read) + ": " + problem);
        const auto writer = found->second;
        if (const auto problem = verifyOpDefinition(graph, writer); !problem.empty())
            throw std::runtime_error(graph.operationDisplayName(writer) + ": " + problem);
        plan[index] = {read, writer, isFullLatchMask(graph, graph.opOperands(writer)[2])};
    });
    std::erase_if(plan, [](const auto& candidate) { return !candidate.read; });
    return plan;
}

void expandIndexedRead(Graph& graph, FeedbackEdits& edits, OperationId operation) {
    const auto stateName = readAttribute<std::string>(graph, operation, "regSymbol").value();
    const auto result = graph.opResults(operation).front();
    const auto indices = graph.opOperands(operation);
    std::vector<ValueId> sliceOperands;
    const auto state = grh::stateLogicalType(graph, graph.findOperation(stateName));
    if (indices.empty() || indices.size() > state.shape.size())
        throw std::runtime_error(graph.operationDisplayName(operation) + " has invalid indexed state read rank");
    auto snapshotType = graph.valueLogicalType(result);
    snapshotType.width = state.width;
    snapshotType.shape = state.shape;

    // The array read may have a flat result view, while sliceArray requires
    // the actual suffix shape. Preserve the original result's type with assign.
    auto sliceType = graph.valueLogicalType(result);
    sliceType.shape.assign(state.shape.begin() + indices.size(), state.shape.end());
    sliceOperands.reserve(indices.size() + 1);
    sliceOperands.push_back(ValueId{});
    sliceOperands.insert(sliceOperands.end(), indices.begin(), indices.end());
    for (std::size_t axis = 0; axis + 1 < sliceOperands.size(); ++axis) {
        auto& index = sliceOperands[axis + 1];
        const auto type = graph.valueLogicalType(index);
        const auto width = static_cast<int32_t>(std::bit_width(static_cast<uint64_t>(state.shape[axis] - 1)) + 1);
        if (type.isSigned && type.width < width) {
            // The unsigned snapshot slice must reject negative state indices.
            // Preserve their bits with enough sign extension to exceed the axis extent.
            const auto signBit = static_cast<int64_t>(type.width - 1);
            const auto sign = edits.value({ValueType::Logic, 1, false, type.domain, {}});
            const auto slice = edits.operation(op::sliceStatic);
            graph.addOperand(slice, index);
            graph.addResult(slice, sign);
            graph.setAttr(slice, "sliceStart", signBit);
            graph.setAttr(slice, "sliceEnd", signBit);
            graph.copyOpSrcLoc(slice, graph, operation);

            const auto widened = edits.value({ValueType::Logic, width, false, type.domain, {}});
            const auto concat = edits.operation(op::concat);
            for (int32_t bit = type.width; bit < width; ++bit)
                graph.addOperand(concat, sign);
            graph.addOperand(concat, index);
            graph.addResult(concat, widened);
            graph.copyOpSrcLoc(concat, graph, operation);
            index = widened;
        }
    }
    const auto snapshot = edits.value(snapshotType);
    const auto read = edits.operation(op::registerReadPort);
    graph.addResult(read, snapshot);
    graph.setAttr(read, "regSymbol", stateName);
    graph.copyOpSrcLoc(read, graph, operation);
    if (const auto source = graph.opAttrRange(operation).find(sourceAttr))
        graph.setAttrView(read, sourceAttr, source->value());
    sliceOperands.front() = snapshot;
    edits.save(operation);
    graph.eraseAttr(operation, "regSymbol");
    if (graph.valueLogicalType(result) == sliceType) {
        graph.setOpKind(operation, op::sliceArray);
        graph.replaceOperands(operation, sliceOperands);
    } else {
        const auto slice = edits.operation(op::sliceArray);
        const auto value = edits.value(sliceType);
        for (const auto operand : sliceOperands) graph.addOperand(slice, operand);
        graph.addResult(slice, value);
        graph.copyOpSrcLoc(slice, graph, operation);
        if (const auto source = graph.opAttrRange(operation).find(sourceAttr))
            graph.setAttrView(slice, sourceAttr, source->value());
        graph.setOpKind(operation, op::assign);
        const ValueId operands[]{value};
        graph.replaceOperands(operation, operands);
    }
}

struct Boundary {
    std::vector<ValueId> inputs;
    std::vector<ValueId> outputs;
    std::vector<ValueId> privateValues;
    std::vector<std::string> sources;
};

Boundary collectBoundary(const Graph& graph, const Component& component,
                         const std::unordered_set<ValueId, ValueIdHash>& externalPorts) {
    std::unordered_set<OperationId, OperationIdHash> members(component.begin(), component.end());
    std::unordered_set<ValueId, ValueIdHash> inputs;
    Boundary boundary;
    for (const auto operation : component) {
        if (operationEffect(graph, operation) != OpEffect::Pure || graph.opKind(operation) == fixedPoint)
            throw std::runtime_error(graph.operationDisplayName(operation) + " (" +
                std::string(toString(graph.opKind(operation))) + ") is effectful and lies in combinational feedback");
        for (const auto operand : graph.opOperands(operation)) {
            if (!members.contains(graph.valueDef(operand)) && inputs.insert(operand).second)
                boundary.inputs.push_back(operand);
        }
        for (const auto result : graph.opResults(operation)) {
            const bool outside = std::ranges::any_of(graph.valueUsers(result), [&](const ValueUser& user) {
                return !members.contains(user.operation);
            });
            if (outside || externalValue(graph, result) || externalPorts.contains(result)) boundary.outputs.push_back(result);
            else boundary.privateValues.push_back(result);
        }
        if (const auto annotation = readAttribute<std::vector<std::string>>(graph, operation, sourceAttr))
            boundary.sources.insert(boundary.sources.end(), annotation->begin(), annotation->end());
    }
    std::ranges::sort(boundary.sources);
    boundary.sources.erase(std::unique(boundary.sources.begin(), boundary.sources.end()), boundary.sources.end());
    return boundary;
}

void fillBody(const Graph& source, Graph& body, const Component& component, const Boundary& boundary,
              const ValueSources& sources) {
    std::unordered_map<ValueId, ValueId, ValueIdHash> values;
    ValueSources bodySources;
    const auto copyValue = [&](ValueId original) {
        const auto replica = body.createValue(body.internSymbol("v" + std::to_string(original.index)),
                                              source.valueLogicalType(original));
        body.copyValueSrcLoc(replica, source, original);
        bodySources.copy(body, replica, source, original, sources);
        values.emplace(original, replica);
        return replica;
    };
    for (std::size_t i = 0; i < boundary.inputs.size(); ++i)
        body.bindInputPort("in" + std::to_string(i), copyValue(boundary.inputs[i]));
    for (const auto operation : component) {
        for (const auto result : source.opResults(operation)) copyValue(result);
    }
    for (std::size_t i = 0; i < boundary.outputs.size(); ++i)
        body.bindOutputPort("out" + std::to_string(i), values.at(boundary.outputs[i]));

    for (const auto operation : component) {
        const auto replica = body.createOperation(source.opKind(operation),
                                                   body.internSymbol("op" + std::to_string(operation.index)));
        for (const auto operand : source.opOperands(operation)) body.addOperand(replica, values.at(operand));
        for (const auto result : source.opResults(operation)) body.addResult(replica, values.at(result));
        for (const auto attribute : source.opAttrRange(operation)) body.setAttrView(replica, attribute.key(), attribute.value());
        body.copyOpSrcLoc(replica, source, operation);
    }
    bodySources.publish(body);
    body.setMetadata(fixedPointBodyMetadata, true);
}

OperationId prepareContraction(Graph& graph, FeedbackEdits& edits, const Component& component,
                               const Boundary& boundary, const ValueSources& sources,
                               std::vector<std::string>& created) {
    const auto prefix = std::string(fixedPointBodyPrefix) + graph.symbol() + '.' +
                        std::to_string(component.front().index);
    std::string name = prefix;
    for (std::size_t suffix = 1; graph.owner().findGraph(name); ++suffix)
        name = prefix + '.' + std::to_string(suffix);
    auto body = graph.owner().createUnpublishedGraph(name);
    fillBody(graph, *body, component, boundary, sources);

    const auto operation = edits.operation(fixedPoint);
    graph.copyOpSrcLoc(operation, graph, component.front());
    for (const auto member : component)
        if (member != component.front()) core::detail::mergeFirrtlProvenance(graph, operation, member);
    graph.setAttr(operation, bodyAttribute, name);
    if (!boundary.sources.empty()) graph.setAttr(operation, sourceAttr, boundary.sources);
    for (const auto operand : boundary.inputs) graph.addOperand(operation, operand);
    created.push_back(name);
    graph.owner().publishGraph(std::move(body));
    return operation;
}

} // namespace

bool normalizeGraph(Graph& graph, std::size_t threads) {
    const auto latchReads = planTransparentLatchReads(graph, threads);
    auto components = latchReads.empty() ? cyclicComponents(graph, threads) : std::vector<Component>{};
    if (components.empty() && latchReads.empty()) return false;
    FeedbackEdits edits(graph);
    std::vector<std::string> created;
    ValueSources sources(graph);
    std::vector<Boundary> boundaries;
    std::vector<OperationId> contractions;
    try {
        if (!latchReads.empty()) {
            for (const auto& plan : latchReads)
                TransparentLatchRead(graph, sources, edits, plan.read).expand(plan.writer, plan.fullMask);
            components = cyclicComponents(graph, threads);
        }
        // Turn indexed state reads in feedback into an explicit state snapshot
        // feeding the pure array selection inside the component.
        bool expandedRead = false;
        for (const auto& component : components) {
            for (const auto operation : component) {
                if (graph.opKind(operation) != op::registerReadArrayPort) continue;
                expandIndexedRead(graph, edits, operation);
                expandedRead = true;
            }
        }
        if (expandedRead) components = cyclicComponents(graph, threads);

        std::vector<SplitPlan> splitPlans(components.size());
        parallelFor(components.size(), threads, [&](std::size_t index) {
            splitPlans[index] = planSplit(graph, components[index]);
        });
        bool split = false;
        for (const auto& plan : splitPlans) {
            if (!plan.useful) continue;
            Materializer(graph, sources, edits).split(plan);
            split = true;
        }
        if (split) components = cyclicComponents(graph, threads);

        boundaries.resize(components.size());
        const auto externalPorts = externalPortValues(graph);
        parallelFor(components.size(), threads, [&](std::size_t index) {
            boundaries[index] = collectBoundary(graph, components[index], externalPorts);
        });
        contractions.reserve(components.size());
        for (std::size_t index = 0; index < components.size(); ++index)
            contractions.push_back(prepareContraction(graph, edits, components[index], boundaries[index], sources, created));
    } catch (...) {
        for (const auto& name : created) graph.owner().deleteGraph(name);
        edits.rollback();
        throw;
    }
    // Every cyclic component has been analyzed and its replacement prepared.
    // Contracting these maximal SCCs leaves the acyclic condensation graph.
    for (std::size_t index = 0; index < components.size(); ++index) {
        for (const auto member : components[index]) graph.eraseOpUnchecked(member);
        for (const auto result : boundaries[index].outputs) graph.addResult(contractions[index], result);
        for (const auto value : boundaries[index].privateValues) {
            sources.erase(graph, value);
            if (!graph.eraseValue(value))
                throw std::logic_error("Failed to remove private fixed-point member value " + graph.valueDisplayName(value));
        }
    }
    sources.publish(graph);
    if (!latchReads.empty()) graph.setMetadata(latchReadsNormalized, true);
    return true;
}

std::string verifyFixedPoint(const Graph& graph, OperationId operation) {
    const auto name = readAttribute<std::string>(graph, operation, bodyAttribute);
    const auto* body = name ? graph.owner().findGraph(*name) : nullptr;
    if (!body || body == &graph || !aTrueMetadata(*body, fixedPointBodyMetadata)) return "missing fixed-point body graph";
    if (std::ranges::find(graph.owner().topGraphs(), body->symbol()) != graph.owner().topGraphs().end())
        return "fixed-point body must be private";
    if (body->semanticTree() || !body->inoutPorts().empty() || !body->declaredSymbols().empty())
        return "fixed-point body carries a SemanticTree, an inout, or declarations";

    const auto operands = graph.opOperands(operation);
    const auto results = graph.opResults(operation);
    const auto inputs = body->inputPorts();
    const auto outputs = body->outputPorts();
    if (inputs.size() != operands.size() || outputs.size() != results.size()) return "fixed-point boundary count mismatch";

    std::unordered_set<ValueId, ValueIdHash> inputSet, outputSet, operandSet;
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        const auto value = inputs[i].value;
        if (inputs[i].name != "in" + std::to_string(i) || body->valueDef(value) || body->valueUsers(value).empty() ||
            !inputSet.insert(value).second || !operandSet.insert(operands[i]).second ||
            body->valueLogicalType(value) != graph.valueLogicalType(operands[i]))
            return "invalid fixed-point input " + std::to_string(i);
    }
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        const auto value = outputs[i].value;
        if (outputs[i].name != "out" + std::to_string(i) || !body->valueDef(value) ||
            !outputSet.insert(value).second || body->valueLogicalType(value) != graph.valueLogicalType(results[i]))
            return "invalid fixed-point output " + std::to_string(i);
    }

    for (const auto member : body->operations()) {
        const auto description = body->operationDisplayName(member);
        const auto* definition = findOpDefinition(body->opKind(member));
        if (!definition || definition->effectFor(*body, member) != OpEffect::Pure || body->opKind(member) == fixedPoint)
            return "invalid fixed-point member " + description;
        if (const auto problem = verifyOpDefinition(*body, member); !problem.empty()) return description + " " + problem;
        if (const auto problem = definition->verifyInGraph(graph.owner(), *body, member); !problem.empty())
            return description + " " + problem;
        for (const auto operand : body->opOperands(member)) {
            if (operand.graph != body->id() || (!body->valueDef(operand) && !inputSet.contains(operand)))
                return "unbound operand in fixed-point member " + description;
        }
    }
    for (const auto value : body->values()) {
        body->valueLogicalType(value).validate();
        if (!body->valueDef(value) && !inputSet.contains(value))
            return "unbound fixed-point value " + body->valueDisplayName(value);
    }
    const auto components = cyclicComponents(*body, 1);
    if (components.size() != 1 || components.front().size() != body->operations().size())
        return "fixed-point body must contain exactly one cyclic strong component";
    return {};
}

} // namespace wolvrix::lib::transform::simplify

