#include "native/module/methods.hpp"

#include "core/transform.hpp"
#include "ingest/node_attributes.hpp"
#include "native/diagnostics/to_python.hpp"
#include "native/session/storage.hpp"
#include "transform/pass_factory.hpp"

#include <cerrno>
#include <chrono>
#include <iostream>
#include <fstream>
#include <iomanip>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <time.h>
#include <unistd.h>
#include <vector>

namespace wolvrix::app::pybind
{
    namespace {
        std::string jsonQuote(std::string_view value)
        {
            std::ostringstream out;
            out << '"';
            for (const unsigned char character : value) {
                if (character == '\\' || character == '"') out << '\\' << character;
                else if (character < 0x20)
                    out << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                        << unsigned(character) << std::dec;
                else out << character;
            }
            out << '"';
            return out.str();
        }

        double monotonicSeconds()
        {
            struct timespec now;
            if (clock_gettime(CLOCK_MONOTONIC, &now))
                throw std::runtime_error("cannot read native monotonic clock");
            return double(now.tv_sec) + double(now.tv_nsec) / 1e9;
        }

        void sendStageEvent(int fd, std::string_view identity, std::optional<double> wall)
        {
            const double at = monotonicSeconds();
            std::ostringstream out;
            out << identity << ",\"event\":\"" << (wall ? "end" : "start")
                << "\",\"monotonic_s\":" << std::setprecision(17) << at;
            if (wall) out << ",\"wall_s\":" << *wall;
            out << "}\n";
            const std::string record = out.str();
            if (record.size() > 4096)
                throw std::runtime_error("native stage event exceeds pipe record limit");
            ssize_t written;
            do {
                written = write(fd, record.data(), record.size());
            } while (written < 0 && errno == EINTR);
            if (written != static_cast<ssize_t>(record.size()))
                throw std::runtime_error("cannot write native stage event");
        }

        void configureManager(wolvrix::lib::core::PassManager& manager,
                              SessionHandle& session, wolvrix::lib::core::LogLevel level, bool keepDeclared)
        {
            auto& options = manager.options();
            wolvrix::lib::ingest::node::configureRetention(options);
            options.logLevel = level;
            options.keepDeclaredSymbols = keepDeclared;
            options.session = &session.nativeValues;
            if (level != wolvrix::lib::core::LogLevel::Off)
                options.logSink = [](wolvrix::lib::core::LogLevel, std::string_view tag, std::string_view message) {
                    std::string out;
                    if (!tag.empty()) { out.append(tag); out.append(": "); }
                    out.append(message);
                    std::cerr << out << '\n';
                };
        }
    }

    PyObject *py_session_run_pass(PyObject * /*self*/, PyObject *args, PyObject *kwargs)
    {
        PyObject *sessionObj = nullptr;
        const char *passName = nullptr;
        const char *designKey = nullptr;
        PyObject *passArgsObj = Py_None;
        int dryrun = 0;
        const char *logLevelText = "warn";
        int keepDeclaredSymbols = -1;
        const char *timingOutput = nullptr;
        int stageEventFd = -1;
        const char *stageRunId = nullptr, *stageInstance = nullptr, *stageBoundary = nullptr;
        static const char *kwlist[] = {"session", "name", "design", "args", "dryrun", "log_level",
                                       "keep_declared_symbols", "timing_output", "stage_event_fd",
                                       "stage_event_run_id", "stage_event_instance", "stage_event_boundary", nullptr};
        if (!PyArg_ParseTupleAndKeywords(args, kwargs, "Oss|Opspzizzz", const_cast<char **>(kwlist),
                                         &sessionObj, &passName, &designKey, &passArgsObj, &dryrun, &logLevelText,
                                         &keepDeclaredSymbols, &timingOutput, &stageEventFd,
                                         &stageRunId, &stageInstance, &stageBoundary))
        {
            return nullptr;
        }
        if ((stageEventFd != -1 || stageRunId || stageInstance || stageBoundary) &&
            (stageEventFd < 0 || !stageRunId || !*stageRunId || !stageInstance || !*stageInstance ||
             !stageBoundary || !*stageBoundary))
        {
            PyErr_SetString(PyExc_ValueError, "stage event pipe and all identities are required together");
            return nullptr;
        }
        SessionHandle *session = getSessionHandle(sessionObj);
        if (!session)
        {
            return nullptr;
        }
        if (!passName || passName[0] == '\0')
        {
            PyErr_SetString(PyExc_ValueError, "pass name must be non-empty");
            return nullptr;
        }
        if (keepDeclaredSymbols < 0)
        {
            const std::string_view name(passName);
            keepDeclaredSymbols = (name == "dead-code-elim" || name == "split-static-array" ||
                                   name == "expr-opt" || name == "used-bits" || name == "split-nodes" ||
                                   name == "constant-analysis" || name == "alias-analysis" ||
                                   name == "pattern-detect" || name == "common-expr") ? 0 : 1;
        }
        auto *design = sessionDesign(*session, designKey);
        if (!design)
        {
            PyErr_Format(PyExc_KeyError, "design key not found: %s", designKey);
            return nullptr;
        }

        bool ok = false;
        const wolvrix::lib::core::LogLevel logLevel = parseLogLevel(logLevelText, ok);
        if (!ok)
        {
            PyErr_SetString(PyExc_ValueError, "unknown log_level");
            return nullptr;
        }

        std::vector<std::string> passArgsStorage;
        std::string error;
        if (!parseStringList(passArgsObj, passArgsStorage, error))
        {
            PyErr_SetString(PyExc_ValueError, error.c_str());
            return nullptr;
        }
        std::vector<std::string_view> passArgs;
        passArgs.reserve(passArgsStorage.size());
        for (const auto &arg : passArgsStorage)
        {
            passArgs.emplace_back(arg);
        }

        auto pass = wolvrix::lib::transform::makePass(passName, passArgs, error);
        if (!pass)
        {
            PyErr_SetString(PyExc_ValueError, error.c_str());
            return nullptr;
        }

        wolvrix::lib::core::PassDiagnostics diagnostics;
        wolvrix::lib::core::PassManager manager;
        configureManager(manager, *session, logLevel, keepDeclaredSymbols != 0);
        auto &options = manager.options();
        options.session = dryrun ? nullptr : &session->nativeValues;
        if (stageEventFd >= 0)
        {
            const std::string identity = "{\"schema\":\"wolvrix.f35.stage-event.v1\",\"run_id\":" +
                jsonQuote(stageRunId) + ",\"logical_instance\":" + jsonQuote(stageInstance) +
                ",\"input_boundary\":" + jsonQuote(stageBoundary);
            options.passTimingSink = [stageEventFd, identity](std::optional<double> wall) {
                sendStageEvent(stageEventFd, identity, wall);
            };
        }
        manager.addPass(std::move(pass));

        wolvrix::lib::core::PassManagerResult result;
        try
        {
            if (dryrun)
            {
                wolvrix::lib::core::Design tempDesign = design->clone();
                auto tempSession = cloneSessionStore(session->nativeValues);
                options.session = &tempSession;
                result = manager.run(tempDesign, diagnostics);
            }
            else
            {
                result = manager.run(*design, diagnostics);
            }
        }
        catch (const std::exception &exception)
        {
            PyErr_SetString(PyExc_RuntimeError, exception.what());
            return nullptr;
        }

        if (timingOutput)
        {
            std::ofstream output(timingOutput, std::ios::app);
            output << std::setprecision(17);
            for (std::size_t i = 0; i < result.stages.size(); ++i)
            {
                const auto &stage = result.stages[i];
                // Factory pass IDs are fixed ASCII identifiers.
                output << "{\"schema\":\"grh-stage-timing.v1\",\"stage\":\"" << stage.pass
                       << "\",\"pass_instance\":\"" << stage.pass << '#' << i
                       << "\",\"scope\":\"pass\",\"clock\":\"steady_clock\",\"wall_s\":"
                       << stage.wallSeconds << ",\"complete\":" << (result.success ? "true" : "false") << "}\n";
            }
            output.flush();
            if (!output)
            {
                PyErr_SetString(PyExc_RuntimeError, "cannot write native pass timing output");
                return nullptr;
            }
        }
        return makePassActionResult(result.success,
                                    result.changed,
                                    diagnostics.messages(),
                                    sessionDesignSourceManager(*session, designKey));
    }

    PyObject *py_session_run_pass_batch(PyObject* /*self*/, PyObject* args, PyObject* kwargs)
    {
        PyObject* sessionObjects = nullptr;
        PyObject* passArgsObject = Py_None;
        const char *name = nullptr, *designKey = nullptr, *logLevelText = "warn";
        const char *timingPath = nullptr, *eventPath = nullptr, *runId = nullptr, *logicalInstance = nullptr;
        int keepDeclared = 0;
        static const char* keywords[] = {"sessions", "name", "design", "args", "keep_declared_symbols",
            "log_level", "timing_output", "stage_events", "run_id", "logical_instance", nullptr};
        if (!PyArg_ParseTupleAndKeywords(args, kwargs, "Oss|Opsssss", const_cast<char**>(keywords),
                &sessionObjects, &name, &designKey, &passArgsObject, &keepDeclared, &logLevelText,
                &timingPath, &eventPath, &runId, &logicalInstance)) return nullptr;
        const std::string_view passName(name);
        const std::string_view logical = logicalInstance ? logicalInstance : "";
        const char* boundary = nullptr;
        if (passName == "constant-analysis" && logical == "constant-analysis#0") boundary = "Q0";
        if (passName == "dead-code-elim" && logical == "dead-code-elim#2") boundary = "Q1";
        if (passName == "alias-analysis" && logical == "alias-analysis#0") boundary = "R0";
        if (passName == "pattern-detect" && logical == "pattern-detect#0") boundary = "R1";
        if (passName == "common-expr" && logical == "common-expr#0") boundary = "R2";
        if (passName == "dead-code-elim" && logical == "dead-code-elim#3") boundary = "R3";
        if (!boundary) {
            PyErr_SetString(PyExc_ValueError, "native batch pass and logical instance do not match");
            return nullptr;
        }
        if (!*designKey || !timingPath || !*timingPath || !eventPath || !*eventPath || !runId || !*runId ||
            std::string_view(timingPath) == eventPath) {
            PyErr_SetString(PyExc_ValueError, "native F33 batch requires distinct evidence paths and non-empty identities");
            return nullptr;
        }
        bool validLevel = false;
        const auto level = parseLogLevel(logLevelText, validLevel);
        if (!validLevel) { PyErr_SetString(PyExc_ValueError, "unknown log_level"); return nullptr; }
        std::vector<std::string> argumentStorage;
        std::string error;
        if (!parseStringList(passArgsObject, argumentStorage, error)) {
            PyErr_SetString(PyExc_ValueError, error.c_str()); return nullptr;
        }
        std::vector<std::string_view> arguments;
        arguments.reserve(argumentStorage.size());
        for (const auto& argument : argumentStorage) arguments.push_back(argument);
        PyObject* sequence = PySequence_Fast(sessionObjects, "native F33 batch sessions must be a sequence");
        if (!sequence) return nullptr;
        const auto count = PySequence_Fast_GET_SIZE(sequence);
        if (count < 1 || count > 256) {
            Py_DECREF(sequence);
            PyErr_SetString(PyExc_ValueError, "native F33 batch requires 1..256 sessions"); return nullptr;
        }
        struct Member {
            SessionHandle* session;
            wolvrix::lib::core::Design* design;
            std::unique_ptr<wolvrix::lib::core::PassManager> manager;
            wolvrix::lib::core::PassDiagnostics diagnostics;
            wolvrix::lib::core::PassManagerResult result;
        };
        std::vector<std::unique_ptr<Member>> members;
        members.reserve(static_cast<std::size_t>(count));
        std::set<SessionHandle*> handles;
        std::set<wolvrix::lib::core::Design*> designs;
        try {
            for (Py_ssize_t index = 0; index < count; ++index) {
                auto* session = getSessionHandle(PySequence_Fast_GET_ITEM(sequence, index));
                if (!session) { Py_DECREF(sequence); return nullptr; }
                auto* design = sessionDesign(*session, designKey);
                if (!design) {
                    PyErr_Format(PyExc_KeyError, "design key not found in batch member %zd: %s", index, designKey);
                    Py_DECREF(sequence); return nullptr;
                }
                if (!handles.insert(session).second || !designs.insert(design).second) {
                    PyErr_SetString(PyExc_ValueError, "native F33 batch sessions/designs must be distinct");
                    Py_DECREF(sequence); return nullptr;
                }
                auto pass = wolvrix::lib::transform::makePass(name, arguments, error);
                if (!pass) {
                    PyErr_SetString(PyExc_ValueError, error.c_str()); Py_DECREF(sequence); return nullptr;
                }
                auto member = std::make_unique<Member>();
                member->session = session;
                member->design = design;
                member->manager = std::make_unique<wolvrix::lib::core::PassManager>();
                configureManager(*member->manager, *session, level, keepDeclared != 0);
                member->manager->addPass(std::move(pass));
                members.push_back(std::move(member));
            }
            // Open both outputs before the native pass-entry event. Evidence
            // creation failure must not masquerade as pass execution.
            std::ofstream events(eventPath, std::ios::app), timing(timingPath, std::ios::app);
            if (!events || !timing) throw std::runtime_error("cannot open native F33 batch evidence outputs");
            const auto event = [&](const char* kind, double at, double wall) {
                events << std::setprecision(17) << "{\"engine\":\"grh\",\"run_id\":" << jsonQuote(runId)
                       << ",\"logical_instance\":" << jsonQuote(logicalInstance)
                       << ",\"input_boundary\":\"" << boundary
                       << "\",\"batch_count\":" << count << ",\"event\":" << jsonQuote(kind)
                       << ",\"monotonic_s\":" << at;
                if (std::string_view(kind) == "end") events << ",\"wall_s\":" << wall;
                events << "}\n";
                events.flush();
                if (!events) throw std::runtime_error("cannot write native F33 batch event");
            };
            event("start", monotonicSeconds(), 0);
            bool success = true, changed = false;
            const auto started = std::chrono::steady_clock::now();
            for (auto& member : members) {
                member->result = member->manager->run(*member->design, member->diagnostics);
                success = success && member->result.success;
                changed = changed || member->result.changed;
                if (member->result.success && (member->result.stages.size() != 1 ||
                    member->result.stages.front().pass != passName))
                    throw std::runtime_error("native F33 batch member did not produce its unique pass timer");
                if (!success) break;
            }
            const auto finished = std::chrono::steady_clock::now();
            const double endedAt = monotonicSeconds();
            const double wall = std::chrono::duration<double>(finished - started).count();
            // Failure leaves the entered stage incomplete; its graph batch
            // cannot be published as a successful boundary or timing sample.
            if (success) event("end", endedAt, wall);
            timing << std::setprecision(17) << "{\"schema\":\"grh-stage-timing.v1\",\"stage\":" << jsonQuote(name)
                   << ",\"pass_instance\":" << jsonQuote(std::string(name) + "#0")
                   << ",\"scope\":\"pass\",\"clock\":\"steady_clock\",\"wall_s\":" << wall
                   << ",\"batch_count\":" << count << ",\"complete\":" << (success ? "true" : "false")
                   << ",\"native_member_times_s\":[";
            double nativeSum = 0;
            bool first = true;
            for (const auto& member : members) {
                if (member->result.stages.empty()) continue;
                const auto seconds = member->result.stages.front().wallSeconds;
                if (!first) timing << ',';
                first = false;
                timing << seconds;
                nativeSum += seconds;
            }
            timing << "],\"native_sum_s\":" << nativeSum << "}\n";
            timing.flush();
            if (!timing) throw std::runtime_error("cannot write native F33 batch timing");
            PyObject* diagnosticList = PyList_New(0);
            if (!diagnosticList) { Py_DECREF(sequence); return nullptr; }
            for (const auto& member : members) {
                PyObject* action = makePassActionResult(member->result.success, member->result.changed,
                    member->diagnostics.messages(), sessionDesignSourceManager(*member->session, designKey));
                if (!action) { Py_DECREF(diagnosticList); Py_DECREF(sequence); return nullptr; }
                PyObject* diagnostics = PyTuple_GET_ITEM(action, 2);
                const auto extended = PyList_SetSlice(diagnosticList, PyList_GET_SIZE(diagnosticList),
                    PyList_GET_SIZE(diagnosticList), diagnostics);
                Py_DECREF(action);
                if (extended < 0) { Py_DECREF(diagnosticList); Py_DECREF(sequence); return nullptr; }
            }
            PyObject* result = PyTuple_New(3);
            if (!result) { Py_DECREF(diagnosticList); Py_DECREF(sequence); return nullptr; }
            PyTuple_SET_ITEM(result, 0, PyBool_FromLong(success));
            PyTuple_SET_ITEM(result, 1, PyBool_FromLong(changed));
            PyTuple_SET_ITEM(result, 2, diagnosticList);
            Py_DECREF(sequence);
            return result;
        } catch (const std::exception& exception) {
            Py_DECREF(sequence);
            PyErr_SetString(PyExc_RuntimeError, exception.what());
            return nullptr;
        }
    }

    PyObject *py_list_passes(PyObject * /*self*/, PyObject * /*args*/)
    {
        const auto passes = wolvrix::lib::transform::availableTransformPasses();
        PyObject *list = PyList_New(static_cast<Py_ssize_t>(passes.size()));
        if (!list)
        {
            return nullptr;
        }
        for (std::size_t i = 0; i < passes.size(); ++i)
        {
            PyObject *item = PyUnicode_FromString(passes[i].c_str());
            if (!item)
            {
                Py_DECREF(list);
                return nullptr;
            }
            PyList_SET_ITEM(list, static_cast<Py_ssize_t>(i), item);
        }
        return list;
    }

} // namespace wolvrix::app::pybind
