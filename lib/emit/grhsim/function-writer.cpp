#include "function-writer.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>

namespace wolvrix::lib::emit::grhsim_detail {

Code Code::line(std::string text, bool terminal) {
    if (text.find('\n') != std::string::npos) throw std::invalid_argument("C++ statement contains a newline");
    return {std::move(text), {}, false, terminal, {}, {}, {}, {}, {}};
}
Code Code::block(std::string header, std::vector<Code> body) {
    if (header.find('\n') != std::string::npos) throw std::invalid_argument("C++ scope contains a newline");
    return {std::move(header), std::move(body), true, false, {}, {}, {}, {}, {}};
}
Code Code::conditional(std::string condition, std::vector<Code> yes, std::vector<Code> no) {
    auto code = block("if (" + std::move(condition) + ")", std::move(yes));
    code.alternative = std::move(no);
    return code;
}
Code Code::doWhile(std::vector<Code> body, std::string condition) {
    if (condition.find('\n') != std::string::npos) throw std::invalid_argument("C++ condition contains a newline");
    auto code = block("do", std::move(body));
    code.suffix = " while (" + std::move(condition) + ");";
    return code;
}
Code Code::commented(Code code, std::string comment) {
    code.comment = std::move(comment);
    return code;
}
std::size_t Code::lines() const {
    std::size_t result = scope ? 2 : 1;
    for (const auto& child : body) result += child.lines();
    if (!alternative.empty()) ++result;
    for (const auto& child : alternative) result += child.lines();
    return result;
}

namespace {
using LocalIndex = std::map<std::string, std::size_t, std::less<>>;
using Replacements = std::map<std::string, std::string, std::less<>>;

bool numericSpillType(std::string_view type) {
    if (type.starts_with("std::array<") && type.ends_with('>')) {
        const auto comma = type.rfind(',');
        if (comma == std::string_view::npos || comma <= 11) return false;
        const auto count = type.substr(comma + 1, type.size() - comma - 2);
        return !count.empty() && std::all_of(count.begin(), count.end(), [](char ch) {
            return ch >= '0' && ch <= '9';
        }) && numericSpillType(type.substr(11, comma - 11));
    }
    for (const auto prefix : {std::string_view("unsigned_BitInt("), std::string_view("_BitInt(")}) {
        if (!type.starts_with(prefix) || !type.ends_with(')')) continue;
        const auto width = type.substr(prefix.size(), type.size() - prefix.size() - 1);
        return !width.empty() && std::all_of(width.begin(), width.end(), [](char ch) {
            return ch >= '0' && ch <= '9';
        });
    }
    for (const auto name : {"bool", "char", "signedchar", "unsignedchar", "short", "shortint",
                           "unsignedshort", "unsignedshortint", "int", "unsigned", "unsignedint",
                           "long", "longint", "unsignedlong", "unsignedlongint", "longlong",
                           "longlongint", "unsignedlonglong", "unsignedlonglongint", "float", "double",
                           "std::size_t", "std::ptrdiff_t", "std::uint8_t", "std::uint16_t", "std::uint32_t",
                           "std::uint64_t", "std::int8_t", "std::int16_t", "std::int32_t", "std::int64_t"})
        if (type == name) return true;
    return false;
}

bool partLocalSpill(const Local& local) {
    if (local.parameter || (!local.initializer.empty() && local.initializer != "{}")) return false;
    std::string type;
    type.reserve(local.type.size());
    for (const char ch : local.type) if (ch != ' ' && ch != '\t' && ch != '\n' && ch != '\r') type += ch;
    return numericSpillType(type);
}

std::string valueStruct(std::string_view name, const std::vector<Local>& fields,
                        bool explicitValueInitializers);

// Comments may contain original HDL identifiers and source locations. Keep
// them on one physical line and outside placeholder substitution/preprocessing.
std::string sanitizeComment(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto ch = static_cast<unsigned char>(text[i]);
        if (ch < 32 || ch == 127) result += ' ';
        else if (ch == '@') result += "(at)";
        else if (ch == '\\') result += "\\x5c";
        else if (i + 1 < text.size() &&
                 ((ch == '*' && text[i + 1] == '/') || (ch == '/' && text[i + 1] == '*'))) {
            result += static_cast<char>(ch);
            result += ' ';
        } else result += static_cast<char>(ch);
    }
    const auto first = result.find_first_not_of(' ');
    if (first == std::string::npos) return {};
    const auto last = result.find_last_not_of(' ');
    return result.substr(first, last - first + 1);
}

std::string inlineComment(std::string_view text) {
    const auto comment = sanitizeComment(text);
    return comment.empty() ? std::string{} : " /* " + comment + " */";
}

template<typename Match>
void placeholders(std::string_view text, Match&& match) {
    std::size_t begin = 0;
    while ((begin = text.find('@', begin)) != std::string_view::npos) {
        const auto end = text.find('@', begin + 1);
        if (end == std::string_view::npos) break;
        // Unknown delimiters can overlap the next real placeholder.
        if (match(text.substr(begin + 1, end - begin - 1), begin, end + 1)) begin = end + 1;
        else ++begin;
    }
}

std::string replace(std::string_view text, const Replacements& names) {
    std::string result;
    result.reserve(text.size());
    std::size_t offset = 0;
    placeholders(text, [&](std::string_view name, std::size_t begin, std::size_t end) {
        const auto found = names.find(name);
        if (found == names.end()) return false;
        result.append(text.substr(offset, begin - offset));
        result += found->second;
        offset = end;
        return true;
    });
    result.append(text.substr(offset));
    return result;
}
void render(const std::vector<Code>& body, std::string& output, std::size_t indent,
            const Replacements& names, bool helper, bool returnsValue,
            bool returnControl) {
    for (const auto& statement : body) {
        const auto padding = std::string(indent, ' ');
        if (statement.text == "@__chunk_return_check@") {
            output += padding + "if (chunkFrame.chunk_returned) return" +
                std::string(!helper && returnsValue ? " chunkFrame.chunk_result" : "") +
                ";" + inlineComment(statement.comment) + "\n";
            continue;
        }
        if (helper && returnControl && statement.terminal) {
            if (!statement.text.starts_with("return") || !statement.text.ends_with(';'))
                throw std::invalid_argument("Only structured return statements can cross a chunk boundary");
            if (returnsValue) output += padding + "chunkFrame.chunk_result = " +
                replace(statement.text.substr(6), names) + inlineComment(statement.comment) + "\n";
            output += padding + "chunkFrame.chunk_returned = true;" +
                (returnsValue ? std::string{} : inlineComment(statement.comment)) + "\n" + padding + "return;\n";
            continue;
        }
        output += padding + replace(statement.text, names) + (statement.scope ? " {" : "") +
            inlineComment(statement.comment) + "\n";
        if (statement.scope) {
            render(statement.body, output, indent + 4, names, helper, returnsValue, returnControl);
            if (!statement.alternative.empty()) {
                output += padding + "} else {\n";
                render(statement.alternative, output, indent + 4, names, helper, returnsValue, returnControl);
            }
            output += std::string(indent, ' ') + "}" + replace(statement.suffix, names) + "\n";
        }
    }
}
void references(const Code& statement, const LocalIndex& locals,
                std::set<std::string>& result) {
    const auto localUse = [&](std::string_view name, std::size_t, std::size_t) {
        const auto found = locals.find(name);
        if (found == locals.end()) return false;
        result.insert(found->first);
        return true;
    };
    placeholders(statement.text, localUse);
    placeholders(statement.suffix, localUse);
    for (const auto& child : statement.body) references(child, locals, result);
    for (const auto& child : statement.alternative) references(child, locals, result);
}
void references(const std::vector<Code>& body, const LocalIndex& locals,
                std::set<std::string>& result) {
    for (const auto& statement : body) references(statement, locals, result);
}
bool hasTerminal(const Code& code) {
    return code.terminal || std::any_of(code.body.begin(), code.body.end(), hasTerminal) ||
        std::any_of(code.alternative.begin(), code.alternative.end(), hasTerminal);
}
void operationReferences(const std::vector<Code>& body, std::set<std::string>& result) {
    for (const auto& statement : body) {
        if (!statement.sourceOperation.empty()) result.insert(statement.sourceOperation);
        result.insert(statement.sourceOperations.begin(), statement.sourceOperations.end());
        operationReferences(statement.body, result);
        operationReferences(statement.alternative, result);
    }
}

void foldAdjacentAssignments(std::vector<Code>& body,
                             const std::map<std::string, std::size_t, std::less<>>& uses) {
    constexpr std::size_t maxExpressionBytes = 1024;
    std::size_t retained = 0;
    for (auto& statement : body) {
        foldAdjacentAssignments(statement.body, uses);
        foldAdjacentAssignments(statement.alternative, uses);
        while (retained != 0) {
            auto& producer = body[retained - 1];
            if (!producer.foldableAssignment || statement.scope) break;
            const auto equal = producer.text.find(" = ");
            const auto lhs = std::string_view(producer.text).substr(0, equal);
            const auto used = uses.find(lhs);
            // Count the defining occurrence and the sole use across the entire
            // SuperNode. Only substitute into the immediately following line.
            if (used == uses.end() || used->second != 2) break;
            const auto pos = statement.text.find(lhs);
            if (pos == std::string::npos || statement.text.size() + producer.text.size() > maxExpressionBytes) break;
            const auto rhs = producer.text.substr(equal + 3, producer.text.size() - equal - 4);
            statement.text.replace(pos, lhs.size(), "(" + rhs + ")");
            if (!producer.sourceOperation.empty())
                statement.sourceOperations.push_back(std::move(producer.sourceOperation));
            statement.sourceOperations.insert(statement.sourceOperations.end(),
                std::make_move_iterator(producer.sourceOperations.begin()),
                std::make_move_iterator(producer.sourceOperations.end()));
            --retained;
        }
        if (&body[retained] != &statement) body[retained] = std::move(statement);
        ++retained;
    }
    body.resize(retained);
}

void omitUnneededInitializers(Function& source) {
    LocalIndex indices;
    for (std::size_t i = 0; i < source.locals.size(); ++i) indices.emplace(source.locals[i].name, i);
    std::vector<bool> defined(source.locals.size()), readBeforeWrite(source.locals.size());
    std::vector<std::size_t> definitions;
    const auto define = [&](std::size_t index) {
        if (defined[index]) return;
        defined[index] = true;
        definitions.push_back(index);
    };
    const auto read = [&](std::string_view text) {
        placeholders(text, [&](std::string_view name, std::size_t, std::size_t) {
            const auto found = indices.find(name);
            if (found == indices.end()) return false;
            if (!defined[found->second]) readBeforeWrite[found->second] = true;
            return true;
        });
    };
    const auto walk = [&](auto&& self, const std::vector<Code>& body) -> void {
        for (const auto& statement : body) {
            const std::string_view text = statement.text;
            if (!statement.scope && text.starts_with('@')) {
                const auto tokenEnd = text.find('@', 1);
                if (tokenEnd != std::string_view::npos && text.substr(tokenEnd + 1).starts_with(" = ")) {
                    if (const auto found = indices.find(text.substr(1, tokenEnd - 1)); found != indices.end()) {
                        read(text.substr(tokenEnd + 4));
                        define(found->second);
                        continue;
                    }
                }
            }
            read(text);
            if (!statement.scope) continue;
            const auto before = definitions.size();
            self(self, statement.body);
            read(statement.suffix);
            if (text.empty()) continue;
            const bool joinsBothArms = text.starts_with("if (") && !statement.alternative.empty();
            std::vector<std::size_t> firstArm;
            if (joinsBothArms)
                firstArm.assign(definitions.begin() + before, definitions.end());
            while (definitions.size() > before) {
                defined[definitions.back()] = false;
                definitions.pop_back();
            }
            self(self, statement.alternative);
            if (joinsBothArms) {
                std::erase_if(firstArm, [&](auto index) { return !defined[index]; });
                while (definitions.size() > before) {
                    defined[definitions.back()] = false;
                    definitions.pop_back();
                }
                for (const auto index : firstArm) define(index);
            }
        }
    };
    walk(walk, source.body);
    for (std::size_t i = 0; i < source.locals.size(); ++i) {
        auto& local = source.locals[i];
        if (!readBeforeWrite[i] && partLocalSpill(local)) local.initializer.clear();
    }
}
void controlReferences(const std::vector<Code>& body, bool helper, bool returnsValue,
                       bool returnControl, std::set<std::string>& result) {
    for (const auto& statement : body) {
        // These references are emitted directly by render rather than through
        // the ordinary local-placeholder path. Match only its actual branches.
        if (statement.text == "@__chunk_return_check@") {
            result.insert("chunk_returned");
            if (!helper && returnsValue) result.insert("chunk_result");
        } else if (helper && returnControl && statement.terminal) {
            result.insert("chunk_returned");
            if (returnsValue) result.insert("chunk_result");
        } else if (statement.scope) {
            controlReferences(statement.body, helper, returnsValue, returnControl, result);
            controlReferences(statement.alternative, helper, returnsValue, returnControl, result);
        }
    }
}
}

WrittenFunctions writeFunction(Function source, std::string_view className, std::size_t maxLines,
                               bool inspectionArtifacts) {
    if (maxLines < 8) throw std::invalid_argument("max-function-lines must be at least 8 (function/frame/call scaffolding)");
    if (source.budgetByStatements) {
        std::map<std::string, std::size_t, std::less<>> uses;
        for (const auto& local : source.locals) uses.emplace("@" + local.name + "@", 0);
        const auto count = [&](auto&& self, const std::vector<Code>& body) -> void {
            const auto countText = [&](std::string_view text) {
                placeholders(text, [&](std::string_view, std::size_t begin, std::size_t end) {
                    const auto use = uses.find(text.substr(begin, end - begin));
                    if (use == uses.end()) return false;
                    ++use->second;
                    return true;
                });
            };
            for (const auto& statement : body) {
                countText(statement.text);
                countText(statement.suffix);
                self(self, statement.body);
                self(self, statement.alternative);
            }
        };
        count(count, source.body);
        foldAdjacentAssignments(source.body, uses);
    }
    if (source.omitProvenLocalInit && source.zeroInitializeLocals) omitUnneededInitializers(source);
    const bool returnsValue = source.result != "void" && !source.result.empty();
    bool returnControl = false;
    struct Part {
        std::string name;
        std::vector<Code> body;
        bool repeated = false;
        std::set<std::string> sourceOperations;
    };
    std::vector<Part> parts;
    parts.push_back({source.name, std::move(source.body)});
    const std::string frameType = "chunkFrame_" + source.name;
    std::vector<std::set<std::string>> refs;
    std::vector<std::set<std::string>> localFrameRefs;
    std::set<std::string> shared, forcedFrame;
    LocalIndex localIndex;
    std::vector<std::size_t> sharedParameters;
    const auto analyze = [&] {
        refs.assign(parts.size(), {}); shared.clear();
        localFrameRefs.assign(parts.size(), {});
        localIndex.clear(); sharedParameters.clear();
        for (std::size_t i = 0; i < source.locals.size(); ++i) localIndex.emplace(source.locals[i].name, i);
        struct Usage { std::size_t count = 0, part = 0; };
        std::map<std::string, Usage> usage;
        for (std::size_t i = 0; i < parts.size(); ++i) {
            references(parts[i].body, localIndex, refs[i]);
            for (const auto& name : refs[i]) {
                auto& item = usage[name];
                ++item.count;
                item.part = i;
            }
        }
        for (const auto& local : source.locals)
            if (usage[local.name].count > 1 || (local.parameter && !refs[0].contains(local.name) && usage[local.name].count))
                shared.insert(local.name);
        // A helper extracted from a loop can execute repeatedly. A local
        // initialized by the root must retain its value between these calls,
        // even when all textual references landed in just that helper.
        for (std::size_t i = 1; i < parts.size(); ++i) if (parts[i].repeated)
            shared.insert(refs[i].begin(), refs[i].end());
        if (returnControl) {
            shared.insert("chunk_returned");
            if (returnsValue) shared.insert("chunk_result");
        }
        for (const auto& name : forcedFrame) {
            const auto& local = source.locals[localIndex.at(name)];
            const auto& item = usage.at(name);
            if (!source.localizePrivateNumericSpills || shared.contains(name) || item.count != 1 ||
                !partLocalSpill(local)) {
                shared.insert(name);
                continue;
            }
            localFrameRefs[item.part].insert(name);
        }
        for (std::size_t i = 0; i < source.locals.size(); ++i)
            if (source.locals[i].parameter && shared.contains(source.locals[i].name)) sharedParameters.push_back(i);
    };
    const auto statementLines = [&](const auto& self, const Code& statement, bool helper) -> std::size_t {
        std::size_t lines = statement.scope ? 2 : 1;
        if (helper && returnControl && statement.terminal && statement.text != "@__chunk_return_check@")
            lines += returnsValue ? 2 : 1;
        for (const auto& child : statement.body) lines += self(self, child, helper);
        if (!statement.alternative.empty()) ++lines;
        for (const auto& child : statement.alternative) lines += self(self, child, helper);
        return lines;
    };
    const auto cost = [&](std::size_t index) {
        std::size_t lines = 3;
        if (index == 0 && !shared.empty()) ++lines;
        if (index == 0) lines += sharedParameters.size();
        if (!localFrameRefs[index].empty()) ++lines;
        if (!source.budgetByStatements) for (const auto& name : refs[index])
            if (!shared.contains(name) && !localFrameRefs[index].contains(name) &&
                !source.locals[localIndex.at(name)].parameter) ++lines;
        for (const auto& statement : parts[index].body) lines += statementLines(statementLines, statement, index != 0);
        return lines;
    };
    for (;;) {
        analyze();
        std::vector<std::size_t> oversized;
        for (std::size_t index = 0; index < parts.size(); ++index)
            if (cost(index) > maxLines) oversized.push_back(index);
        if (oversized.empty()) break;
        // Splitting only adds part boundaries. Existing shared locals stay
        // shared, so this pass can conservatively split all oversized parts
        // before recomputing references for the whole function.
        for (const auto index : oversized) {
            // Moving an indivisible statement cannot reduce its declarations.
            // Group those locals once, then recompute liveness before deciding
            // whether their aggregate needs the source-function lifetime.
            std::set<std::string> privateLocals;
            for (const auto& name : refs[index])
                if (!shared.contains(name) && !localFrameRefs[index].contains(name) &&
                    !source.locals[localIndex.at(name)].parameter)
                    privateLocals.insert(name);
            if (!privateLocals.empty()) {
                bool addLocal = false, addShared = false;
                for (const auto& name : privateLocals) {
                    const bool local = source.localizePrivateNumericSpills && partLocalSpill(source.locals[localIndex.at(name)]);
                    addLocal |= local;
                    addShared |= !local;
                }
                const auto localLine = addLocal && localFrameRefs[index].empty() ? 1u : 0u;
                const auto sharedLine = index == 0 && shared.empty() && addShared ? 1u : 0u;
                if (cost(index) - privateLocals.size() + localLine + sharedLine <= maxLines) {
                    forcedFrame.insert(privateLocals.begin(), privateLocals.end());
                    for (const auto& name : privateLocals) {
                        if (source.localizePrivateNumericSpills && partLocalSpill(source.locals[localIndex.at(name)]))
                            localFrameRefs[index].insert(name);
                        else shared.insert(name);
                    }
                    continue;
                }
            }
            auto& body = parts[index].body;
            // Extract a scope only when it cannot fit in one function. Splitting
            // every small guard first creates a helper per dispatch branch even
            // though ordinary statement batching would satisfy the same budget.
            std::vector<Part> extracted;
            for (auto& scope : body) {
                if (!scope.scope) continue;
                std::set<std::string> used;
                references(scope, localIndex, used);
                std::size_t lines = 3 + statementLines(statementLines, scope, index != 0);
                if (!source.budgetByStatements) for (const auto& name : used)
                    if (!shared.contains(name) && !source.locals[localIndex.at(name)].parameter) ++lines;
                if (lines <= maxLines) continue;
                const bool terminal = hasTerminal(scope);
                if (terminal && !returnControl) {
                    if (std::any_of(source.locals.begin(), source.locals.end(), [](const Local& local) {
                        return local.name == "chunk_returned" || local.name == "chunk_result";
                    })) throw std::invalid_argument("Reserved chunk control local in " + source.name);
                    source.locals.push_back({"bool", "chunk_returned"});
                    if (returnsValue) source.locals.push_back({source.result, "chunk_result"});
                    returnControl = true;
                }
                const bool repeated = parts[index].repeated || scope.text == "do" ||
                    scope.text.starts_with("for (") || scope.text.starts_with("while (");
                const auto extractArm = [&](std::vector<Code>& arm) {
                    const std::string name = source.name + "_chunk" + std::to_string(parts.size() + extracted.size());
                    const bool armReturns = std::any_of(arm.begin(), arm.end(), hasTerminal);
                    auto sourceOperations = parts[index].sourceOperations;
                    sourceOperations.insert(scope.sourceOperations.begin(), scope.sourceOperations.end());
                    if (!scope.sourceOperation.empty()) {
                        sourceOperations.insert(scope.sourceOperation);
                        if (!arm.empty() && arm.front().sourceOperation.empty())
                            arm.front().sourceOperation = scope.sourceOperation;
                    }
                    extracted.push_back({name, std::move(arm), repeated, std::move(sourceOperations)});
                    arm = {Code::line(name + "(chunkFrame);")};
                    if (armReturns) arm.push_back(Code::line("@__chunk_return_check@", true));
                };
                extractArm(scope.body);
                if (!scope.alternative.empty()) extractArm(scope.alternative);
            }
            if (!extracted.empty()) {
                for (auto& part : extracted) parts.push_back(std::move(part));
                continue;
            }
            // Reserve scaffolding and declarations; small batches also split the
            // dispatcher tree on subsequent iterations, including the public root.
            const std::size_t target = std::max<std::size_t>(1, (maxLines - 4) / (source.budgetByStatements ? 1 : 2));
            std::vector<Code> replacement;
            std::vector<Part> additions;
            for (std::size_t begin = 0; begin < body.size();) {
                if (hasTerminal(body[begin])) { replacement.push_back(std::move(body[begin++])); continue; }
                std::size_t end = begin, size = 0;
                while (end < body.size() && !hasTerminal(body[end]) &&
                       (end == begin || size + body[end].lines() <= target)) size += body[end++].lines();
                if (end - begin == 1 && body[begin].lines() + 3 > maxLines) {
                    replacement.push_back(std::move(body[begin++])); continue;
                }
                const std::string name = source.name + "_chunk" + std::to_string(parts.size() + additions.size());
                std::vector<Code> inner;
                for (; begin < end; ++begin) inner.push_back(std::move(body[begin]));
                additions.push_back({name, std::move(inner), parts[index].repeated, parts[index].sourceOperations});
                replacement.push_back(Code::line(name + "(chunkFrame);"));
            }
            std::size_t previousLines = 0, replacementLines = 0;
            for (const auto& part : additions) for (const auto& statement : part.body) previousLines += statement.lines();
            // Unmoved terminal/oversized statements have equal cost on both sides.
            for (const auto& statement : replacement) {
                replacementLines += statement.lines();
                if (hasTerminal(statement) || statement.scope) previousLines += statement.lines();
            }
            if (additions.empty() || replacementLines >= previousLines) {
                throw std::invalid_argument("max-function-lines=" + std::to_string(maxLines) +
                    " cannot preserve the control flow/locals of " + source.name + "; increase the budget");
            }
            body = std::move(replacement);
            for (auto& part : additions) parts.push_back(std::move(part));
        }
    }
    WrittenFunctions result;
    // A source function may need helpers solely because its dispatcher/body
    // exceeds the line budget.  Those helpers do not need an argument when
    // no local actually crosses the split.  Creating an empty frame in that
    // case is both misleading and needlessly turns a pure call split into a
    // state object.  A frame is present only when liveness (or chunk return
    // control) found state that must survive a helper call.
    const bool hasFrame = !shared.empty();
    if (hasFrame) {
        std::vector<Local> fields;
        for (const auto& local : source.locals) if (shared.contains(local.name))
            fields.push_back(local);
        result.frameDeclaration = valueStruct(frameType, fields, source.omitProvenLocalInit && source.zeroInitializeLocals);
    }
    std::vector<std::string> localInstances(parts.size());
    for (std::size_t i = 0; i < parts.size(); ++i) if (!localFrameRefs[i].empty()) {
        std::vector<Local> fields;
        std::vector<std::size_t> indices;
        indices.reserve(localFrameRefs[i].size());
        for (const auto& name : localFrameRefs[i]) indices.push_back(localIndex.at(name));
        std::sort(indices.begin(), indices.end());
        fields.reserve(indices.size());
        for (const auto index : indices) fields.push_back(source.locals[index]);
        const auto type = "localFrame_" + parts[i].name;
        result.frameDeclaration += valueStruct(type, fields, source.omitProvenLocalInit && source.zeroInitializeLocals);
        auto& instance = localInstances[i];
        instance = "localFrame";
        while (localIndex.contains(instance)) instance += '_';
    }
    if (!hasFrame) {
        // Split points are discovered before the final liveness fixpoint, so
        // helper calls were conservatively emitted with a frame argument.
        // Once analysis proves that no value crosses a boundary, remove that
        // argument and keep the helpers as ordinary no-argument functions.
        std::set<std::string> helperCalls;
        for (std::size_t i = 1; i < parts.size(); ++i)
            helperCalls.insert(parts[i].name + "(chunkFrame);");
        const auto stripFrameArgument = [&](auto&& self, std::vector<Code>& body) -> void {
            for (auto& statement : body) {
                if (helperCalls.contains(statement.text)) {
                    statement.text.erase(statement.text.size() - std::string_view("(chunkFrame);").size(),
                                         std::string_view("(chunkFrame);").size());
                    statement.text += "();";
                }
                self(self, statement.body);
                self(self, statement.alternative);
            }
        };
        for (auto& part : parts) stripFrameArgument(stripFrameArgument, part.body);
    }
    for (std::size_t i = 0; i < parts.size(); ++i) {
        auto& part = parts[i];
        const std::string parameters = i == 0 ? source.parameters : (hasFrame ? frameType + " &chunkFrame" : "");
        const auto attributes = i == 0 && !source.attributes.empty() ? source.attributes + " " : "";
        const std::string signature = (i == 0 ? source.result : "void") + " " + part.name + "(" + parameters + ")" + (source.isConst ? " const" : "");
        WrittenFunction function;
        function.name = part.name;
        if (inspectionArtifacts) {
            auto operations = std::move(part.sourceOperations);
            operationReferences(part.body, operations);
            function.operations.assign(operations.begin(), operations.end());
        }
        function.declaration = "    " + attributes + signature + ";\n";
        function.definition = attributes + (i == 0 ? source.result : "void") + " " + std::string(className) + "::" +
            part.name + "(" + parameters + ")" + (source.isConst ? " const" : "") + "\n{\n";
        if (i == 0 && hasFrame) function.definition += "    " + frameType + " chunkFrame" +
            (!source.omitProvenLocalInit && (source.zeroInitializeLocals || returnControl) ? "{}" : "") + ";\n";
        if (!localFrameRefs[i].empty()) function.definition += "    localFrame_" + part.name + " " +
            localInstances[i] + (source.zeroInitializeLocals && !source.omitProvenLocalInit ? "{}" : "") + ";\n";
        Replacements names;
        for (const auto index : sharedParameters) if (i == 0) {
            const auto& local = source.locals[index];
            const auto reference = "chunkFrame." + local.name;
            // A helper-only parameter still occurs in this root's frame setup.
            // Include that emitted reference even without a root body use.
            names[local.name] = reference;
            function.definition += "    " + reference + " = " + local.name + ";\n";
        }
        std::vector<std::size_t> usedLocals;
        for (const auto& name : refs[i]) usedLocals.push_back(localIndex.at(name));
        std::sort(usedLocals.begin(), usedLocals.end());
        for (const auto index : usedLocals) {
            const auto& local = source.locals[index];
            names[local.name] = shared.contains(local.name) ? "chunkFrame." + local.name :
                localFrameRefs[i].contains(local.name) ? localInstances[i] + "." + local.name : local.name;
            if (!shared.contains(local.name) && !localFrameRefs[i].contains(local.name) && !local.parameter)
                function.definition += "    " + local.type + " " + local.name +
                    (!source.zeroInitializeLocals && local.initializer == "{}" ? "" : local.initializer) +
                    ";" + inlineComment(local.comment) + "\n";
        }
        std::set<std::string> controls;
        controlReferences(part.body, i != 0, returnsValue, returnControl, controls);
        for (const auto& name : controls) names[name] = "chunkFrame." + name;
        render(part.body, function.definition, 4, names, i != 0, returnsValue, returnControl);
        if (inspectionArtifacts) {
            for (const auto& [name, reference] : names)
                function.localTypes.emplace(name, source.locals[localIndex.at(name)].type);
            function.localReferences = std::move(names);
        }
        // Rendering has consumed this part's structured text. Release it before
        // retaining the rendered definition and proceeding to the next chunk.
        std::vector<Code>().swap(part.body);
        part.sourceOperations.clear();
        refs[i].clear();
        function.definition += "}\n";
        function.lines = std::count(function.definition.begin(), function.definition.end(), '\n');
        if (!source.budgetByStatements && function.lines > maxLines)
            throw std::logic_error("Generated function line accounting failed: " + part.name);
        if (!source.comment.empty()) {
            const auto comment = sanitizeComment((i == 0 ? std::string{} : "Extracted chunk of " + source.name + ". ") +
                                                 source.comment);
            if (!comment.empty()) {
                function.declaration.insert(0, "    // " + comment + "\n");
                function.definition.insert(0, "// " + comment + "\n");
            }
        }
        result.functions.push_back(std::move(function));
    }
    return result;
}

namespace {
std::string valueStruct(std::string_view name, const std::vector<Local>& fields,
                        bool explicitValueInitializers) {
    std::string result = "    struct " + std::string(name) + " {\n";
    // Keep {} as value-initialization instead of expanding one aggregate
    // initializer per scalar field in every containing class/frame.
    result += "        " + std::string(name) + "() = default;\n";
    for (const auto& field : fields)
        result += "        " + field.type + " " + field.name +
            (field.initializer == "{}" && !explicitValueInitializers ? "" : field.initializer) +
            ";" + inlineComment(field.comment) + "\n";
    return result + "    };\n";
}
}

std::string writeValueStruct(std::string_view name, const std::vector<Local>& fields) {
    return valueStruct(name, fields, false);
}

ValueStructLayout writeDirectValueLayout(std::string_view name, const std::vector<Local>& fields) {
    ValueStructLayout result;
    result.declaration = writeValueStruct(name, fields);
    result.physicalFields = fields;
    for (const auto& field : fields) result.references.emplace(field.name, field.name);
    return result;
}

}
