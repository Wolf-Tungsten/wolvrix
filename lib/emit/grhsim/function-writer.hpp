#ifndef WOLVRIX_EMIT_GRHSIM_FUNCTION_WRITER_HPP
#define WOLVRIX_EMIT_GRHSIM_FUNCTION_WRITER_HPP

#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace wolvrix::lib::emit::grhsim_detail {

// A structured C++ text writer, not a computation or scheduling representation.
// Scopes are extracted only at statement boundaries. Locals referred to by
// several resulting functions live in that source function's chunkFrame.
// Declaration-heavy indivisible statements can also spill locals to a frame.
struct Code {
    std::string text;
    std::vector<Code> body;
    bool scope = false;
    bool terminal = false;
    std::string comment;
    std::string sourceOperation;
    // Operations folded into this statement still belong to its split helper.
    std::vector<std::string> sourceOperations;
    std::string suffix;
    std::vector<Code> alternative;
    // Single pure scalar assignment whose normalized RHS can be substituted.
    bool foldableAssignment = false;
    static Code line(std::string text, bool terminal = false);
    static Code block(std::string header, std::vector<Code> body);
    static Code conditional(std::string condition, std::vector<Code> yes, std::vector<Code> no);
    static Code doWhile(std::vector<Code> body, std::string condition);
    // Documentation stays attached to the statement and does not affect its
    // line cost, local references, or extraction boundaries.
    static Code commented(Code code, std::string comment);
    std::size_t lines() const;
};

struct Local {
    std::string type;
    std::string name;
    std::string initializer = "{}";
    bool parameter = false;
    std::string comment;
};

// Value-initialize with {} when fields require zero defaults. The explicitly
// defaulted constructor avoids large aggregate expansions. Functions whose
// locals are all assigned before use can instead default-initialize the frame.
std::string writeValueStruct(std::string_view name, const std::vector<Local>& fields);

struct ValueStructLayout {
    std::string declaration;
    std::map<std::string, std::string> references;
    std::vector<Local> physicalFields;
};

// Named stores expose each semantic field as a direct member.
ValueStructLayout writeDirectValueLayout(std::string_view name, const std::vector<Local>& fields);

struct Function {
    std::string name;
    std::string parameters;
    std::string result = "void";
    bool isConst = false;
    std::vector<Local> locals;
    std::vector<Code> body;
    // Only opt out when the producer assigns every local before its use,
    // including across guarded chunks. Explicit initializers still apply.
    bool zeroInitializeLocals = true;
    std::string comment;
    // The producer guarantees that private numeric local addresses never escape
    // their executing part. Single-part declaration spills may then use a local
    // aggregate; shared/repeated locals retain the source-function lifetime.
    bool localizePrivateNumericSpills = false;
    bool splitByLineBudget = true;
    bool budgetByStatements = false;
    bool omitProvenLocalInit = false;
    std::size_t maxLines = 0;
    std::string attributes;
};

struct WrittenFunction {
    std::string name;
    std::string declaration;
    std::string definition;
    // Counts the function itself, excluding documentation before its signature.
    std::size_t lines = 0;
    std::map<std::string, std::string, std::less<>> localReferences;
    std::vector<std::string> operations;
    std::map<std::string, std::string> localTypes;
};

struct WrittenFunctions {
    std::string frameDeclaration;
    std::vector<WrittenFunction> functions;
};

// Local references in Code use @name@. They resolve either to a local or to a
// shared/local frame field after splitting and liveness reach a fixpoint.
// Pass an owned function with std::move to consume its potentially large body.
WrittenFunctions writeFunction(Function function, std::string_view className,
                               std::size_t maxLines, bool inspectionArtifacts = true);

}
#endif
