#ifndef WOLVRIX_FIRRTL_TEST_FIXTURE_HPP
#define WOLVRIX_FIRRTL_TEST_FIXTURE_HPP

#include "node_test_fixture.hpp"
#include "dialect/grh/ops.hpp"
#include "ingest/firrtl.hpp"
#include "ingest/firrtl_syntax.hpp"
#include "transform/pass_factory.hpp"
#include "transform/simplify.hpp"

#include <bit>
#include <fstream>
#include <map>

namespace firrtl_test {
using namespace node_test;
namespace ingest = wolvrix::lib::ingest;

inline void pass(::wolvrix::lib::core::Design& design, ::wolvrix::lib::core::SessionStore& session, std::string_view name,
                 std::initializer_list<std::string_view> arguments = {}) {
    ::wolvrix::lib::core::PassManagerOptions options; options.session = &session;
    ::wolvrix::lib::core::PassManager manager(options); std::string error;
    auto implementation = tx::makePass(name, std::span(arguments.begin(), arguments.size()), error); require(bool(implementation), error);
    manager.addPass(std::move(implementation)); manager.addPass(std::make_unique<tx::GrhVerifyPass>());
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    if (!manager.run(design, diagnostics).success) {
        std::string text; for (const auto& entry : diagnostics.messages()) text += entry.message + '\n';
        throw std::runtime_error(std::string(name) + ": " + text);
    }
}

inline std::filesystem::path artifact(std::string_view name) {
    auto path = std::filesystem::path(WOLVRIX_FIRRTL_TEST_ARTIFACT_DIR) / name;
    std::filesystem::create_directories(path); return path;
}
inline ingest::IngestResult read(const std::filesystem::path& path, bool annotations = true,
                                ingest::FirrtlInvalidPolicy policy = ingest::FirrtlInvalidPolicy::Zero) {
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::Firrtl, path, "fixture"});
    request.firrtl.nodeAnnotations = annotations; request.firrtl.invalidPolicy = policy;
    return ingest::readSources(request);
}
inline std::string diagnostics(const ingest::IngestResult& result) {
    std::string text;
    for (const auto& entry : result.diagnostics) text += entry.context + ": " + entry.message + '\n';
    return text;
}
inline ::wolvrix::lib::core::Design design(const std::filesystem::path& path, bool annotations = true) {
    auto result = read(path, annotations);
    require(result.success(), diagnostics(result)); return std::move(*result.design);
}
inline ingest::IngestResult text(std::string_view name, std::string_view body,
                                ingest::FirrtlInvalidPolicy policy = ingest::FirrtlInvalidPolicy::Zero,
                                bool annotations = true) {
    const auto path = artifact("firrtl-fixtures") / (std::string(name) + ".fir");
    std::ofstream(path) << "FIRRTL version 6.0.0\ncircuit top :\n  public module top :\n" << body;
    return read(path, annotations, policy);
}
// Execution/optimization tests explicitly opt out until later passes implement
// the F28 Node lifecycle. Semantic coverage is exercised with annotations on.
inline ingest::IngestResult unannotatedText(std::string_view name, std::string_view body,
                                ingest::FirrtlInvalidPolicy policy = ingest::FirrtlInvalidPolicy::Zero) {
    return text(name, body, policy, false);
}
inline void error(std::string_view name, std::string_view body, std::string_view message, uint64_t line = 0) {
    auto result = text(name, body);
    require(!result.success() && !result.design, "invalid FIRRTL returned a partial design");
    const auto found = std::find_if(result.diagnostics.begin(), result.diagnostics.end(), [&](const auto& entry) { return entry.message.find(message) != std::string::npos; });
    require(found != result.diagnostics.end(), std::string(message) + ": " + diagnostics(result));
    require(found->location && found->location->line && found->location->column && !found->location->sourceLine.empty(), "unlocated semantic error");
    if (line) require(found->location->line == line, "semantic diagnostic has wrong line");
    result.sourceOwners.clear();
    require(!found->location->sourceLine.empty(), "diagnostic snippet borrowed source storage");
}

// A small independent bit-vector interpreter for ordinary GRH, used against
// mathematical FIRRTL expectations. Shaped values are packed low-element first.
class Oracle {
public:
    explicit Oracle(const ::wolvrix::lib::core::Graph& graph) : graph_(graph) {}
    uint64_t output(std::string_view name, const std::map<std::string, uint64_t>& inputs) {
        inputs_ = &inputs; cache_.clear(); return eval(graph_.outputPortValue(name));
    }
    static uint64_t mask(int width) { return width >= 64 ? ~uint64_t{0} : (uint64_t{1} << width) - 1; }
private:
    const ::wolvrix::lib::core::Graph& graph_;
    const std::map<std::string, uint64_t>* inputs_ = nullptr;
    std::unordered_map<::wolvrix::lib::core::ValueId, uint64_t, ::wolvrix::lib::core::ValueIdHash> cache_;
    int64_t signedValue(::wolvrix::lib::core::ValueId id, uint64_t value) const {
        const auto width = graph_.valueWidth(id);
        if (graph_.valueSigned(id) && width < 64 && (value & (uint64_t{1} << (width - 1)))) value |= ~mask(width);
        return static_cast<int64_t>(value);
    }
    uint64_t eval(::wolvrix::lib::core::ValueId id) {
        require(bool(id), "oracle missing output"); require(graph_.valueWidth(id) <= 64, "oracle fixture exceeds 64 bits");
        if (const auto found = cache_.find(id); found != cache_.end()) return found->second;
        if (graph_.valueIsInput(id)) return cache_[id] = inputs_->at(std::string(graph_.symbolText(graph_.valueSymbol(id)))) & mask(graph_.valueWidth(id));
        const auto op = graph_.valueDef(id); require(bool(op), "oracle encountered undriven value");
        const auto args = graph_.opOperands(op); const auto kind = graph_.opKind(op);
        uint64_t result = 0;
        if (kind == ::wolvrix::lib::dialect::grh::op::constant) {
            const auto attrs = graph_.getOperation(op).attr("constValue");
            auto bits = std::get<std::string>(*attrs); const auto quote = bits.find('\'');
            if (quote == std::string::npos) result = std::stoull(bits);
            else {
                auto at = quote + 1; if (bits[at] == 's') ++at;
                const char radix = bits[at++];
                if (bits[at] != 'x' && bits[at] != 'z') result = std::stoull(bits.substr(at), nullptr, radix == 'b' ? 2 : radix == 'h' ? 16 : 10);
            }
        } else if (kind == ::wolvrix::lib::dialect::grh::op::mux) result = eval(args[eval(args[0]) ? 1 : 2]);
        else if (kind == ::wolvrix::lib::dialect::grh::op::combArrayUpdate) {
            result = eval(args[0]);
            const auto shape = graph_.valueShape(args[0]);
            const auto counts = std::get<std::vector<int64_t>>(*graph_.getOperation(op).attr("indexCounts"));
            const auto elementWidth = graph_.valueLogicalType(args[0]).leafWidth();
            const auto elements = graph_.valueWidth(args[0]) / elementWidth;
            std::size_t operand = 1;
            for (const auto rank : counts) {
                const auto data = operand + static_cast<std::size_t>(rank) + 1;
                if (eval(args[operand])) {
                    const auto payload = eval(args[data]);
                    int64_t suffixElements = elements;
                    for (int64_t axis = 0; axis < rank; ++axis) suffixElements /= shape[axis];
                    for (int64_t target = 0; target < elements; ++target) {
                        bool matches = true;
                        int64_t stride = elements;
                        for (int64_t axis = 0; axis < rank; ++axis) {
                            stride /= shape[axis];
                            const auto coordinate = static_cast<uint64_t>((target / stride) % shape[axis]);
                            matches = matches && eval(args[operand + 1 + axis]) == coordinate;
                        }
                        if (!matches) continue;
                        const auto targetBit = target * elementWidth;
                        const auto sourceBit = (target % suffixElements) * elementWidth;
                        const auto bits = mask(elementWidth);
                        result = (result & ~(bits << targetBit)) |
                            (((payload >> sourceBit) & bits) << targetBit);
                    }
                }
                operand = data + 1;
            }
        }
        else if (kind == ::wolvrix::lib::dialect::grh::op::concat || kind == ::wolvrix::lib::dialect::grh::op::arrayCreate) {
            unsigned offset = 0;
            for (std::size_t i = 0; i < args.size(); ++i) {
                const auto arg = kind == ::wolvrix::lib::dialect::grh::op::concat ? args[args.size() - 1 - i] : args[i];
                if (offset < 64) result |= eval(arg) << offset;
                offset += graph_.valueWidth(arg);
            }
        } else {
            const auto a = eval(args[0]), b = args.size() > 1 ? eval(args[1]) : 0;
            const auto sa = signedValue(args[0], a), sb = args.size() > 1 ? signedValue(args[1], b) : 0;
            const bool sign = graph_.valueSigned(args[0]);
            switch (kind) {
            case ::wolvrix::lib::dialect::grh::op::assign: result = a; break;
            case ::wolvrix::lib::dialect::grh::op::add: result = a + b; break;
            case ::wolvrix::lib::dialect::grh::op::sub: result = a - b; break;
            case ::wolvrix::lib::dialect::grh::op::mul: result = sign ? static_cast<uint64_t>(sa * sb) : a * b; break;
            case ::wolvrix::lib::dialect::grh::op::div: result = b ? (sign ? static_cast<uint64_t>(sa / sb) : a / b) : 0; break;
            case ::wolvrix::lib::dialect::grh::op::mod: result = b ? (sign ? static_cast<uint64_t>(sa % sb) : a % b) : 0; break;
            case ::wolvrix::lib::dialect::grh::op::eq: result = a == b; break;
            case ::wolvrix::lib::dialect::grh::op::ne: result = a != b; break;
            case ::wolvrix::lib::dialect::grh::op::lt: result = sign ? sa < sb : a < b; break;
            case ::wolvrix::lib::dialect::grh::op::le: result = sign ? sa <= sb : a <= b; break;
            case ::wolvrix::lib::dialect::grh::op::gt: result = sign ? sa > sb : a > b; break;
            case ::wolvrix::lib::dialect::grh::op::ge: result = sign ? sa >= sb : a >= b; break;
            case ::wolvrix::lib::dialect::grh::op::bitAnd: result = a & b; break;
            case ::wolvrix::lib::dialect::grh::op::bitOr: result = a | b; break;
            case ::wolvrix::lib::dialect::grh::op::bitXor: result = a ^ b; break;
            case ::wolvrix::lib::dialect::grh::op::bitNot: result = ~a; break;
            case ::wolvrix::lib::dialect::grh::op::logicNot: result = !a; break;
            case ::wolvrix::lib::dialect::grh::op::logicAnd: result = a && b; break;
            case ::wolvrix::lib::dialect::grh::op::logicOr: result = a || b; break;
            case ::wolvrix::lib::dialect::grh::op::shl: result = b >= 64 ? 0 : a << b; break;
            case ::wolvrix::lib::dialect::grh::op::lShr: result = b >= 64 ? 0 : a >> b; break;
            case ::wolvrix::lib::dialect::grh::op::aShr: result = static_cast<uint64_t>(sa >> std::min<uint64_t>(b, 63)); break;
            case ::wolvrix::lib::dialect::grh::op::reduceAnd: result = a == mask(graph_.valueWidth(args[0])); break;
            case ::wolvrix::lib::dialect::grh::op::reduceOr: result = a != 0; break;
            case ::wolvrix::lib::dialect::grh::op::reduceXor: result = std::popcount(a) & 1; break;
            case ::wolvrix::lib::dialect::grh::op::sliceStatic: result = a >> std::get<int64_t>(*graph_.getOperation(op).attr("sliceStart")); break;
            case ::wolvrix::lib::dialect::grh::op::sliceArray: {
                uint64_t offset = 0, stride = graph_.valueWidth(args[0]);
                for (std::size_t i = 1; i < args.size(); ++i) { stride /= graph_.valueShape(args[0])[i - 1]; offset += eval(args[i]) * stride; }
                result = offset >= 64 ? 0 : a >> offset; break;
            }
            case ::wolvrix::lib::dialect::grh::op::replicate: {
                const auto repeat = std::get<int64_t>(*graph_.getOperation(op).attr("rep"));
                for (int64_t i = 0; i < repeat; ++i) result |= a << (i * graph_.valueWidth(args[0])); break;
            }
            default: throw std::runtime_error("oracle unsupported " + std::string(::wolvrix::lib::core::toString(kind)));
            }
        }
        return cache_[id] = result & mask(graph_.valueWidth(id));
    }
};
}
#endif
