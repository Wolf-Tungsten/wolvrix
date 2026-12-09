#include "../../lib/emit/grhsim_bool_lane_pack.hpp"

#include <algorithm>
#include <iostream>
#include <stdexcept>

namespace {

using namespace wolvrix::lib::emit::bool_lanes;
namespace op = wolvrix::lib::dialect::grh::op;

void check(bool ok, const char *message)
{
    if (!ok) {
        throw std::runtime_error(message);
    }
}

void checkHorizontalSink(unsigned width, Kind reduction)
{
    std::vector<Row> rows;
    Id id = 1;
    for (unsigned start = 0; start < width; start += 64) {
        const unsigned size = std::min(64u, width - start);
        std::vector<Id> results;
        for (unsigned j = 0; j < size; ++j) {
            Row lane;
            lane.value = lane.op = id++;
            lane.flags = OneBit;
            lane.kind = classify(op::bitXor);
            lane.width = lane.uses = 1;
            lane.args = {10000, 20000 + start + j};
            rows.push_back(lane);
            for (unsigned k = 0; k < 8; ++k) {
                const Id input = lane.value;
                lane.op = lane.value = id++;
                lane.kind = classify(op::bitNot);
                lane.args = {input};
                rows.push_back(lane);
            }
            results.push_back(lane.value);
        }
        Row concat;
        concat.value = concat.op = id++;
        concat.kind = classify(op::concat);
        concat.uses = 1;
        concat.width = size;
        concat.args = std::move(results);
        rows.push_back(concat);
        Row sink;
        sink.value = sink.op = id++;
        sink.kind = reduction;
        sink.width = 1;
        sink.args = {concat.value};
        rows.push_back(sink);
    }

    const auto plan = Planner(rows, false).run();
    check((width == 1 && plan.packs.empty()) ||
          (width > 1 && plan.packs.size() == 1 && plan.packs.front().sinkKind == reduction &&
           plan.packs.front().roots.size() == std::min(64u, width)),
          "unexpected reduction packing");
    for (auto &row : rows) {
        if (bitOp(row)) {
            row.arm = row.op;
        }
    }
    check(Planner(rows, false).run().packs.empty(), "cross-arm pack was accepted");
}

} // namespace

int main()
{
    try {
        check(classify(op::arrayCreate) == Kind::Other, "shaped array assembly was treated as concat");
        for (unsigned width : {1u, 2u, 63u, 64u, 65u}) {
            for (auto reduction : {classify(op::reduceOr), classify(op::reduceAnd)}) {
                checkHorizontalSink(width, reduction);
            }
        }
    } catch (const std::exception &error) {
        std::cerr << "grhsim Boolean lane planner: " << error.what() << '\n';
        return 1;
    }
}
