#include "core/load.hpp"
#include "core/sample_replay.hpp"
#include "grhsim_sample_activity.hpp"
#include "grhsim_sample_signature_writer.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace replay = wolvrix::lib::core::sample_replay;
namespace core = wolvrix::lib::core;

namespace {

using Clock = std::chrono::steady_clock;
using Nanoseconds = std::chrono::nanoseconds;
using Path = std::filesystem::path;
using OptionalValue = std::optional<slang::SVInt>;

enum EventFlag : uint8_t {
    Evaluated = 1,
    Present = 2,
    Changed = 4,
    First = 8,
};

bool isState(const replay::Object& object) {
    return object.category == "register" || object.category == "memory";
}

std::size_t replayThreadCount(const char* configured) {
    if (!configured || !*configured) {
        return std::max(1u, std::thread::hardware_concurrency());
    }
    std::size_t count = 0;
    const auto end = configured + std::char_traits<char>::length(configured);
    const auto parsed = std::from_chars(configured, end, count);
    if (parsed.ec != std::errc{} || parsed.ptr != end || !count || count > 256) {
        throw std::runtime_error("Replay thread count must be between 1 and 256");
    }
    return count;
}

uint32_t parseNumber(std::string_view text) {
    uint32_t value = 0;
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end) {
        throw std::runtime_error("invalid object table number: " + std::string(text));
    }
    return value;
}

std::vector<replay::Object> readObjects(const Path& path) {
    std::ifstream source(path);
    std::string line;
    if (!std::getline(source, line) || line != "id\tclass\tbits\tleaf_bits\tkey\tname\treason") {
        throw std::runtime_error("cannot read sample object table header: " + path.string());
    }
    std::vector<replay::Object> objects;
    std::unordered_set<std::string> keys;
    while (std::getline(source, line)) {
        std::array<std::string_view, 7> columns;
        std::string_view record(line);
        for (auto& column : std::span(columns).first<6>()) {
            const auto tab = record.find('\t');
            if (tab == std::string_view::npos) {
                throw std::runtime_error("missing sample object table column: " + line);
            }
            column = record.substr(0, tab);
            record.remove_prefix(tab + 1);
        }
        columns.back() = record;
        replay::Object object{
            std::string(columns[1]), std::string(columns[4]), std::string(columns[5]),
            std::string(columns[6]), parseNumber(columns[2]), parseNumber(columns[3])
        };
        if (parseNumber(columns[0]) != objects.size() || object.key.empty() ||
            record.find('\t') != std::string_view::npos || !keys.insert(object.key).second ||
            (!isState(object) && object.category != "input" && object.category != "external") ||
            (object.bits && (!object.leafBits || object.bits % object.leafBits))) {
            throw std::runtime_error("invalid sample object definition: " + line);
        }
        objects.push_back(std::move(object));
    }
    if (!source.eof()) {
        throw std::runtime_error("cannot read sample object table: " + path.string());
    }
    return objects;
}

class TraceReader {
public:
    explicit TraceReader(const Path& path) : source_(path, std::ios::binary) {
        std::array<char, 8> magic{};
        read(magic.data(), magic.size());
        if (std::string_view(magic.data(), magic.size()) != "GrhSmp01") {
            fail("bad GRHSIM sample trace magic");
        }
    }

    int tag() {
        const auto tag = source_.get();
        if (tag != std::char_traits<char>::eof()) {
            ++offset_;
        } else if (!source_.eof()) {
            fail("cannot read trace tag");
        }
        return tag;
    }

    template<typename T>
    T little() {
        std::array<uint8_t, sizeof(T)> bytes{};
        read(reinterpret_cast<char*>(bytes.data()), bytes.size());
        uint64_t value = 0;
        for (std::size_t i = 0; i < bytes.size(); ++i) {
            value |= uint64_t{bytes[i]} << (i * 8);
        }
        return static_cast<T>(value);
    }

    replay::Payload payload(std::size_t size) {
        replay::Payload bytes(size);
        read(reinterpret_cast<char*>(bytes.data()), size);
        return bytes;
    }

    [[noreturn]] void fail(std::string_view message) const {
        throw std::runtime_error(std::string(message) + " at trace offset " + std::to_string(offset_));
    }

private:
    void read(char* data, std::size_t size) {
        if (!source_.read(data, static_cast<std::streamsize>(size))) {
            fail("incomplete trace record or unreadable file");
        }
        offset_ += size;
    }

    std::ifstream source_;
    uint64_t offset_ = 0;
};

class PhaseReader {
public:
    PhaseReader(const std::vector<replay::Object>& objects, TraceReader& trace)
        : initial(objects.size()), inputs(objects.size()), final(objects.size()), writes(objects.size()),
          objects_(objects), trace_(trace), leafBytes_(objects.size()), payloadBytes_(objects.size()) {
        for (std::size_t i = 0; i < objects.size(); ++i) {
            const auto& object = objects[i];
            if (object.bits) {
                leafBytes_[i] = (uint64_t{object.leafBits} + 7) / 8;
                payloadBytes_[i] = leafBytes_[i] * (object.bits / object.leafBits);
            }
        }
    }

    bool read(bool firstPhase) {
        final = initial;
        external.clear();
        std::fill(writes.begin(), writes.end(), 0);
        for (;;) {
            switch (const auto tag = trace_.tag()) {
            case 'V':
            case 'S':
                readValue(tag, firstPhase);
                break;
            case 'B': {
                const auto id = readId();
                if (!isState(objects_[id]) || writes[id] == std::numeric_limits<uint32_t>::max()) {
                    trace_.fail("invalid state write");
                }
                ++writes[id];
                break;
            }
            case 'T':
                return false;
            case 'X':
                return true;
            default:
                trace_.fail("unexpected tag within phase");
            }
        }
    }

    void advance() {
        for (auto& event : external) {
            if (event.value) {
                final[event.object] = std::move(event.value);
            }
        }
        std::swap(initial, final);
    }

    replay::Snapshot initial;
    replay::Snapshot inputs;
    replay::Snapshot final;
    std::vector<replay::ExternalReturn> external;
    std::vector<uint32_t> writes;

private:
    uint32_t readId() {
        const auto id = trace_.little<uint32_t>();
        if (id >= objects_.size() || !objects_[id].reason.empty()) {
            trace_.fail("invalid sample object ID " + std::to_string(id));
        }
        return id;
    }

    void readValue(int tag, bool firstPhase) {
        const auto id = readId();
        const auto& object = objects_[id];
        const auto flags = trace_.little<uint8_t>();
        const bool hasValue = flags & Present;
        const bool first = flags & First;
        const bool changed = flags & Changed;
        const bool evaluated = flags & Evaluated;
        if (!flags || (flags & 0xf0) || (first && changed) || ((first || changed) && !hasValue) ||
            (hasValue && !payloadBytes_[id])) {
            trace_.fail("invalid sample value flags");
        }

        if (tag == 'S') {
            if (object.category != "external" || !evaluated || hasValue != (payloadBytes_[id] != 0)) {
                trace_.fail("invalid external call");
            }
            std::optional<replay::Payload> value;
            if (hasValue) {
                if (first == (initial[id].has_value() || std::ranges::any_of(external, [&](const auto& event) {
                        return event.object == id;
                    }))) {
                    trace_.fail("unexpected first value flag in external call");
                }
                value = readPayload(id);
            }
            external.push_back({id, std::move(value)});
            return;
        }

        if (object.category == "input") {
            if (!evaluated || first == inputs[id].has_value() || (hasValue && !first && !changed)) {
                trace_.fail("invalid input record");
            }
            if (hasValue) {
                inputs[id] = readPayload(id);
            }
            return;
        }

        if (evaluated || !hasValue || (first && (!firstPhase || initial[id].has_value()))) {
            trace_.fail("invalid state record");
        }
        auto value = readPayload(id);
        if (first) {
            initial[id] = value;
            final[id] = std::move(value);
        } else if (isState(object) && changed && final[id].has_value()) {
            final[id] = std::move(value);
        } else {
            trace_.fail("unexpected state delta");
        }
    }

    replay::Payload readPayload(uint32_t id) {
        auto value = trace_.payload(payloadBytes_[id]);
        const auto lastBits = objects_[id].leafBits % 8;
        if (lastBits) {
            for (std::size_t i = leafBytes_[id] - 1; i < value.size(); i += leafBytes_[id]) {
                if (value[i] >> lastBits) {
                    trace_.fail("nonzero sample payload padding");
                }
            }
        }
        return value;
    }

    const std::vector<replay::Object>& objects_;
    TraceReader& trace_;
    std::vector<std::size_t> leafBytes_;
    std::vector<std::size_t> payloadBytes_;
};

struct ValueCounts {
    uint64_t evaluated = 0;
    uint64_t changed = 0;
    uint64_t compared = 0;
};

class WindowCounts {
public:
    explicit WindowCounts(std::size_t valueCount)
        : values(valueCount), previous_(valueCount), changes_((valueCount + 7) / 8) {}

    void observe(std::vector<OptionalValue> current,
                 std::vector<std::pair<uint32_t, std::string_view>> text) {
        std::fill(changes_.begin(), changes_.end(), 0);
        for (std::size_t i = 0; i < current.size(); ++i) {
            if (!current[i]) {
                continue;
            }
            observe(i, previous_[i].has_value(), [&] {
                return !exactlyEqual(*current[i], *previous_[i]);
            });
        }
        auto previousText = previousText_.begin();
        for (const auto& [slot, value] : text) {
            while (previousText != previousText_.end() && previousText->first < slot) {
                ++previousText;
            }
            observe(slot, previousText != previousText_.end() && previousText->first == slot,
                    [&] { return previousText->second != value; });
        }
        previous_ = std::move(current);
        previousText_ = std::move(text);
    }

    std::span<const uint8_t> changes() const { return changes_; }

    void observeState(const std::vector<replay::Object>& objects, const replay::Snapshot& initial,
                      const replay::Snapshot& final, bool complete, std::span<const uint32_t> declarations,
                      std::span<uint8_t> changes) {
        std::ranges::fill(changes, 0);
        for (std::size_t i = 0; i < objects.size(); ++i) {
            if (!isState(objects[i])) continue;
            const bool comparable = complete && initial[i] && final[i];
            const bool changed = comparable && *initial[i] != *final[i];
            if (comparable) {
                ++stateCompared;
                stateChanged += changed;
            }
            // An incomplete observation must not establish that a state held its value.
            if (declarations[i] && (changed || !comparable)) {
                const auto slot = declarations[i] - 1;
                changes[slot / 8] |= uint8_t{1} << (slot % 8);
            }
        }
    }

    std::vector<ValueCounts> values;
    uint64_t stateCompared = 0;
    uint64_t stateChanged = 0;

private:
    template<typename Compare>
    void observe(std::size_t slot, bool comparable, Compare changed) {
        auto& counts = values[slot];
        ++counts.evaluated;
        if (comparable) {
            ++counts.compared;
            if (changed()) {
                ++counts.changed;
                changes_[slot / 8] |= uint8_t{1} << (slot % 8);
            }
        }
    }

    std::vector<OptionalValue> previous_;
    std::vector<std::pair<uint32_t, std::string_view>> previousText_;
    std::vector<uint8_t> changes_;
};

std::ofstream openOutput(const std::string& prefix, const char* suffix) {
    auto stream = std::ofstream(prefix + suffix, std::ios::binary);
    if (!stream) {
        throw std::runtime_error("cannot open " + prefix + suffix);
    }
    stream.exceptions(std::ios::badbit | std::ios::failbit);
    return stream;
}

struct PendingPhase {
    uint64_t cycle = 0;
    uint32_t ordinal = 0;
    bool terminal = false;
    replay::Snapshot stateInitial;
    replay::Snapshot expected;
    std::vector<uint32_t> recordedWrites;
    std::future<std::pair<replay::PhaseResult, Clock::duration>> result;
};

void writeMap(std::ostream& destination, const std::map<std::string, uint64_t>& counts) {
    bool first = true;
    for (const auto& [key, count] : counts) {
        if (!first) {
            destination << ',';
        }
        first = false;
        destination << key << '=' << count;
    }
}

const core::Graph& selectGraph(const core::Design& design, std::string_view name) {
    if (name.empty() && design.topGraphs().size() == 1) {
        name = design.topGraphs().front();
    }
    if (name.empty() && design.graphOrder().size() == 1) {
        name = design.graphOrder().front();
    }
    if (const auto* graph = design.findGraph(name)) {
        return *graph;
    }
    throw std::runtime_error("specify the name of the simplified top graph");
}

bool replayWindows(const core::Graph& graph, const replay::ReplayPlan& plan,
                   const std::vector<replay::Object>& objects, TraceReader& trace, const std::string& prefix,
                   std::size_t threadCount) {
    auto counts = openOutput(prefix, ".counts.tsv");
    auto summary = openOutput(prefix, ".summary.tsv");
    auto mismatches = openOutput(prefix, ".mismatches.tsv");

    counts << "window_start\tvalue_key\tevaluated_phases\tchanged_phases\tcompared_phases\n";
    summary << "window_start\trequested_cycles\tphases_per_cycle\tphases\tmatched_phases"
               "\tterminal_phases\tmismatch_objects\tvalues\tcovered_values\tevaluated_value_phases"
               "\tcompared_value_phases\tchanged_value_phases\tcompared_state_phases\tchanged_state_phases"
               "\tmismatch_reasons\tmissing_operations\n";
    mismatches << "window_start\tcycle\tphase\tobject_key\tclass\treason\trecorded_writes\treplayed_writes\n";
    replay::SampleSignatureWriter signatures(prefix, plan.valueCount());
    const auto activityStart = Clock::now();
    replay::SampleActivityPlan activity(graph);
    const auto activityPlanTime = std::chrono::duration_cast<Nanoseconds>(Clock::now() - activityStart);
    replay::SampleSignatureWriter need(prefix + ".need", activity.operationCount(), "o", "needed_phases");
    replay::SampleSignatureWriter truth(prefix + ".tru", plan.valueCount(), "v", "true_phases",
                                        activity.conditionMask());
    std::vector<uint32_t> declarations(objects.size());
    std::vector<uint8_t> recordedStates(activity.operationCount());
    for (std::size_t i = 0; i < objects.size(); ++i) {
        if (objects[i].reason.empty() && objects[i].bits) {
            declarations[i] = plan.stateDeclarationOrdinal(i);
            if (declarations[i]) recordedStates[declarations[i] - 1] = 1;
        }
    }
    std::vector<uint8_t> stateChanges((recordedStates.size() + 7) / 8);
    replay::SampleSignatureWriter state(prefix + ".state", activity.operationCount(), "o", "changed_phases",
                                        recordedStates);
    Nanoseconds needComputeTime{}, needOutputTime{}, truthComputeTime{}, truthOutputTime{};
    bool passed = true;
    bool terminal = false;
    uint64_t nextWindow = 0;
    int tag = trace.tag();
    while (tag != std::char_traits<char>::eof()) {
        const auto windowStartTime = Clock::now();
        if (tag != 'W') {
            trace.fail("unexpected record between windows");
        }
        const auto start = trace.little<uint64_t>();
        const auto cycles = trace.little<uint64_t>();
        const auto stride = trace.little<uint32_t>();
        const auto limit = std::numeric_limits<uint64_t>::max();
        if (start < nextWindow || !cycles || !stride || cycles > limit / stride || cycles > limit - start) {
            trace.fail("invalid window header");
        }
        nextWindow = start + cycles;
        const auto requestedPhases = cycles * stride;

        uint64_t phases = 0;
        uint64_t scheduledPhases = 0;
        uint64_t matched = 0;
        uint64_t mismatchObjects = 0;
        Nanoseconds replayTime{};
        std::map<std::string, uint64_t> mismatchReasons;
        std::map<std::string, uint64_t> missingOperations;
        PhaseReader phase(objects, trace);
        signatures.beginWindow(start, cycles, stride);
        need.beginWindow(start, cycles, stride);
        truth.beginWindow(start, cycles, stride);
        state.beginWindow(start, cycles, stride);

        std::deque<PendingPhase> pending;
        WindowCounts window(plan.valueCount());

        auto consume = [&] {
            auto item = std::move(pending.front());
            pending.pop_front();
            auto [result, duration] = item.result.get();
            for (const auto& [operation, count] : result.missingOperations) {
                missingOperations[operation] += count;
            }
            if (!item.terminal) {
                const auto differences = plan.verify(result, item.expected, item.recordedWrites);
                matched += differences.empty();
                mismatchObjects += differences.size();
                for (const auto& [id, issue] : differences) {
                    const auto& object = objects.at(id);
                    const auto reason = replay::issueName(issue);
                    ++mismatchReasons[std::string(reason)];
                    mismatches << start << '\t' << item.cycle << '\t' << item.ordinal << '\t'
                               << object.key << '\t' << object.category << '\t' << reason << '\t'
                               << item.recordedWrites[id] << '\t' << result.writes[id] << '\n';
                }
            }
            window.observeState(objects, item.stateInitial, item.expected, !item.terminal, declarations, stateChanges);
            state.observe(stateChanges);
            ++phases;
            auto begin = Clock::now();
            const auto trueConditions = activity.truth(result.values);
            auto computed = Clock::now();
            truth.observe(trueConditions);
            truthComputeTime += std::chrono::duration_cast<Nanoseconds>(computed - begin);
            truthOutputTime += std::chrono::duration_cast<Nanoseconds>(Clock::now() - computed);
            window.observe(std::move(result.values), std::move(result.textValues));
            signatures.observe(window.changes());
            begin = Clock::now();
            const auto neededOperations = activity.need(window.changes());
            computed = Clock::now();
            need.observe(neededOperations);
            needComputeTime += std::chrono::duration_cast<Nanoseconds>(computed - begin);
            needOutputTime += std::chrono::duration_cast<Nanoseconds>(Clock::now() - computed);
            replayTime += std::chrono::duration_cast<Nanoseconds>(duration);
        };

        while ((tag = trace.tag()) == 'E') {
            const auto cycle = trace.little<uint64_t>();
            const auto ordinal = trace.little<uint32_t>();
            if (terminal || scheduledPhases >= requestedPhases ||
                cycle != start + scheduledPhases / stride || ordinal != scheduledPhases % stride) {
                trace.fail("unexpected phase position");
            }
            terminal = !phase.read(scheduledPhases == 0);
            auto initial = phase.initial;
            auto stateInitial = initial;
            auto expected = phase.final;
            auto recordedWrites = phase.writes;
            auto inputs = phase.inputs;
            auto external = phase.external;
            const auto launch = threadCount == 1 ? std::launch::deferred : std::launch::async;
            auto result = std::async(launch,
                [&plan, initial = std::move(initial), inputs = std::move(inputs),
                 external = std::move(external)]() mutable {
                    const auto replayStart = Clock::now();
                    auto value = plan.replay({initial, inputs, external});
                    return std::pair{std::move(value), Clock::now() - replayStart};
                });
            pending.push_back({cycle, ordinal, terminal, std::move(stateInitial), std::move(expected),
                               std::move(recordedWrites), std::move(result)});
            ++scheduledPhases;
            phase.advance();
            if (pending.size() >= threadCount) {
                consume();
            }
        }

        while (!pending.empty()) {
            consume();
        }
        if (!phases) {
            trace.fail("empty sample window");
        }
        if (terminal && tag != std::char_traits<char>::eof()) {
            trace.fail("record after terminal phase");
        }
        if (tag != std::char_traits<char>::eof() && phases != requestedPhases) {
            trace.fail("incomplete window before next record");
        }
        signatures.endWindow();
        need.endWindow();
        truth.endWindow();
        state.endWindow();
        passed &= phases == matched && phases == requestedPhases;
        uint64_t covered = 0;
        ValueCounts totals;
        for (std::size_t i = 0; i < window.values.size(); ++i) {
            const auto [evaluated, changed, compared] = window.values[i];
            covered += evaluated != 0;
            totals.evaluated += evaluated;
            totals.changed += changed;
            totals.compared += compared;
            counts << start << "\tv:" << i + 1 << '\t' << evaluated << '\t' << changed << '\t' << compared << '\n';
        }
        const auto windowTime = std::chrono::duration_cast<Nanoseconds>(Clock::now() - windowStartTime);
        summary << start << '\t' << cycles << '\t' << stride << '\t' << phases << '\t' << matched << '\t'
                << terminal << '\t' << mismatchObjects << '\t' << plan.valueCount() << '\t' << covered << '\t'
                << totals.evaluated << '\t' << totals.compared << '\t' << totals.changed << '\t'
                << window.stateCompared << '\t' << window.stateChanged << '\t';
        writeMap(summary, mismatchReasons);
        summary << '\t';
        writeMap(summary, missingOperations);
        summary << '\n';
        std::cout << "window " << start << " phases=" << phases << " matched=" << matched
                  << " values=" << covered << '/' << plan.valueCount()
                  << " mismatched_object_phases=" << mismatchObjects
                  << " replay_ns=" << replayTime.count() << " window_ns=" << windowTime.count() << '\n';
    }
    signatures.finish();
    auto outputStart = Clock::now();
    need.finish();
    needOutputTime += std::chrono::duration_cast<Nanoseconds>(Clock::now() - outputStart);
    outputStart = Clock::now();
    truth.finish();
    truthOutputTime += std::chrono::duration_cast<Nanoseconds>(Clock::now() - outputStart);
    state.finish();
    counts.close();
    summary.close();
    mismatches.close();
    std::cout << "activity need_operations=" << activity.operationCount()
              << " tru_conditions=" << activity.conditionCount()
              << " unavailable_condition_phases=" << activity.unavailableConditions()
              << " activity_plan_ns=" << activityPlanTime.count()
              << " need_compute_ns=" << needComputeTime.count() << " need_output_ns=" << needOutputTime.count()
              << " tru_compute_ns=" << truthComputeTime.count() << " tru_output_ns=" << truthOutputTime.count() << '\n';
    return passed;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 5 || argc > 7) {
        std::cerr << "usage: grhsim-sample-replay SIMPLIFY_JSON OBJECTS_TSV TRACE OUTPUT_PREFIX [GRAPH [THREADS]]\n";
        return 2;
    }
    try {
        const auto threadCount = replayThreadCount(argc == 7 ? argv[6] : nullptr);
        auto design = core::LoadJson().loadFile(argv[1]);
        const auto& graph = selectGraph(design, argc >= 6 ? argv[5] : "");
        const auto objects = readObjects(argv[2]);
        TraceReader trace(argv[3]);
        const replay::ReplayPlan plan(graph, objects);
        return replayWindows(graph, plan, objects, trace, argv[4], threadCount) ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << "grhsim-sample-replay: " << error.what() << '\n';
        return 2;
    }
}
