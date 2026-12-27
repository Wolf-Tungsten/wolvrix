#ifndef WOLVRIX_TRANSFORM_GRHSIM_SIMPLIFY_EQUIVALENCE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_SIMPLIFY_EQUIVALENCE_HPP

#include "core/wolvrix.hpp"
#include "slang/numeric/SVInt.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

namespace wolvrix::lib::transform::simplify {

enum class ProofKind : uint8_t {
    BooleanIdentity,
    BitOrigin,
    UnsignedExtension,
    PrefixModulo,
    RangeReduction,
    PriorityMask,
    ExclusiveDecode,
    PrioritySelect,
    GuardedCone,
    PredicateRectangle,
    UnsignedInterval,
    NonzeroSupport,
    HoldGuard,
    Differential
};

enum class ProofStatus : uint8_t {
    Proven,
    Rejected,
    Unsupported
};

struct ProofResult {
    ProofStatus status = ProofStatus::Unsupported;
    std::string reason;

    [[nodiscard]] bool proven() const noexcept { return status == ProofStatus::Proven; }
    [[nodiscard]] bool rejected() const noexcept { return status == ProofStatus::Rejected; }
};

struct BitOrigin {
    enum class Kind : uint8_t {
        Source,
        ConstantZero,
        ConstantOne
    };

    Kind kind = Kind::ConstantZero;
    core::ValueId source{};
    uint32_t sourceBit = 0;

    bool operator==(const BitOrigin&) const = default;
};

struct BitOriginLimits {
    int32_t maxWidth = 4096;
    uint32_t maxDepth = 64;
    std::size_t maxFields = 64;
};

// Lightweight immutable expression DAG representing a planned replacement
// before mutating the graph. Node indices refer to earlier entries in `nodes`.
struct ExprNode {
    enum class Kind : uint8_t {
        Leaf,
        Constant,
        Assign,
        ZeroExtend,
        SliceStatic,
        Concat,
        BitNot,
        LogicNot,
        BitAnd,
        BitOr,
        BitXor,
        BitXnor,
        Eq,
        Ne,
        Mux
    };

    Kind kind = Kind::Leaf;
    core::ValueId leaf{};
    slang::SVInt constant{1, 0, false};
    int32_t width = 1;
    bool isSigned = false;
    int64_t sliceStart = 0;
    std::vector<std::size_t> operands;
};

struct ReplacementExpr {
    std::vector<ExprNode> nodes;
    std::size_t root = 0;

    std::size_t addLeaf(core::ValueId value, int32_t width, bool isSigned = false);
    std::size_t addConstant(slang::SVInt value);
    std::size_t addUnary(ExprNode::Kind kind, std::size_t operand, int32_t width, bool isSigned = false);
    std::size_t addBinary(ExprNode::Kind kind, std::size_t lhs, std::size_t rhs, int32_t width, bool isSigned = false);
    std::size_t addMux(std::size_t cond, std::size_t onTrue, std::size_t onFalse, int32_t width, bool isSigned = false);
    std::size_t addSlice(std::size_t operand, int64_t start, int32_t width, bool isSigned = false);
    std::size_t addConcat(std::vector<std::size_t> operands, int32_t width, bool isSigned = false);
    std::size_t addZeroExtend(std::size_t operand, int32_t width);
};

// Independent bit-origin extractor for two-state scalar assembly graphs
// (concat, sliceStatic, equal-width assign, grhsim.zeroExtend, constant).
ProofResult extractBitOrigins(
    const core::Graph& graph,
    core::ValueId value,
    std::vector<BitOrigin>& out,
    const std::unordered_set<core::ValueId, core::ValueIdHash>* stopAt = nullptr,
    BitOriginLimits limits = {});

// Extract bit origins for an immutable ReplacementExpr (resolving leaves against
// `graph` when `expandLeaves` is true, or stopping at leaves when false).
ProofResult extractExprBitOrigins(
    const core::Graph& graph,
    const ReplacementExpr& expr,
    std::vector<BitOrigin>& out,
    bool expandLeaves = true,
    const std::unordered_set<core::ValueId, core::ValueIdHash>* stopAt = nullptr,
    BitOriginLimits limits = {});

// Proves bit-for-bit origin identity between an existing value and a planned
// replacement expression.
ProofResult verifyBitOriginPlan(
    const core::Graph& graph,
    core::ValueId originalRoot,
    const ReplacementExpr& replacement,
    BitOriginLimits limits = {});

// Proves bit-for-bit origin identity between two existing values in `graph`.
ProofResult verifyBitOriginEquivalence(
    const core::Graph& graph,
    core::ValueId lhs,
    core::ValueId rhs,
    BitOriginLimits limits = {});

// Independent Boolean & bit-vector cone verifier:
// - Exhaustive truth-table evaluation for cones with <= maxInputBits total leaf bits.
// - Width-parametric bit-lane proof for pure bitwise vector identities up to 4096 bits.
ProofResult verifyBooleanConeEquivalence(
    const core::Graph& graph,
    core::ValueId originalRoot,
    const ReplacementExpr& replacement,
    uint32_t maxInputBits = 12);

// Proves that under `condition == condValue`, `originalRoot` evaluates identically
// to `replacementValue` across all truth-table assignments where `condition == condValue`.
ProofResult verifyControlFactEquivalence(
    const core::Graph& graph,
    core::ValueId originalRoot,
    core::ValueId condition,
    bool condValue,
    core::ValueId replacementValue,
    uint32_t maxInputBits = 12);

// Independent certificate checker for 1-bit register array range-OR reductions.
// Verifies exact contiguous coverage [first, first + count) over one 1D two-state
// unsigned 1-bit registerDecl with zero gaps.
struct RangeReductionCertificate {
    core::ValueId root{};
    core::OperationId stateDecl{};
    uint32_t first = 0;
    uint32_t count = 0;
};

ProofResult verifyRangeReductionCertificate(
    const core::Graph& graph,
    const RangeReductionCertificate& cert);

// Independent certificate checker for mutually exclusive equality decode rows.
struct ExclusiveDecodeCertificate {
    core::ValueId selector{};
    std::vector<core::OperationId> comparisons;
};

ProofResult verifyExclusiveDecodeCertificate(
    const core::Graph& graph,
    const ExclusiveDecodeCertificate& cert);

// Independent certificate checker for table-free bipartite decoder rectangle
// factorization: F = OR_S [ (OR_{p in C_S} p) & (OR_{q in S} q) ] | OR residuals.
struct PredicateRectangleClass {
    std::vector<core::ValueId> predicates;
    std::vector<std::vector<core::ValueId>> qualifiers; // each inner vec is a sorted product of 1-bit atoms
};

struct PredicateRectangleCertificate {
    core::ValueId originalRoot{};
    std::vector<PredicateRectangleClass> classes;
    std::vector<core::ValueId> residuals;
};

ProofResult verifyPredicateRectangleCertificate(
    const core::Graph& graph,
    const PredicateRectangleCertificate& cert);

// Independent certificate checker for typed unsigned interval simplification:
// (x >= lower) & (x < upper)  <==>  (x == lower) when upper == lower + 1,
// or ((x - lower) < (upper - lower)) mod 2^w for 0 <= lower < upper < 2^w.
struct UnsignedIntervalCertificate {
    core::OperationId andOp{};
    core::ValueId input{};
    slang::SVInt lower{1, 0, false};
    slang::SVInt upper{1, 0, false};
    int32_t width = 0;
    bool unitWidth = false;
};

ProofResult verifyUnsignedIntervalCertificate(
    const core::Graph& graph,
    const UnsignedIntervalCertificate& cert);

// Conservative two-state nonzero support prover: returns Proven iff `value`
// can NEVER evaluate to 0 across all two-state assignments.
ProofResult proveMustBeNonzero(
    const core::Graph& graph,
    core::ValueId value,
    uint32_t maxDepth = 8);

// Independent fail-closed certificate checker for P8B.3 sparse-transition hold
// tightening on a single unmasked scalar registerWritePort:
// - H1 (deltaOpKind == op::mux): mux chain falling through to round-start stateRead.
// - H2/H3 (deltaOpKind in {add, sub, bitOr, bitXor}): mux chain falling through
//   to (stateRead op delta) where deltaActive == (deltaActiveInvert ? 1 : 0) => delta == 0.
struct HoldCertificate {
    core::OperationId writer{};
    core::ValueId stateRead{};
    core::ValueId data{};
    core::ValueId delta{};
    core::OperationKind deltaOpKind{};
    std::vector<core::ValueId> overrides;
    std::vector<bool> overrideInvert;
    core::ValueId deltaActive{};
    bool deltaActiveInvert = false;
};

ProofResult verifyHoldCertificate(
    const core::Graph& graph,
    const HoldCertificate& cert,
    const std::unordered_map<std::string, uint32_t>* writerCountByReg = nullptr);

// Differential combinational equivalence checker between two graphs sharing
// input and output port names. Uses exhaustive simulation when total input
// bits <= exhaustiveMaxBits, otherwise deterministic edge-case + seeded random
// SVInt simulation.
ProofResult verifyDifferentialEquivalence(
    const core::Graph& before,
    const core::Graph& after,
    uint32_t randomVectors = 256,
    uint64_t seed = 0x5EED123456789ABCULL,
    uint32_t exhaustiveMaxBits = 12);

} // namespace wolvrix::lib::transform::simplify

#endif
