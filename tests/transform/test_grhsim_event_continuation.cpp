#include "grhsim_event_continuation_cases.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

namespace {
using namespace grhsim_continuation_test;

struct TaskRecorder {
    std::size_t calls = 0;
    std::size_t outputCalls = 0;

    void reset() { *this = {}; }
    std::size_t evaluations = 0;
    void beginEval() { ++evaluations; }
    std::size_t evaluationCount() const { return evaluations; }
    void endEval() {}

    void task(std::string_view, std::initializer_list<int>) { ++calls; }
};

} // namespace

#include "grhsim_event_continuation_generated.hpp"

namespace {

void expect(bool ok, std::string_view context)
{
    if (!ok) throw std::runtime_error(std::string(context));
}

std::string dumpRegisters(auto& model)
{
    const std::filesystem::path directory(WOLVRIX_GRHSIM_PARTITION_PASS_ARTIFACT_DIR);
    std::filesystem::create_directories(directory);
    const auto path = directory / "registers.txt";
    std::FILE* stream = std::fopen(path.string().c_str(), "w+b");
    expect(stream, "Cannot open state dump");
    model.dumpState(stream);
    const auto size = std::ftell(stream);
    expect(size > 0, "Expected a nonempty state dump");
    std::rewind(stream);
    std::string text(static_cast<std::size_t>(size), '\0');
    const auto read = std::fread(text.data(), 1, text.size(), stream);
    expect(std::fclose(stream) == 0 && read == text.size(), "Incomplete state dump");
    return text;
}

template<unsigned Width, class Reference, class Packed>
void checkMaskedWord()
{
    Reference reference;
    Packed packed;
    reference.init();
    packed.init();
    constexpr uint64_t mask = (1ULL << Width) - 1;
    // Starting high establishes clock history. Only the next low-to-high
    // transition may capture the enabled write.
    for (int attempt = 0; attempt < 2; ++attempt) {
        packed.init();
        auto& p = packed.model_;
        p.clock = p.we = p.enable = p.plain = true;
        p.other = false;
        p.x = p.y = 0;
        packed.eval();
        expect(p.observed == 0, "Initial high clock caused a write");
        p.clock = false;
        packed.eval();
        p.clock = true;
        packed.eval();
        expect(p.observed == mask, "First rising edge did not capture a write");
    }
    packed.init();
    uint64_t held = 0;
    for (unsigned cycle = 0; cycle < 256; ++cycle) {
        const auto drive = [&](auto& p) {
            p.enable = (cycle & 4) != 0;
            p.plain = cycle % 11 != 5;
            p.other = (cycle & 2) != 0;
            p.we = cycle % 9 != 1;
            p.x = (cycle * 0x97c62f97ULL) & mask;
            p.y = (1ULL << (cycle % Width));
            p.z = (cycle * 0x5813ecb1ULL) & mask;
            if constexpr (Width == 5) {
                p.distance = (cycle >> 2) & 7;
                p.fill = (cycle >> 5) & 1;
            }
        };
        drive(reference.model_);
        drive(packed.model_);
        for (unsigned step = 0; step < 3; ++step) {
            auto& p = packed.model_;
            reference.model_.clock = p.clock = step != 0;
            if (step == 1 && p.we) {
                held = (p.enable && p.plain ? ~(p.x ^ p.y) & mask : 0) | (p.other ? p.z : 0);
                if constexpr (Width == 5) {
                    for (unsigned j = 0; j < p.distance; ++j)
                        held = (held >> 1) | (uint64_t{p.fill} << 4);
                }
            }
            if (step == 2) reference.model_.x = p.x ^= mask;
            reference.eval();
            packed.eval();
            expect(reference.model_.observed == held && p.observed == held, "Masked word port mismatch");
            expect(dumpRegisters(reference) == dumpRegisters(packed), "Masked word state mismatch");
        }
    }
}

#if defined(__BITINT_MAXWIDTH__) && __BITINT_MAXWIDTH__ >= 2048
template<unsigned Width, bool Left, class Reference, class Packed>
void checkWideShift()
{
    using Word = unsigned _BitInt(Width);
    constexpr unsigned distances = std::bit_ceil(Width);
    Reference reference;
    Packed packed;
    reference.init();
    packed.init();
    Word held = 0;
    // First cover every distance with both fills. Then exercise write holds.
    for (unsigned cycle = 0; cycle < 3 * distances; ++cycle) {
        const auto drive = [&](auto& p) {
            p.enable = cycle % 3 != 0;
            p.plain = cycle % 11 != 5;
            p.we = cycle < 2 * distances || cycle % 5 > 1;
            p.distance = (cycle * 73U) % distances;
            if constexpr (!Left) p.fill = (cycle / distances) & 1;
            const Word bits = cycle * 0x9e3779b97f4a7c15ULL;
            p.x = bits ^ (bits << (Width - 64));
            p.y = Word{1} << (cycle % Width);
            p.z = ~bits ^ (bits << (Width / 2));
        };
        drive(reference.model_);
        drive(packed.model_);
        for (unsigned step = 0; step < 3; ++step) {
            auto& p = packed.model_;
            reference.model_.clock = p.clock = step != 0;
            if (step == 1 && p.we) {
                held = p.enable && p.plain ? ~(p.x ^ p.y) : p.z;
                for (unsigned j = 0; j < p.distance; ++j) {
                    if constexpr (Left) held <<= 1;
                    else held = (held >> 1) | (Word{p.fill} << (Width - 1));
                }
            }
            if (step == 2) reference.model_.x = p.x = static_cast<Word>(~p.x);
            reference.eval();
            packed.eval();
            expect(reference.model_.observed == held && p.observed == held, "Wide shift port mismatch");
            expect(dumpRegisters(reference) == dumpRegisters(packed), "Wide shift state mismatch");
            expect(packed.perf_.evalCount == cycle * 3 + step + 1 &&
                   reference.perf_.evalCount == packed.perf_.evalCount &&
                   reference.perf_.totalRoundCount == packed.perf_.totalRoundCount &&
                   reference.perf_.touchedWriteCount == packed.perf_.touchedWriteCount,
                   "Wide shift changed evaluation, round or write counters");
        }
    }
}
#endif

void checkDemandChain()
{
    DemandChain model;
    model.init();
    auto& ports = model.model_;
    ports.plain = true;
    ports.bias = ports.left = ports.right = false;
    unsigned visits = 0;
    bool held = false;
    const auto step = [&](bool enable, bool data) {
        ports.clock = false;
        ports.enable = enable;
        ports.data = data;
        model.eval();
        ports.clock = true;
        model.eval();
        if (enable) {
            held = data;
            ++visits;
        }
        expect(model.held() == held, "Demand chain published stale data");
        expect(model.visits == visits, "Incorrect demand chain rearm");
    };
    step(false, false);
    step(false, true);
    step(true, true);
    step(true, false);
    step(false, true);
    step(false, false);
    step(true, false); // Same data as on the last enabled edge.
    step(false, true);
    step(true, true);  // Changed while the writer slept.
}

void checkStickyEntries()
{
    StickyEntries model;
    auto& ports = model.model_;
    model.init();
    expect(model.active_[0] == 255 && model.active_[1] == 255 && model.active_[2] == 127 &&
           model.active_[3] == 0, "Sticky initialization must cover all real slots only");
    model.prime(); // No input transition can wake entry zero.
    ports.count = true;
    ports.plain = true;
    bool previous = false, selected = false, merged = false;
    std::array<bool, 5> held{};
    for (unsigned cycle = 0; cycle < 36; ++cycle) {
        const bool enabled = (cycle >= 8 && cycle < 12) || (cycle >= 25 && cycle < 32);
        ports.en1 = ports.en7 = ports.en15 = enabled;
        ports.en20 = (cycle & 2) != 0;
        ports.en22 = (cycle & 8) != 0;
        ports.high_priority = (cycle & 4) != 0;
        ports.low_priority = (cycle & 8) != 0;
        ports.d0 = !(cycle & 1);
        ports.d1 = !ports.d0;
        ports.d2 = (cycle & 2) != 0;
        ports.d3 = !ports.d2;
        ports.d4 = cycle >= 4 && cycle < 20;
        ports.clock = false;
        model.eval();
        if (cycle && enabled == previous) {
            expect(model.active_[0] == (enabled ? 0x83 : 1) && model.active_[1] == (enabled ? 0x80 : 0),
                   "Changing broadcast data woke dormant entries");
        }
        previous = enabled;
        ports.clock = true;
        model.eval();
        expect(model.active_[0] == (enabled ? 0x83 : 1) && model.active_[1] == (enabled ? 0x80 : 0),
               "Shared mask lost a sticky bit or retained a disabled entry");
        expect((model.active_[2] & 0x70) == ((ports.en20 ? 0x10 : 0) | (ports.en22 ? 0x40 : 0)),
               "Sparse rearming must preserve only the enabled rows in a mixed-clock byte");
        expect(model.cell(0) == ports.d0 && model.cell(0, 1) == ports.d1 && model.cell(0, 2) == ports.d2 &&
               model.cell(0, 3) == ports.d3 && model.cell(0, 4) == ports.d4,
               "An initially high, constant enable must sample every edge");
        if (enabled) held = {ports.d0, ports.d1, ports.d2, ports.d3, ports.d4};
        for (unsigned row = 1; row < 16; ++row) {
            const bool toggled = row == 1 || row == 7 || row == 15;
            for (unsigned i = 0; i < held.size(); ++i)
                expect(model.cell(row, i) == (toggled && held[i]), "Entry lost data or wrote while disabled");
        }
        if (ports.d4) selected = ports.d0;
        expect(model.cell(16) == selected && (model.active_[2] & 1),
               "A selected entry must stay armed while the other AND factor is low");
        if (ports.low_priority) merged = ports.d0;
        if (ports.high_priority) merged = ports.d1;
        expect(ports.merged_out == merged && bool(model.active_[2] & 8) == (ports.high_priority || ports.low_priority),
               "A merged tail must preserve write priority and rearm under either enable");
        expect(model.primaryVisits == cycle + 1 && model.secondaryVisits == (cycle + 2) / 2 &&
               ports.primary_out == bool((cycle + 1) & 1) && ports.secondary_out == bool(((cycle + 2) / 2) & 1),
               "Derived clock resample repeated a primary edge or missed a secondary edge");
        expect(!model.need_event_ && (model.active_[2] & 2), "Sticky rearm must wait for a fresh pulse");
        const auto active = model.active_;
        model.eval();
        expect(active == model.active_ && model.primaryVisits == cycle + 1, "Stale pulse reran a sticky sink");
    }
    ports.plain = false;
    ports.clock = false;
    model.eval();
    ports.clock = true;
    model.eval();
    expect(!(model.active_[2] & 1), "Falling selector did not put the factored sink to sleep");
    ports.d4 = true;
    ports.d0 = !selected;
    model.eval();
    expect(!(model.active_[2] & 1) && model.cell(16) == selected, "A dropped conjunct woke the sink");
}

void checkWriteRanges()
{
    WriteRanges model;
    auto& ports = model.model_;
    model.init();
    std::array<std::uint8_t, 128> expected{};
    for (unsigned n = 0; n < 8192; ++n) {
        ports.hold = (n & 2048) != 0;
        ports.index = n & 255;
        ports.enable = (n & 256) != 0;
        ports.clean = (n & 512) != 0;
        ports.reset = (n & 1024) != 0;
        ports.data = (n & 4) != 0;
        ports.plain = !ports.data;
        ports.clock = false;
        model.eval();
        // Overwrite the snapshot after p_input to test both full words
        // and a changing subset. Never synthesize an inactive row.
        ports.clock = true;
        model.runtime_.beginEval();
        model.p_input();
        model.p_event();
        const auto bits = n < 4096 ? ~0ULL : (n + 1) * 0x9e3779b97f4a7c15ULL;
        for (unsigned i = 0; i < 16; ++i)
            model.active_[i] = static_cast<std::uint8_t>(bits >> (8 * (i % 8)));
        for (unsigned i = 0; i < expected.size(); ++i) {
            if (!(bits & (1ULL << (i % 64)))) continue;
            if (ports.clean) expected[i] = 0;
            if (ports.enable && !ports.hold) {
                if (i < 64) {
                    const unsigned delta = ports.index - (2U + 3U * i);
                    if (delta < 3) expected[i] = delta == 1 ? ports.plain : ports.data;
                } else {
                    if (ports.index < i) expected[i] = ports.data;
                    if (ports.index >= i + 1) expected[i] = ports.plain;
                }
            }
            if (ports.reset) expected[i] = 0;
        }
        expect(!model.p_compute(true) && model.grh_state_0 == expected &&
               std::ranges::all_of(model.active_, [](auto byte) { return byte == 0; }),
               "Mask specialization dropped a live write, changed priority or left stale activity");
        model.runtime_.endEval();
    }
}

void checkDirtyCones()
{
    DirtyCones model;
    auto& ports = model.model_;
    model.init();
    expect(model.event_dirty_[0] == UINT64_MAX && model.event_dirty_[1] == 1 &&
           model.output_dirty_[0] == 1023 && model.output_port_dirty_[0] == 127, "Incorrect initial tail mask");
    model.eval();
    expect(ports.fixed && ports.d0 && !ports.d1 && model.grh_count_event_blocks_ == 65,
           "Initial scan missed a constant, decoder row or Event scope");
    model.eval();
    expect(!model.need_output_ && model.runtime_.outputCalls == 2, "Unchanged eval called an Output phase");
    bool fired = false;
    model.p_event_scope_61(fired);
    model.p_event_scope_62(fired);
    model.p_output_scope_0();
    model.runPublisher(publications[0].publisher);
    expect(!model.need_output_ && !model.event_dirty_[0] && !model.event_dirty_[1] &&
           !model.output_dirty_[0] && !model.output_port_dirty_[0], "Unchanged publication dirtied a reader");
    expect(ports.mux_bit && ports.mux32 == 0 && ports.mux33 == 0x1ffffffffULL && ports.mux64 == 5,
           "Constant false arm or outer mask is wrong");
    ports.data32 = 0x80000001U;
    ports.data33 = 0x100000001ULL;
    ports.mux_select = 1;
    model.eval();
    expect(!ports.mux_bit && ports.mux32 == ports.data32 && ports.mux33 == ports.data33 &&
           ports.mux64 == 0x8000000000000003ULL, "Constant select lost a high bit");

    ports.a = 1;
    model.p_input();
    expect(model.event_dirty_[0] == (1ULL << 61) && !model.need_output_, "Imprecise Event source");
    model.need_event_ = false;
    expect(model.p_event() && model.grh_count_event_blocks_ == 68 && model.event_dirty_[1] == 1,
           "Event scan missed a successor, woke a sibling or lost a pulse");
    expect(model.need_output_ && model.output_dirty_[0] == 2 && !model.need_event_, "Event data publication");
    ports.b = 1;
    model.p_input();
    model.need_event_ = false;
    expect(!model.p_event() && model.grh_count_event_blocks_ == 71 && model.grh_count_event_total_ == 195 &&
           !model.event_dirty_[0] && !model.event_dirty_[1], "Pulse did not clear on unrelated Event scan");
    model.eval();
    expect(ports.via_event && !model.need_output_, "Missing Event import");

    ports.plain = 1;
    model.p_input();
    expect(model.need_output_ && model.output_dirty_[0] == 1 && model.output_port_dirty_[0] == 1,
           "Input did not wake its exact Output and port readers");
    model.eval();
    expect(ports.raw && ports.chain && !model.need_output_ && !model.output_dirty_[0] &&
           !model.output_port_dirty_[0], "Cross-block output or direct port did not settle");

    ports.inline_value = 1;
    ports.enable = 1;
    ports.inline_state = 1;
    ports.nba_gate = 1;
    model.p_input();
    model.runPublisher(publications[0].publisher);
    expect(model.need_output_ && model.output_dirty_[0] == 8, "Compute value publication");
    model.fire();
    model.runPublisher(publications[6].publisher);
    expect(model.output_dirty_[0] == 12, "Compute state publication");
    model.eval();
    expect(ports.via_compute && ports.inline_state_out && !ports.nba_gate_out, "Compute output imports");
    model.p_nba(true);
    expect(model.need_output_ && model.output_dirty_[0] == 4, "NBA state publication");
    model.eval();
    expect(ports.nba_gate_out, "NBA output import");

    ports.event_state = 1;
    model.p_input();
    model.runPublisher(publications[8].publisher);
    expect(model.need_event_ && model.need_output_ && model.event_dirty_[0] == 2 &&
           model.output_dirty_[0] == 512, "Changed state did not wake both phases");
    // Check the same write before sampling the edge, which schedules pulse clearing.
    auto unchanged = model;
    unchanged.need_event_ = unchanged.need_output_ = false;
    unchanged.event_dirty_[0] = unchanged.output_dirty_[0] = 0;
    unchanged.runPublisher(publications[8].publisher);
    expect(!unchanged.need_event_ && !unchanged.need_output_ &&
           !unchanged.event_dirty_[0] && !unchanged.output_dirty_[0], "Unchanged state dirtied a reader");
    model.eval();
    expect(ports.state_out, "Missing changed state output");

    constexpr auto decoder = slot(publisherWord, 23);
    model.runPublisher(decoder);
    expect(!model.need_output_, "Unchanged decoder woke Output");
    ports.select_row = 1;
    model.p_input();
    model.runPublisher(decoder);
    expect(model.need_output_ && model.output_dirty_[0] == 24, "Decoder must wake both changed rows");
    model.eval();
    expect(!ports.d0 && ports.d1, "Decoder port batches did not settle");
    ports.fixed = 0;
    model.init();
    model.eval();
    expect(ports.fixed && !ports.chain && ports.d0 && !ports.d1 && !model.need_output_,
           "init failed to republish Output from reset inputs");
}

template <class Model>
void checkResult(const Model& model, bool again, const Words& active, bool expectedAgain, bool needEvent,
                 std::string_view context)
{
    if (model.active_ != active || again != expectedAgain || model.need_event_ != needEvent)
        throw std::runtime_error(std::string(context) + " wrong (active, again, need_event)");
}

void checkWriteRunFlush()
{
    for (const bool enable : {false, true}) {
        WriteRunContinuation model;
        model.model_.enable = enable;
        model.model_.private_0 = model.model_.private_4 = true;
        model.model_.public_1 = model.model_.prefix = true;
        model.p_input();
        model.active_.fill(0);
        model.runPublisher(slot(publisherWord, 24));
        expect(model.flushes == unsigned(enable) && model.active_.back() == (enable ? 17 : 0),
               "A disabled write run must skip the activity RMW, an enabled run must flush both changes");
        model.active_.fill(0);
        model.runPublisher(slot(publisherWord, 25));
        expect(model.flushes == 1 + unsigned(enable) && model.active_.back() == (enable ? 34 : 32),
               "A persistent prefix must publish even when all following writes are disabled");
    }
}

template <class Model>
void checkComputePublications()
{
    for (std::size_t index = 0; index < publications.size(); ++index) {
        const auto& publication = publications[index];
        for (const bool changed : {false, true}) {
            for (const bool oldTop : {false, true}) {
                for (const bool oldGate : {false, true}) {
                    for (const bool oldForward : {false, true}) {
                        Model model;
                        model.model_.enable = 1;
                        model.setSource(index, changed, false);
                        model.p_input();
                        expect(!model.need_event_, "A publication data input is not a direct Event source");
                        auto expected = Words{};
                        bool expectedAgain = false;
                        for (std::size_t word = 0; word < wordCount; ++word) {
                            const auto targets = publication.targets[word];
                            const auto top = word <= publisherWord ? targets & topBack : 0;
                            const auto gate = word <= publisherWord ? targets & gateBack : 0;
                            const auto forward = targets & ~(top | gate);
                            model.active_[word] = (oldTop ? top : 0) |
                                (oldGate ? gate : 0) | (oldForward ? forward : 0);
                            expected[word] = model.active_[word] | (changed ? targets : 0);
                            expectedAgain |= changed && !oldTop && top != 0;
                        }
                        const auto again = model.runPublisher(publication.publisher);
                        checkResult(model, again, expected, expectedAgain, changed && publication.resample,
                                    publication.name);
                    }
                }
            }
        }
    }
}

template <class Model>
void checkNbaPublications(bool observable)
{
    for (std::size_t index = 0; index < nbaPublications.size(); ++index) {
        const auto& publication = nbaPublications[index];
        for (const bool hasEvent : {false, true}) {
            for (const bool changed : {false, true}) {
                for (const bool oldTop : {false, true}) {
                    for (const bool oldGate : {false, true}) {
                        Model model;
                        model.fire();
                        model.model_.enable = 1;
                        model.setSource(index, changed, true);
                        model.p_input();
                        const bool writes = changed && (hasEvent || publication.latch);
                        auto expected = Words{};
                        bool expectedAgain = false;
                        for (std::size_t word = 0; word < wordCount; ++word) {
                            const auto targets = publication.targets[word];
                            const auto top = targets & (topBack | topForward);
                            const auto gate = targets & (gateBack | gateForward);
                            model.active_[word] = (oldTop ? top : 0) | (oldGate ? gate : 0);
                            expected[word] = model.active_[word] | (writes ? targets : 0);
                            expectedAgain |= writes && !oldTop && top != 0;
                        }
                        const auto again = model.p_nba(hasEvent);
                        checkResult(model, again, expected, expectedAgain,
                                    (writes && publication.resample) || (hasEvent && observable), publication.name);
                    }
                }
            }
        }
    }
}

template <class Model>
void checkSourcesAndCalls(bool observable)
{
    Model model;
    model.runtime_.beginEval();
    model.model_.plain = 1;
    model.p_input();
    checkResult(model, false, {topBack}, false, false, "p_input ordinary publication");
    model.active_.fill(0);
    model.nonempty_.fill(0);
    model.p_input();
    checkResult(model, false, {}, false, false, "p_input unchanged ordinary input");
    model.p_event();
    expect(!model.pulse(), "Initial low clock must establish an inactive history");
    model.runtime_.endEval();
    model.runtime_.beginEval();
    model.model_.clock = 1;
    model.p_input();
    checkResult(model, false, {}, false, true, "p_input direct Event source");
    model.p_input();
    checkResult(model, false, {}, false, true, "p_input preserves pending Event work");
    const auto pendingAgain = model.p_nba(false);
    checkResult(model, pendingAgain, {}, false, true, "p_nba preserves pending Event work");

    model.need_event_ = false;
    model.p_event();
    expect(model.pulse(), "The first rising edge must deliver a pulse");
    model.active_.fill(0);
    model.nonempty_.fill(0);
    const auto callMask = 1ULL << (callSlot % wordBits);
    auto pending = Words{};
    pending[publisherWord] = callMask;
    model.activateWord(publisherWord, callMask);
    bool again = model.p_compute(false);
    checkResult(model, again, pending, false, false, "gated call with stale pulse");
    expect(model.runtime_.calls == 0, "A gated call must skip a stale pulse");

    model.model_.enable = 1;
    model.p_input();
    again = model.p_compute(true);
    checkResult(model, again, pending, false, false, "gated call self reactivation");
    expect(model.runtime_.calls == 1, "The enabled edge call must execute once");

    again = model.p_nba(true);
    checkResult(model, again, pending, false, observable, "observable pulse confirmation");
    if (observable) {
        model.need_event_ = false;
        model.p_event();
        expect(!model.pulse(), "The confirmation Event pass must clear the sampled pulse");
        model.active_ = pending;
        again = model.p_nba(false);
        checkResult(model, again, pending, false, false, "observable pulse confirmation converges");
    }
    model.runtime_.endEval();
}

template <class Model>
void checkModel(std::string_view name, bool observable = false)
{
    try {
        checkComputePublications<Model>();
        checkNbaPublications<Model>(observable);
        checkSourcesAndCalls<Model>(observable);
    } catch (const std::runtime_error& error) {
        throw std::runtime_error(std::string(name) + ": " + error.what());
    }
}
} // namespace

void testGrhsimEventContinuation()
{
    checkMaskedWord<35, ScalarWord, MaskedWord>();
    checkMaskedWord<5, ScalarShift, PackedShift>();
#if defined(__BITINT_MAXWIDTH__) && __BITINT_MAXWIDTH__ >= 2048
    checkWideShift<164, true, ScalarWideLeft, PackedWideLeft>();
    checkWideShift<110, false, ScalarWideRight, PackedWideRight>();
#endif
    checkStickyEntries();
    checkDemandChain();
    checkWriteRanges();
    checkWriteRunFlush();
    checkDirtyCones();
    checkModel<MemberWordContinuation>("member activity word");
    checkModel<LocalWordContinuation>("local activity word");
    checkModel<ObservablePulseContinuation>("observable Event pulse", true);
    std::cout << "R15 compiled continuation matrix: "
              << 3 * (publications.size() + nbaPublications.size()) * 16
              << " publication cases plus input, call and pulse confirmation\n";
}
