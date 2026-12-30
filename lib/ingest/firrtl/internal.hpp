#ifndef WOLVRIX_INGEST_FIRRTL_INTERNAL_HPP
#define WOLVRIX_INGEST_FIRRTL_INTERNAL_HPP

#include "ingest/firrtl_syntax.hpp"

#include <deque>
#include <exception>
#include <mutex>
#include <stdexcept>

namespace wolvrix::lib::ingest::firrtl {

namespace detail {
class InterfaceSummary;
struct ParsedModuleCache {
    void parseLocked(const Source& source, std::size_t module);
    std::mutex mutex;
    bool parsed = false;
    bool fullResetApplied = false;
    std::shared_ptr<ModuleBody> body;
    std::vector<IngestDiagnostic> diagnostics;
    bool summarized = false;
    std::vector<std::string> summaryLayers;
    std::shared_ptr<const InterfaceSummary> summary;
    std::exception_ptr summaryFailure;
};
struct SharedModuleResult {
    std::shared_ptr<const Source> source;
    std::shared_ptr<const ModuleBody> sharedBody;
    std::vector<IngestDiagnostic> diagnostics;
    bool success() const noexcept;
};
// Production callers borrow the cached AST; the public parseModule API keeps
// returning an owning compatibility copy.
SharedModuleResult parseSharedModule(std::shared_ptr<const Source> source, std::size_t module);
SharedModuleResult parseUncachedModule(std::shared_ptr<const Source> source, std::size_t module);
std::shared_ptr<ParsedModuleCache> moduleCache(const Source& source, std::size_t module);
std::shared_ptr<const ModuleBody> releaseParsedModule(const Source& source, std::size_t module);

// Owned strings back the port names and expression views of all lazy parses.
struct WiringConnect {
    std::string sink;
    std::string source;
    Range range;
};
struct ModuleWiring {
    std::deque<std::string> ports;
    std::vector<WiringConnect> connects;
};
void planWiring(const std::shared_ptr<Source>& source);
void applyWiring(const Source& source, std::size_t module, ModuleBody& body);

enum class FullResetKind { None, Sync, Async };
struct FullResetConnect {
    std::string instance;
    std::string port;
    std::string driver; // Empty connects a constant zero of driverKind.
    FullResetKind driverKind = FullResetKind::None;
    Range range;
};
struct ModuleFullReset {
    FullResetKind kind = FullResetKind::None;
    std::string signal;
    Range range;
    bool addedPort = false;
    bool root = false;
    std::vector<FullResetConnect> childConnects;
};
const ModuleFullReset* findFullReset(const Source& source, std::size_t module);
void applyFullReset(const Source& source, std::size_t module, ModuleBody& body);

struct ChoiceDomain {
    unsigned width;
    std::unordered_map<std::string_view, uint64_t> cases;
};
using ChoicePorts = std::map<std::string_view, std::string_view>;
using ChoiceTargets = std::map<std::string_view, std::string_view>;
struct ChoiceValue {
    std::string_view domain;
    std::string_view input;
    std::string_view literal;
};
struct ChoiceInstance {
    Range range;
    std::string_view target;
    std::map<std::string_view, ChoiceValue> bindings;
    ChoiceValue selector;
    ChoiceTargets alternatives;
};
using ChoicePlan = std::map<std::string_view, ChoiceInstance>;
void specializeChoices(Source::Impl& source, const std::map<std::string_view, ChoicePlan>& plans);
}

struct Source::Impl {
    std::filesystem::path path;
    std::string unit;
    std::string storage;
    const char* mapped = nullptr;
    uint64_t mappedSize = 0;
    std::string_view text;
    std::string_view version;
    std::string_view circuit;
    std::string_view annotations;
    Arena arena;
    std::vector<Module> modules;
    std::unordered_map<std::string_view, detail::ChoiceDomain> choiceDomains;
    std::unordered_map<std::string_view, detail::ChoicePorts> choicePorts;
    std::unordered_map<std::string_view, detail::ChoiceTargets> choiceTargets;
    std::map<std::string, std::string_view, std::less<>> choiceOrigins;
    std::unordered_map<std::size_t, detail::ModuleWiring> wiring;
    mutable std::unordered_map<std::size_t, detail::ModuleFullReset> fullResets;
    std::vector<Layer> layers;
    std::vector<TypeAlias> aliases;
    std::vector<Formal> formals;
    std::unordered_map<std::string_view, std::size_t> moduleNames;
    // Workers parse independent modules once, then reuse their inference
    // summaries and ASTs. Each slot has its own lock for lazy callers.
    mutable std::mutex parsedModulesMutex;
    mutable std::vector<std::shared_ptr<detail::ParsedModuleCache>> parsedModules;
    ~Impl();
};

namespace detail {
// Borrows range.info or the immutable Source text; callers own any cached copy.
std::string_view sourceInfoAt(const Source& source, Range range);

inline constexpr std::size_t kMaxErrors = 32;
inline constexpr std::size_t kMaxNesting = 256;

struct Access {
    static Source::Impl& get(Source& source) { return *source.impl_; }
    static const Source::Impl& get(const Source& source) { return *source.impl_; }
};

enum class TokenKind { Word, LiteralId, Number, String, RawString, Info, Annotation,
                       Symbol, Newline, Indent, Dedent, End };
struct Token {
    TokenKind kind = TokenKind::End;
    std::string_view text;
    Range range;
};
struct Error : std::runtime_error {
    Range range;
    Error(Range range, const std::string& message) : std::runtime_error(message), range(range) {}
};

class Lexer {
public:
    explicit Lexer(std::string_view text, uint64_t begin = 0, uint64_t end = UINT64_MAX,
                   uint64_t line = 1, uint64_t baseIndent = 0);
    const Token& peek();
    Token take();
    // Resume the circuit lexer after a byte-indexed module, preserving its
    // enclosing indentation stack without lexing any module body tokens.
    void skipTo(uint64_t begin, uint64_t line) {
        cursor_ = begin; line_ = line; column_ = 1;
        lineStart_ = true; lineContent_ = false;
        groups_.clear(); pending_.clear(); lookahead_.reset();
    }
private:
    Token next();
    Token token(TokenKind kind, uint64_t start, uint64_t line, uint64_t column) const;
    void advance();
    void jsonValue(std::size_t depth);
    void jsonSpace();
    void jsonString();
    [[noreturn]] void error(const std::string& message);
    std::string_view text_;
    uint64_t cursor_, end_, line_, column_ = 1;
    bool lineStart_ = true;
    bool lineContent_ = false;
    std::vector<uint64_t> indents_;
    std::vector<char> groups_;
    std::deque<Token> pending_;
    std::optional<Token> lookahead_;
};

bool identifier(std::string_view text, bool literal = false);
bool integer(std::string_view text, bool radix = false);
int64_t integer64(const Token& token, bool nonnegative = false);
IngestDiagnostic diagnostic(const Source& source, const Error& error, std::string_view module = {});
IndexResult index(std::unique_ptr<Source::Impl> impl, const FirrtlOptions& options);

} // namespace detail
} // namespace wolvrix::lib::ingest::firrtl
#endif
