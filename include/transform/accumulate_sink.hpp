#ifndef WOLVRIX_TRANSFORM_ACCUMULATE_SINK_HPP
#define WOLVRIX_TRANSFORM_ACCUMULATE_SINK_HPP

#include "core/transform.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform
{

struct AccumulateSinkOptions
{
    enum class Mode { Audit, Drop, Bank };
    Mode mode = Mode::Audit;
    std::size_t maxConeOps = 256;
    std::size_t maxLeaves = 8;
    std::string reportPath;
    std::string path;
};

struct AccumulateSinkLeaf
{
    enum class Kind { Add, Hold, Constant };
    Kind kind = Kind::Hold;
    std::vector<std::pair<core::ValueId, bool>> path;
    core::ValueId constant;
};

struct AccumulateSink
{
    std::string regSymbol;
    int32_t width = 0;
    core::OperationId regOp;
    core::OperationId writeOp;
    core::OperationId addOp;
    std::vector<core::OperationId> readOps;
    core::ValueId updateCond;
    core::ValueId increment;
    std::vector<AccumulateSinkLeaf> leaves;
    std::vector<core::OperationId> observers;
    std::vector<core::OperationId> coneOps;
    bool observesCondition = false;
};

struct AccumulateSinkStats
{
    std::size_t registers = 0;
    std::size_t accepted = 0;
    std::size_t noRead = 0;
    std::size_t writePorts = 0;
    std::size_t writeShape = 0;
    std::size_t core = 0;
    std::size_t escapes = 0;
    std::size_t coneLimit = 0;
    std::size_t selfDependent = 0;
    std::size_t conditionObservers = 0;
    std::size_t otherSinks = 0;
    std::vector<std::pair<std::string, std::size_t>> otherShapes;
    std::vector<std::string> otherExamples;
};

// Bank mode keeps the scalar write op, mask (when present), events and
// writerOrder. Its first two operands become clearEnable and increment.
// The GRHSIM backend updates state to clearEnable ? clearValue : state + increment
// at the event. Task-only expressions marked accumulateDemand are sampled
// on demand by the backend.
inline constexpr std::string_view kAccumulateAttr = "accumulate";
inline constexpr std::string_view kAccumulateClearAttr = "accumulateClear";
inline constexpr std::string_view kAccumulateDemandAttr = "accumulateDemand";

std::vector<AccumulateSink> findAccumulateSinks(const core::Graph &graph,
                                                const AccumulateSinkOptions &options,
                                                AccumulateSinkStats *stats = nullptr);

class AccumulateSinkPass final : public core::Pass
{
public:
    AccumulateSinkPass();
    explicit AccumulateSinkPass(AccumulateSinkOptions options);
    core::PassResult run() override;

private:
    AccumulateSinkOptions options_;
};

} // namespace wolvrix::lib::transform

#endif
