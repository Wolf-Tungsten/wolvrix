#include "shared-rows.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <set>

namespace wolvrix::lib::transform::emit::skeleton_detail {
namespace {

using std::string;
using std::string_view;
using std::to_string;

// shareBodies emits a literal, a biased column or a constant displacement
// from another column. It has already proved the displacement for every row.
struct Index {
    static constexpr auto literal = string_view::npos;
    std::size_t column = literal;
    std::int64_t offset = 0;
    string_view spelling;

    bool parse(ByteLine& in)
    {
        const auto start = in.rest;
        std::size_t value = 0;
        bool subtract = false;
        if (in.take("static_cast<std::size_t>(p.f")) {
            if (!in.number(column) || column == literal) return false;
            if (in.take(" + ")) {
                if (!in.number(value) || !in.take("ULL)")) return false;
            } else {
                if (!in.take(")")) return false;
                subtract = in.take(" - ");
                if ((subtract || in.take(" + ")) && (!in.number(value) || !in.take("U"))) return false;
            }
        } else if (!in.number(value)) return false;
        if (value > INT32_MAX) return false;
        offset = static_cast<std::int64_t>(value);
        if (subtract) offset = -offset;
        spelling = start.substr(0, start.size() - in.rest.size());
        return in.take("]");
    }
};

// Return the size of the contiguous byte dimension. Nested arrays have a
// bank index before this dimension. Reject wider elements and other layouts.
std::size_t byteCount(const Skeleton& model, string_view pool, std::size_t* bankCount = nullptr)
{
    const auto suffix = "> " + string(pool) + "{};";
    for (string_view member : model.privateMembers) {
        if (!member.ends_with(suffix)) continue;
        ByteLine in{member};
        std::size_t bytes;
        if (bankCount && !in.take("std::array<")) continue;
        if (!in.take("std::array<std::uint8_t, ") || !in.number(bytes)) continue;
        if (bankCount && (!in.take(">, ") || !in.number(*bankCount) || !*bankCount)) continue;
        if (in.rest == suffix) return bytes;
    }
    return 0;
}

struct Span {
    Index first;
    std::size_t length;
};

constexpr std::size_t maxMemoSpans = 16;
constexpr std::size_t minMemoInputs = 512;

struct InputColumn {
    std::size_t column;
    std::map<std::int64_t, Index> items;
};

bool scalarType(ByteLine& in)
{
    return in.take("std::uint8_t") || in.take("std::uint16_t") ||
           in.take("std::uint32_t") || in.take("std::uint64_t");
}

// Only a straight-line sublanguage of generated two-state expressions is
// eligible. In particular, parameters may select bytes, never alter the
// expression. The group can then reuse a result across parameter rows.
struct Calculation {
    string_view pool;
    std::vector<InputColumn> inputs;
    std::vector<Index> outputs;
    std::set<std::size_t> locals, flags;
    string compute, publish, results;
    std::size_t resultCount = 0;

    // Compute expressions can only depend on locals and indexed bytes.
    // Publication expressions can depend on the current parameters, the
    // current destination and the per-row change flags, never on a local.
    bool expression(string_view text, bool publication = false)
    {
        ByteLine in{text};
        bool operand = false;
        std::size_t depth = 0;
        while (!in.rest.empty()) {
            const auto c = in.rest.front();
            std::size_t id;
            if (in.take(" ")) continue;
            if (in.take("grh_storage_")) {
                const auto start = in.rest;
                if (!in.number(id)) return false;
                const auto name = start.substr(0, start.size() - in.rest.size());
                Index index;
                if (!in.take("[") || !index.parse(in)) return false;
                if (!publication) {
                    if (pool.empty()) pool = name;
                    if (name != pool) return false;
                    // Keep the key in first-read order. Renumbering columns
                    // cannot then change the hash or the comparison order.
                    const auto it = std::ranges::find(inputs, index.column, &InputColumn::column);
                    if (it == inputs.end() && inputs.size() >= maxMemoSpans) return false;
                    auto& column = it == inputs.end() ? inputs.emplace_back(InputColumn{index.column, {}}) : *it;
                    column.items.emplace(index.offset, index);
                }
            } else if (in.take("grh_v")) {
                if (!in.number(id) || !(publication ? flags : locals).contains(id)) return false;
            } else if (publication && in.take("p.f")) {
                if (!in.number(id)) return false;
            } else if (publication && (in.take("change_bit") || in.take("change_mask") ||
                                       in.take("eligibleByte") || in.take("next"))) {
                // These are recomputed even on a hit.
            } else if (c >= '0' && c <= '9') {
                const auto end = in.rest.find_first_not_of("0123456789abcdefxUL");
                in.rest.remove_prefix(std::min(end, in.rest.size()));
            } else if (in.take(")")) {
                if (!depth || !operand) return false;
                --depth;
            } else {
                // In particular, '&' must be binary and '--' is never valid.
                if (in.take("static_cast<")) {
                    if (!scalarType(in) || !in.take(">(")) return false;
                    ++depth;
                } else if (in.take("__builtin_unpredictable(") || in.take("(")) {
                    ++depth;
                } else if (in.rest.starts_with("--") ||
                           !((operand && in.take("&")) || in.take("==") || in.take("!=") ||
                             in.take("<=") || in.take(">=") || in.take("<") || in.take(">") ||
                             in.take("?") || in.take(":") || in.take("|") || in.take("^") ||
                             in.take("!") || in.take("~") || in.take("-"))) return false;
                operand = false;
                continue;
            }
            operand = true;
        }
        return operand && !depth;
    }

    bool local(string_view text)
    {
        ByteLine in{text};
        const bool declaration = scalarType(in) && in.take(" ");
        const bool load = in.take("const auto ") || in.take("const bool ");
        std::size_t id;
        if (!in.take("grh_v") || !in.number(id)) return false;
        if (flags.contains(id) || ((declaration || load) && locals.contains(id))) return false;
        if (declaration && in.rest == " = 0;") {
            flags.insert(id);
            publish += string(text) + "\n";
            return true;
        }
        if (declaration) {
            if (in.rest != "{};") return false;
        } else {
            if (!in.take(" = ") || !in.rest.ends_with(';') ||
                (!load && !locals.contains(id)) || !expression(in.rest.substr(0, in.rest.size() - 1)))
                return false;
        }
        locals.insert(id);
        compute += string(text) + "\n";
        return true;
    }

    bool notification(ByteLine in)
    {
        if (in.take("Sync::orByte(active_[")) {
            Index index;
            return index.parse(in) && in.take(", ") && in.rest.ends_with(");") &&
                   expression(in.rest.substr(0, in.rest.size() - 2), true);
        } else if (in.take("grh_v")) {
            std::size_t id;
            if (!in.number(id) || !flags.contains(id)) return false;
        } else if (!in.take("pendingByte")) return false;
        return in.take(" |= ") && in.rest.ends_with(';') &&
               expression(in.rest.substr(0, in.rest.size() - 1), true);
    }

    bool result(ByteLine& in)
    {
        const auto line = in.line();
        ByteLine init{line};
        if (!init.take("auto next = ") || !init.rest.ends_with(");")) return false;
        auto cast = init;
        if (!cast.take("static_cast<")) return false;
        const auto type = cast.rest.substr(0, cast.rest.find('>'));
        // The outer cast must enclose the entire initializer. A binary
        // operator after it could promote next before the change comparison.
        if (!scalarType(cast) || !cast.take(">(") || !expression(cast.rest.substr(0, cast.rest.size() - 2)) ||
            pool.empty() || ++resultCount > 8) return false;
        const auto name = "r" + to_string(resultCount);
        results += "    " + string(type) + " " + name + ";\n";
        compute += "grh_entry." + name + " = " + string(init.rest) + "\n";
        publish += "{\nconst auto next = grh_entry." + name + ";\n";
        bool store = false;
        while (!in.rest.empty()) {
            const auto part = in.line();
            publish += string(part) + "\n";
            if (part == "}") return store;
            ByteLine stmt{part};
            std::size_t id;
            if (stmt.take("grh_storage_")) {
                if (store || !stmt.number(id) || !stmt.take("[")) return false;
                Index dest;
                if (!dest.parse(stmt) || stmt.rest != " = next;") return false;
                if (to_string(id) == pool) outputs.push_back(dest);
                store = true;
            } else if (stmt.take("const std::uint8_t change_bit = ") || stmt.take("const auto change_mask = ")) {
                if (!stmt.rest.ends_with(';') || !expression(stmt.rest.substr(0, stmt.rest.size() - 1), true))
                    return false;
            } else if (!notification(stmt)) return false;
        }
        return false;
    }

    bool split(string_view row)
    {
        ByteLine in{row};
        while (!in.rest.empty()) {
            const auto text = in.line();
            if (text.empty()) continue;
            if (text == "{") {
                if (!result(in)) return false;
            } else if (notification({text})) {
                publish += string(text) + "\n";
            } else if (!local(text)) return false;
        }
        return resultCount && !inputs.empty();
    }
};

struct Interval {
    std::int64_t low, high;
};

std::optional<Interval> bounds(const Index& index, std::span<const RowField> fields)
{
    if (index.column == Index::literal) return Interval{index.offset, index.offset};
    const auto field = std::ranges::find(fields, index.column, &RowField::column);
    if (field == fields.end() || field->minimum > field->maximum || field->maximum > UINT32_MAX) return {};
    return Interval{index.offset + static_cast<std::int64_t>(field->minimum),
                    index.offset + static_cast<std::int64_t>(field->maximum)};
}

} // namespace

bool cacheByteRow(Skeleton& model, std::string& row, std::span<const RowField> fields,
                  std::size_t group, std::size_t& budget)
{
    // A cheap lower bound only. Every distinct input needs at least this
    // many source characters, even with the shortest legal identifiers.
    constexpr auto minMemoBytes = minMemoInputs * string_view("grh_storage_0[0]").size();
    if (row.size() < minMemoBytes || !budget) return false;
    Calculation plan;
    if (!plan.split(row)) return false;
    const auto pool = "grh_storage_" + string(plan.pool);
    const auto capacity = byteCount(model, pool);
    if (!capacity) return false;

    std::vector<Span> spans;
    std::size_t count = 0, bytes = 0;
    for (const auto& [column, items] : plan.inputs) {
        for (const auto& [offset, index] : items) {
            ++count;
            if (!spans.empty() && spans.back().first.column == column) {
                auto& last = spans.back();
                const auto length = static_cast<std::size_t>(offset - last.first.offset + 1);
                if (length <= last.length + 8) {
                    bytes += length - last.length;
                    last.length = length;
                    continue;
                }
            }
            spans.push_back({index, 1});
            ++bytes;
        }
    }
    // The cache trades a bounded number of contiguous reads for hundreds
    // of individual byte tests. Holes can only cause extra misses.
    if (spans.size() > maxMemoSpans || count < minMemoInputs || bytes > 1024) return false;
    for (const auto& span : spans) {
        const auto in = bounds(span.first, fields);
        if (!in || in->low < 0 || static_cast<std::uint64_t>(in->high) + span.length > capacity)
            return false;
        for (const auto& output : plan.outputs) {
            const auto out = bounds(output, fields);
            if (!out || out->low < 0 || static_cast<std::uint64_t>(out->high) >= capacity ||
                (out->high >= in->low && out->low < in->high + static_cast<std::int64_t>(span.length)))
                return false;
        }
    }
    constexpr std::size_t entries = 128;
    const auto cost = entries * ((bytes + 8 * (plan.resultCount + 1) + 63) / 64 * 64);
    if (cost > budget) return false;
    const auto id = to_string(group);
    string member = "struct alignas(64) GrhMemo_" + id + " {\n    bool valid;\n" + plan.results;
    string load, hit = "grh_entry.valid", save;
    string hash, pieces, shortHash;
    std::size_t chunk = 0;
    for (std::size_t i = 0; i < spans.size(); ++i) {
        const auto& [first, length] = spans[i];
        const auto field = "x" + to_string(i), p = "grh_" + field, len = to_string(length);
        member += "    std::uint8_t " + field + "[" + len + "];\n";
        load += "const auto* " + p + " = &" + pool + "[" + string(first.spelling) + "];\n";
        hit += " && !std::memcmp(grh_entry." + field + ", " + p + ", " + len + ")";
        save += "std::memcpy(grh_entry." + field + ", " + p + ", " + len + ");\n";
        if (length < 64) {
            const auto part = p + "_piece";
            pieces += "std::uint64_t " + part + "{};\nstd::memcpy(&" + part + ", " + p +
                      ", " + to_string(std::min<std::size_t>(length, 8)) + ");\n";
            shortHash = shortHash.empty() ? part : "(" + shortHash + " * 31 + " + part + ")";
        }
        for (std::size_t j = 0; j + 64 <= length; j += 64) {
            if (!hash.empty()) hash += " + ";
            hash += "grh_fold(" + p + " + " + to_string(j) + ") * " +
                    to_string(++chunk * 0x9e3779b97f4a7c15ULL) + "ULL";
        }
    }
    if (hash.empty()) return false;
    // A short span can distinguish keys whose full 64-byte groups agree.
    // This only selects the bucket. All spans still participate in the hit test.
    if (!shortHash.empty()) hash += " + " + shortHash + " * 11400714819323198485ULL";
    // Instance-local and derived entirely from the key. Snapshot state need
    // not include the cache. Collisions always compare the complete input.
    model.privateMembers.push_back(member + "} grh_memo_" + id + "[" + to_string(entries) + "]{};");
    budget -= cost;
    row = load + R"CPP(const auto grh_fold = [](const std::uint8_t* p) {
#if defined(__clang__)
    using Bytes = std::uint8_t __attribute__((vector_size(64)));
    using Mask = bool __attribute__((ext_vector_type(64)));
    Bytes bytes;
    std::memcpy(&bytes, p, 64);
    return __builtin_bit_cast(std::uint64_t, __builtin_convertvector(bytes != 0, Mask));
#else
    std::uint64_t bits = 0;
    for (unsigned i = 0; i < 64; ++i) bits |= std::uint64_t(p[i] != 0) << i;
    return bits;
#endif
};
)CPP" + pieces + "const std::uint64_t grh_hash = " + hash + ";\n" +
        "auto& grh_entry = grh_memo_" + id + "[(((grh_hash ^ (grh_hash >> 29)) * "
        "11400714819323198485ULL) >> 48) & " + to_string(entries - 1) + "U];\n" +
        "if (!(" + hit + ")) [[unlikely]] {\n" + save + plan.compute + "grh_entry.valid = true;\n}\n" + plan.publish;
    return true;
}

namespace {

struct ByteStore {
    string_view enables, values, dest, mask, flag;
    Index enable, value, bank;
    std::size_t lane = 0;

    bool parse(ByteLine& in)
    {
        const auto pool = [&](string_view& name) {
            const auto start = in.rest;
            std::size_t id;
            if (!in.take("grh_storage_") || !in.number(id)) return false;
            name = start.substr(0, start.size() - in.rest.size());
            return in.take("[");
        };
        if (!in.take("{\nconst bool grh_en = static_cast<bool>((") || !pool(enables) ||
            !enable.parse(in) || !in.take(" != 0));\nauto& cell = ")) return false;
        const auto state = in.rest;
        std::size_t id;
        if (!in.take("grh_state_") || !in.number(id) || !in.take("[") || !bank.parse(in)) return false;
        dest = state.substr(0, state.size() - in.rest.size());
        if (!in.take("[") || !in.number(lane) || !in.take("];\nconst auto grh_val = "
            "static_cast<std::uint8_t>(static_cast<std::uint8_t>(((") || !pool(values) ||
            !value.parse(in) || !in.take(") & ")) return false;
        const auto bits = in.rest;
        if (in.take("static_cast<std::uint64_t>(p.f")) {
            if (!in.number(id) || !in.take(")")) return false;
        } else if (in.take("0x")) {
            const auto size = in.rest.find_first_not_of("0123456789abcdef");
            if (!size || size == string_view::npos) return false;
            in.rest.remove_prefix(size);
            if (!in.take("ULL")) return false;
        } else return false;
        mask = bits.substr(0, bits.size() - in.rest.size());
        if (!in.take(")));\nconst auto next = static_cast<std::uint8_t>("
                     "__builtin_unpredictable(grh_en) ? grh_val : cell);\n")) return false;
        const auto change = in.rest;
        if (!in.take("grh_v") || !in.number(id)) return false;
        flag = change.substr(0, change.size() - in.rest.size());
        return in.take(" |= static_cast<std::uint8_t>(next != cell);\ncell = next;\n}\n");
    }

    bool follows(const ByteStore& first, std::size_t distance) const
    {
        const auto adjacent = [distance](const Index& a, const Index& b) {
            return a.column == b.column && a.offset - b.offset == static_cast<std::int64_t>(distance);
        };
        return dest == first.dest && lane == first.lane + distance && flag == first.flag &&
               mask == first.mask && enables == first.enables && values == first.values &&
               adjacent(enable, first.enable) && adjacent(value, first.value);
    }

    bool inBounds(const Skeleton& model, std::span<const RowField> fields) const
    {
        const auto fits = [&](const Index& first, std::size_t length, std::size_t capacity) {
            const auto range = bounds(first, fields);
            return range && range->low >= 0 && capacity >= length &&
                   static_cast<std::uint64_t>(range->high) <= capacity - length;
        };
        std::size_t banks = 0;
        const auto width = byteCount(model, dest.substr(0, dest.find('[')), &banks);
        if (width < 16 || lane > width - 16 || !fits(bank, 1, banks)) return false;
        const auto count = byteCount(model, enables);
        return fits(enable, 16, count) && fits(value, 16, values == enables ? count : byteCount(model, values));
    }

    string packed() const
    {
        return "{\nusing Bytes = std::uint8_t __attribute__((vector_size(16)));\n"
               "Bytes en, val, old;\nauto* dst = " + string(dest) + ".data() + " + to_string(lane) + ";\n"
               "std::memcpy(&en, &" + string(enables) + "[" + string(enable.spelling) + "], 16);\n"
               "std::memcpy(&val, &" + string(values) + "[" + string(value.spelling) + "], 16);\n"
               "std::memcpy(&old, dst, 16);\n"
               "const Bytes diff = ((val & static_cast<std::uint8_t>(" + string(mask) + ")) ^ old) & (en != 0);\n"
               "const Bytes merged = old ^ diff;\nstd::memcpy(dst, &merged, 16);\n" +
               string(flag) + " |= static_cast<std::uint8_t>(__builtin_reduce_or(diff) != 0);\n}\n";
    }
};

} // namespace

// Masked array writes are already grouped by the state publisher. Their
// enable and data pools are distinct from the state being updated.
void packByteStores(const Skeleton& model, std::string& row, std::span<const RowField> fields)
{
    constexpr string_view start = "{\nconst bool grh_en = static_cast<bool>((grh_storage_";
    const string_view text = row;
    string result;
    std::size_t saved = 0;
    for (auto pos = text.find(start); pos != text.npos;) {
        ByteLine in{text.substr(pos)};
        ByteStore first;
        bool run = first.parse(in);
        for (std::size_t i = 1; run && i < 16; ++i) {
            while (in.take("\n")) {}
            ByteStore next;
            run = next.parse(in) && next.follows(first, i);
        }
        if (run && first.inBounds(model, fields)) {
            result += text.substr(saved, pos - saved);
            result += first.packed();
            saved = text.size() - in.rest.size();
            pos = text.find(start, saved);
        } else pos = text.find(start, pos + start.size());
    }
    if (saved) {
        result += text.substr(saved);
        row = std::move(result);
    }
}

std::size_t bytePoolSize(const Skeleton& model, std::string_view pool)
{
    return byteCount(model, pool);
}

bool byteAccess(std::string_view suffix, std::string_view afterIndex)
{
    ByteLine in{suffix};
    Index index;
    return in.take("[") && index.parse(in) && in.take(afterIndex);
}

} // namespace wolvrix::lib::transform::emit::skeleton_detail
