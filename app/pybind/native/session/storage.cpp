#include "native/session/storage.hpp"

#include "ingest/sv.hpp"

#include <cctype>
#include <fstream>
#include <string>

namespace wolvrix::app::pybind
{

    void destroySessionCapsule(PyObject *capsule)
    {
        auto *handle = static_cast<SessionHandle *>(PyCapsule_GetPointer(capsule, kSessionCapsuleName));
        delete handle;
    }

    SessionHandle *getSessionHandle(PyObject *capsule)
    {
        return static_cast<SessionHandle *>(PyCapsule_GetPointer(capsule, kSessionCapsuleName));
    }

    PyObject *makeSessionCapsule()
    {
        auto *handle = new SessionHandle();
        return PyCapsule_New(handle, kSessionCapsuleName, destroySessionCapsule);
    }

    bool readFileText(const std::string &path, std::string &out, std::string &error)
    {
        std::ifstream input(path, std::ios::binary);
        if (!input)
        {
            error = "open failed: " + path;
            return false;
        }
        input.seekg(0, std::ios::end);
        const std::streamoff endPos = input.tellg();
        if (endPos <= 0)
        {
            error = "empty file: " + path;
            return false;
        }
        out.resize(static_cast<std::size_t>(endPos));
        input.seekg(0, std::ios::beg);
        input.read(out.data(), static_cast<std::streamsize>(out.size()));
        if (!input || static_cast<std::size_t>(input.gcount()) != out.size())
        {
            error = "read failed: " + path;
            return false;
        }
        if (out.empty())
        {
            error = "empty file: " + path;
            return false;
        }
        return true;
    }

    std::vector<wolvrix::lib::core::Diagnostic> singleDiagnostic(
        wolvrix::lib::core::DiagnosticKind kind,
        std::string message,
        std::string passName,
        std::string context)
    {
        std::vector<wolvrix::lib::core::Diagnostic> diagnostics;
        diagnostics.emplace_back(kind, std::move(passName), std::move(message), std::move(context));
        return diagnostics;
    }

    bool sessionHasKey(const SessionHandle &session, std::string_view key)
    {
        const std::string ownedKey(key);
        return session.designs.find(ownedKey) != session.designs.end() ||
               session.nativeValues.find(ownedKey) != session.nativeValues.end() ||
               session.pythonValues.find(ownedKey) != session.pythonValues.end();
    }

    const char *sessionStorageKind(const SessionHandle &session, std::string_view key)
    {
        const std::string ownedKey(key);
        if (session.designs.find(ownedKey) != session.designs.end())
        {
            return "design";
        }
        if (session.nativeValues.find(ownedKey) != session.nativeValues.end())
        {
            return "native";
        }
        if (session.pythonValues.find(ownedKey) != session.pythonValues.end())
        {
            return "python";
        }
        return nullptr;
    }

    std::string sessionValueKind(const SessionHandle &session, std::string_view key)
    {
        const std::string ownedKey(key);
        if (session.designs.find(ownedKey) != session.designs.end())
        {
            return "design";
        }
        if (auto it = session.nativeValues.find(ownedKey); it != session.nativeValues.end())
        {
            return std::string(it->second ? it->second->kind() : std::string_view("opaque"));
        }
        if (auto it = session.pythonValues.find(ownedKey); it != session.pythonValues.end())
        {
            return it->second.kind;
        }
        return {};
    }

    const slang::SourceManager *sessionDesignSourceManager(const SessionHandle &session,
                                                           std::string_view key)
    {
        const std::string ownedKey(key);
        auto it = session.designs.find(ownedKey);
        if (it == session.designs.end())
        {
            return nullptr;
        }
        return wolvrix::lib::ingest::svSourceManager(it->second.sourceOwners);
    }

    wolvrix::lib::core::Design *sessionDesign(SessionHandle &session, std::string_view key)
    {
        const std::string ownedKey(key);
        auto it = session.designs.find(ownedKey);
        if (it == session.designs.end())
        {
            return nullptr;
        }
        return &it->second.design;
    }

    bool ensureSessionInsertable(const SessionHandle &session,
                                 std::string_view key,
                                 bool replace,
                                 std::string &error)
    {
        if (replace) {
            const auto exchange = session.semanticExchanges.find(std::string(key));
            if (exchange != session.semanticExchanges.end() && !exchange->second.empty()) {
                error = "finish the active SemanticNode exchange before replacing its design";
                return false;
            }
        }
        if (key.empty())
        {
            error = "key must be non-empty";
            return false;
        }
        if (!replace && sessionHasKey(session, key))
        {
            error = "session key already exists: " + std::string(key);
            return false;
        }
        return true;
    }

    void sessionEraseKey(SessionHandle &session, std::string_view key)
    {
        const std::string ownedKey(key);
        session.semanticExchanges.erase(ownedKey);
        session.designs.erase(ownedKey);
        session.nativeValues.erase(ownedKey);
        session.pythonValues.erase(ownedKey);
    }

    wolvrix::lib::core::SessionStore cloneSessionStore(
        const wolvrix::lib::core::SessionStore &source)
    {
        wolvrix::lib::core::SessionStore clone;
        for (const auto &[key, slot] : source)
        {
            if (!slot)
            {
                continue;
            }
            clone.insert_or_assign(key, slot->clone());
        }
        return clone;
    }

    bool parseStringList(PyObject *obj, std::vector<std::string> &out, std::string &error)
    {
        if (obj == Py_None)
        {
            return true;
        }
        PyObject *seq = PySequence_Fast(obj, "expected a list of strings");
        if (!seq)
        {
            error = "expected a list of strings";
            return false;
        }
        const Py_ssize_t count = PySequence_Fast_GET_SIZE(seq);
        PyObject **items = PySequence_Fast_ITEMS(seq);
        out.reserve(static_cast<std::size_t>(count));
        for (Py_ssize_t i = 0; i < count; ++i)
        {
            PyObject *item = items[i];
            if (!PyUnicode_Check(item))
            {
                Py_DECREF(seq);
                error = "expected string item in list";
                return false;
            }
            const char *text = PyUnicode_AsUTF8(item);
            if (!text)
            {
                Py_DECREF(seq);
                error = "invalid string item in list";
                return false;
            }
            out.emplace_back(text);
        }
        Py_DECREF(seq);
        return true;
    }

    wolvrix::lib::core::LogLevel parseLogLevel(std::string_view text, bool &ok)
    {
        ok = true;
        std::string lowered(text);
        for (char &ch : lowered)
        {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        if (lowered == "trace")
        {
            return wolvrix::lib::core::LogLevel::Trace;
        }
        if (lowered == "debug")
        {
            return wolvrix::lib::core::LogLevel::Debug;
        }
        if (lowered == "info")
        {
            return wolvrix::lib::core::LogLevel::Info;
        }
        if (lowered == "warn" || lowered == "warning")
        {
            return wolvrix::lib::core::LogLevel::Warn;
        }
        if (lowered == "error")
        {
            return wolvrix::lib::core::LogLevel::Error;
        }
        if (lowered == "off")
        {
            return wolvrix::lib::core::LogLevel::Off;
        }
        ok = false;
        return wolvrix::lib::core::LogLevel::Warn;
    }

    wolvrix::lib::core::JsonPrintMode parseJsonMode(std::string_view text, bool &ok)
    {
        ok = true;
        std::string lowered(text);
        for (char &ch : lowered)
        {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        if (lowered == "compact")
        {
            return wolvrix::lib::core::JsonPrintMode::Compact;
        }
        if (lowered == "pretty")
        {
            return wolvrix::lib::core::JsonPrintMode::Pretty;
        }
        if (lowered == "pretty-compact" || lowered == "pretty_compact")
        {
            return wolvrix::lib::core::JsonPrintMode::PrettyCompact;
        }
        ok = false;
        return wolvrix::lib::core::JsonPrintMode::PrettyCompact;
    }

} // namespace wolvrix::app::pybind
