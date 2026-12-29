#include "runtime.hpp"
#include "slang/syntax/AllSyntax.h"
#include "slang/text/Json.h"
#include <filesystem>

namespace wolvrix::svvm::runtime {

void Runtime::reportCoverage(bool writeFile) {
    JsonWriter json;
    json.startArray();
    uint64_t instance = 0;
    for (auto& group : groups) {
        ++instance;
        auto label = group.type->name;
        if (label.empty() && group.type->getSyntax())
            label = group.type->getSyntax()->as<syntax::CovergroupDeclarationSyntax>().name.valueText();
        for (auto& member : group.type->getBody().members()) {
            auto it = group.hits.find(&member);
            if (it == group.hits.end()) continue;
            std::string name(member.name);
            if (name.empty() && member.kind == SymbolKind::CoverCross) {
                name = "cross";
                for (auto* point : member.as<CoverCrossSymbol>().targets)
                    name += "_" + std::string(point->name);
            }
            if (name.empty()) name = site(member.location);
            std::cout << "[svvm] coverage " << label << "." << name << " samples=" << group.samples << " hits=";
            bool first = true;
            for (auto count : it->second) {
                if (!first) std::cout << ",";
                first = false;
                std::cout << count;
            }
            std::cout << '\n';
            if (!writeFile) continue;
            json.startObject();
            json.writeProperty("group");
            json.writeValue(label);
            json.writeProperty("instance");
            json.writeValue(instance);
            json.writeProperty("point");
            json.writeValue(name);
            if (auto* point = member.as_if<CoverpointSymbol>(); point && group.partitions.at(point).empty()) {
                json.writeProperty("bin_names");
                json.startArray();
                for (auto& bin : point->membersOfType<CoverageBinSymbol>())
                    if (bin.binsKind == CoverageBinSymbol::Bins) json.writeValue(bin.name);
                json.endArray();
            }
            json.writeProperty("samples");
            json.writeValue(group.samples);
            json.writeProperty("hits");
            json.startArray();
            for (auto count : it->second) json.writeValue(count);
            json.endArray();
            json.endObject();
        }
    }
    if (!writeFile) return;
    json.endArray();
    auto path = std::filesystem::path(debugDir) / "functional-coverage.json";
    std::ofstream stream(path);
    stream << json.view() << '\n';
    stream.close();
    if (!stream) throw std::runtime_error("cannot write " + path.string());
}

V Runtime::constructCoverage(const E& expr, Env frame) {
    auto& type = expr.type->getCanonicalType().as<CovergroupType>();
    auto& body = type.getBody();
    if (type.getCoverageEvent()) fail(type.location, "expected an explicit-sample covergroup");
    for (auto& option : body.options)
        if (option.isTypeOption() || option.getName() != "per_instance")
            fail(type.location, "unsupported covergroup option");
    auto& group = groups.emplace_back();
    group.type = &type;
    group.env = std::make_shared<Frame>();
    group.env->self = frame->self;
    group.env->outer = frame;
    auto args = expr.as<NewCovergroupExpression>().arguments;
    size_t index = 0;
    for (auto* formal : type.getArguments()) {
        if (formal->direction != ArgumentDirection::In || index >= args.size())
            fail(formal->location, "expected input covergroup argument");
        group.env->slots[formal] = eval(*args[index++], frame);
    }
    for (auto& point : body.membersOfType<CoverpointSymbol>()) {
        auto& counts = group.hits[&point];
        int64_t autoBins = 64;
        for (auto& option : point.options) {
            auto* assign = option.getExpression().as_if<AssignmentExpression>();
            if (!assign || option.isTypeOption()) fail(point.location, "unsupported coverpoint option");
            auto n = integer(eval(assign->right(), group.env));
            if (option.getName() == "auto_bin_max" && n > 0) autoBins = n;
            else if (option.getName() == "weight" && n >= 0) group.weights[&point] = n;
            else fail(point.location, "unsupported coverpoint option " + std::string(option.getName()));
        }
        auto& partitions = group.partitions[&point];
        auto split = [&](int64_t lo, int64_t hi, int64_t count) {
            if (lo > hi || count <= 0 || count > 1000000)
                fail(point.location, "invalid coverage partition");
            auto size = hi - lo + 1;
            count = std::min(count, size);
            auto step = size / count;
            for (int64_t i = 0; i < count; ++i)
                partitions.push_back({lo + i * step, i == count - 1 ? hi : lo + (i + 1) * step - 1});
        };
        auto& data = *point.getCoverageExpr().unwrapImplicitConversions().type;
        size_t explicitBins = 0;
        for (auto& bin : point.membersOfType<CoverageBinSymbol>()) {
            ++explicitBins;
            if (bin.isDefault || bin.isWildcard || bin.getWithExpr() || bin.getSetCoverageExpr() ||
                !bin.getTransList().empty())
                fail(bin.location, "unsupported bin specification");
            if (bin.isArray) {
                auto* n = bin.getNumberOfBinsExpr();
                if (bin.binsKind != CoverageBinSymbol::Bins || bin.getIffExpr() ||
                    bin.getValues().size() != 1 || bin.getValues()[0]->kind != K::ValueRange ||
                    data.getBitWidth() > 32)
                    fail(bin.location, "expected a bin array over one integral range");
                auto& r = bin.getValues()[0]->as<ValueRangeExpression>();
                auto lo = integer(eval(r.left(), group.env));
                auto hi = integer(eval(r.right(), group.env));
                split(lo, hi, n ? integer(eval(*n, group.env)) : hi - lo + 1);
            } else if (bin.binsKind == CoverageBinSymbol::Bins)
                counts.push_back(0);
        }
        if (!explicitBins) {
            if (!data.isIntegral() || data.getBitWidth() > 32)
                fail(point.location, "expected an integral automatic coverpoint up to 32 bits");
            if (data.isEnum()) {
                auto& enumeration = data.getCanonicalType().as<EnumType>();
                for (auto& item : enumeration.membersOfType<EnumValueSymbol>()) {
                    auto v = integer(item.getValue());
                    partitions.push_back({v, v});
                }
            } else {
                int64_t size = int64_t(1) << data.getBitWidth();
                int64_t lo = data.isSigned() ? -size / 2 : 0;
                split(lo, lo + size - 1, autoBins);
            }
        } else if (!partitions.empty() && explicitBins != 1)
            fail(point.location, "mixed bin arrays are unsupported");
        if (!partitions.empty()) counts.resize(partitions.size());
        if (counts.empty()) fail(point.location, "empty coverage point");
    }
    for (auto& cross : body.membersOfType<CoverCrossSymbol>()) {
        if (!cross.options.empty()) fail(cross.location, "cross options");
        for (auto& scope : cross.membersOfType<CoverCrossBodySymbol>())
            for (auto& bin : scope.membersOfType<CoverageBinSymbol>())
                fail(bin.location, "explicit cross selection");
        size_t size = 1;
        for (auto* point : cross.targets) {
            auto n = group.hits.at(point).size();
            if (n > 1000000 / size) fail(cross.location, "cross size exceeds limit");
            size *= n;
        }
        group.hits[&cross].resize(size);
    }
    return id(groups.size());
}

V Runtime::coverageCall(const CallExpression& call, Env frame) {
    auto loc = call.sourceRange.start();
    if (!call.thisClass()) fail(loc, "expected covergroup instance");
    auto& parent = std::get<0>(call.subroutine)->getParentScope()->asSymbol();
    auto* target = call.thisClass();
    const bool specific = parent.kind != SymbolKind::CovergroupBody;
    if (specific && target->kind == K::MemberAccess) target = &target->as<MemberAccessExpression>().value();
    auto index = integer(eval(*target, frame));
    if (!index) fail(loc, "null covergroup");
    auto& group = groups.at(index - 1);
    auto& body = group.type->getBody();
    auto name = call.getSubroutineName();
    auto args = call.arguments();
    if (name == "start" || name == "stop") {
        group.enabled = name == "start";
        return {};
    }
    if (name == "get_inst_coverage" || name == "get_coverage") {
        size_t covered = 0, total = 0;
        double sum = 0;
        double totalWeight = 0;
        for (auto& candidate : groups) {
            if (candidate.type != group.type || (name == "get_inst_coverage" && &candidate != &group))
                continue;
            for (auto& [item, counts] : candidate.hits) {
                if (specific && item != &parent) continue;
                auto weight = specific || !candidate.weights.contains(item) ? 1 : candidate.weights.at(item);
                totalWeight += weight;
                auto n = std::ranges::count_if(counts, [](auto count) { return count > 0; });
                covered += n;
                total += counts.size();
                sum += 100.0 * weight * n / counts.size();
            }
        }
        for (size_t i = 0; i < args.size(); ++i)
            if (auto* out = ref(*args[i], frame)) *out = num(i ? total : covered);
        return real_t(totalWeight ? sum / totalWeight : 0.0);
    }
    if (name != "sample") fail(loc, "unsupported covergroup method " + std::string(name));
    auto sample = group.env;
    if (!args.empty()) {
        sample = std::make_shared<Frame>();
        sample->self = group.env->self;
        sample->outer = group.env;
        // Expressions refer to the group formals, not the clones on the sample method.
        size_t i = 0;
        for (auto& formal : group.type->membersOfType<FormalArgumentSymbol>()) {
            if (!formal.flags.has(VariableFlags::CoverageSampleFormal)) continue;
            if (formal.direction != ArgumentDirection::In || i >= args.size())
                fail(formal.location, "expected input covergroup sample argument");
            sample->slots[&formal] = eval(*args[i++], frame);
        }
        if (i != args.size()) fail(loc, "covergroup sample argument count mismatch");
    }
    if (!group.enabled) return {};
    ++group.samples;
    auto enabled = [&](const E* guard) { return !guard || eval(*guard, sample).isTrue(); };
    std::unordered_map<const Symbol*, std::vector<size_t>> matched;
    for (auto& point : body.membersOfType<CoverpointSymbol>()) {
        if (!enabled(point.getIffExpr())) continue;
        auto value = eval(point.getCoverageExpr(), sample);
        auto& hits = matched[&point];
        auto& partitions = group.partitions.at(&point);
        if (!partitions.empty()) {
            if (!value.hasUnknown()) {
                auto n = integer(value);
                for (size_t i = 0; i < partitions.size(); ++i) {
                    auto [lo, hi] = partitions[i];
                    if (n >= lo && n <= hi) {
                        hits.push_back(i);
                        ++group.hits.at(&point).at(i);
                        break;
                    }
                }
            }
            continue;
        }
        size_t i = 0;
        bool ignored = false;
        for (auto& bin : point.membersOfType<CoverageBinSymbol>()) {
            auto pos = i;
            if (bin.binsKind == CoverageBinSymbol::Bins) ++i;
            if (!enabled(bin.getIffExpr())) continue;
            for (auto* choice : bin.getValues()) {
                if (!inside(value, *choice, sample)) continue;
                if (bin.binsKind == CoverageBinSymbol::IllegalBins)
                    fail(bin.location, "illegal coverage bin " + std::string(bin.name));
                if (bin.binsKind == CoverageBinSymbol::IgnoreBins)
                    ignored = true;
                else
                    hits.push_back(pos);
                break;
            }
        }
        if (ignored) hits.clear();
        for (auto pos : hits)
            ++group.hits.at(&point).at(pos);
    }
    for (auto& cross : body.membersOfType<CoverCrossSymbol>()) {
        if (!enabled(cross.getIffExpr())) continue;
        std::vector<size_t> indices{0};
        for (auto* point : cross.targets) {
            std::vector<size_t> next;
            for (auto base : indices)
                for (auto pos : matched[point])
                    next.push_back(base * group.hits.at(point).size() + pos);
            indices.swap(next);
        }
        for (auto pos : indices)
            ++group.hits.at(&cross).at(pos);
    }
    return {};
}

} // namespace wolvrix::svvm::runtime
