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

    void task(std::string_view, std::initializer_list<int>) { ++calls; }
};

#include "grhsim_event_continuation_generated.hpp"

void expect(bool ok, std::string_view context)
{
    if (!ok) throw std::runtime_error(std::string(context));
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
    checkModel<MemberWordContinuation>("member activity word");
    checkModel<LocalWordContinuation>("local activity word");
    checkModel<ObservablePulseContinuation>("observable Event pulse", true);
    std::cout << "R15 compiled continuation matrix: "
              << 3 * (publications.size() + nbaPublications.size()) * 16
              << " publication cases plus input, call and pulse confirmation\n";
}
