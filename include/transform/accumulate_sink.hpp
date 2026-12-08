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
        enum class Mode
        {
            Audit,
            Drop,
            Bank
        };

        Mode mode = Mode::Audit;
        std::size_t maxConeOps = 256;
        std::size_t maxLeaves = 8;
        std::string reportPath;
        std::string path;
    };

    // One leaf of the next-value mux tree. `path` lists the mux selects from
    // the root, each with the value it must have to reach this leaf.
    struct AccumulateSinkLeaf
    {
        enum class Kind
        {
            Add,
            Hold,
            Constant
        };

        Kind kind = Kind::Hold;
        std::vector<std::pair<wolvrix::lib::grh::ValueId, bool>> path;
        wolvrix::lib::grh::ValueId constant;
    };

    // A register whose next value is a mux tree with exactly one
    // `self + increment` leaf and otherwise constant or hold leaves, and whose
    // value reaches only that update and system tasks.
    struct AccumulateSink
    {
        std::string regSymbol;
        int32_t width = 0;
        wolvrix::lib::grh::OperationId regOp;
        wolvrix::lib::grh::OperationId writeOp;
        wolvrix::lib::grh::OperationId addOp;
        std::vector<wolvrix::lib::grh::OperationId> readOps;
        wolvrix::lib::grh::ValueId updateCond;
        wolvrix::lib::grh::ValueId increment;
        std::vector<AccumulateSinkLeaf> leaves;
        std::vector<wolvrix::lib::grh::OperationId> observers;
        std::vector<wolvrix::lib::grh::OperationId> coneOps;
        // Set when the value also decides whether some task runs. Such a
        // register is reported but never rewritten.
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
        // Registers that only reach their own update and system tasks but are
        // not accumulators; they are left untouched.
        std::size_t otherSinks = 0;
        // Next-value shapes of those registers, most frequent first.
        std::vector<std::pair<std::string, std::size_t>> otherShapes;
        std::vector<std::string> otherExamples;
    };

    // Attributes written by bank mode. An accumulate write port keeps the
    // register write operand layout with a different meaning:
    //   operand 0: clear condition, operand 1: increment, operand 2: mask.
    // At its event the register becomes `clear ? constant : register + increment`
    // and no reader is notified. `kAccumulateClearAttr` holds the constant.
    // Operations marked `kAccumulateDemandAttr` are only read by system tasks
    // and must be evaluated where a task uses them.
    inline constexpr std::string_view kAccumulateAttr = "accumulate";
    inline constexpr std::string_view kAccumulateClearAttr = "accumulateClear";
    inline constexpr std::string_view kAccumulateDemandAttr = "accumulateDemand";

    std::vector<AccumulateSink> findAccumulateSinks(const wolvrix::lib::grh::Graph &graph,
                                                    const AccumulateSinkOptions &options,
                                                    AccumulateSinkStats *stats = nullptr);

    class AccumulateSinkPass : public Pass
    {
    public:
        AccumulateSinkPass();
        explicit AccumulateSinkPass(AccumulateSinkOptions options);

        PassResult run() override;

    private:
        AccumulateSinkOptions options_;
    };

} // namespace wolvrix::lib::transform

#endif // WOLVRIX_TRANSFORM_ACCUMULATE_SINK_HPP
