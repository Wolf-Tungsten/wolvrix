#include "grhsim_event_continuation_cases.hpp"

#include <algorithm>
#include <bit>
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
    void beginEval() {}
    void endEval() {}

    void task(std::string_view, std::initializer_list<int>) { ++calls; }
};

#include "grhsim_event_continuation_generated.hpp"

void expect(bool ok, std::string_view context)
{
    if (!ok) throw std::runtime_error(std::string(context));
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
    model.model_.plain = 1;
    model.p_input();
    checkResult(model, false, {topBack}, false, false, "p_input ordinary publication");
    model.active_.fill(0);
    model.nonempty_.fill(0);
    model.p_input();
    checkResult(model, false, {}, false, false, "p_input unchanged ordinary input");
    model.model_.clock = 1;
    model.p_input();
    checkResult(model, false, {}, false, true, "p_input direct Event source");
    model.p_input();
    checkResult(model, false, {}, false, true, "p_input preserves pending Event work");
    const auto pendingAgain = model.p_nba(false);
    checkResult(model, pendingAgain, {}, false, true, "p_nba preserves pending Event work");

    model.need_event_ = false;
    model.p_event();
    expect(model.pulse(), "The first Event sample must deliver the rising edge");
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
    checkDirtyCones();
    checkModel<MemberWordContinuation>("member activity word");
    checkModel<LocalWordContinuation>("local activity word");
    checkModel<ObservablePulseContinuation>("observable Event pulse", true);
    std::cout << "R15 compiled continuation matrix: "
              << 3 * (publications.size() + nbaPublications.size()) * 16
              << " publication cases plus input, call and pulse confirmation\n";
}
