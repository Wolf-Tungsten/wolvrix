#include "runtime.hpp"
#include "slang/ast/ASTVisitor.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxPrinter.h"
#include "slang/text/Json.h"
#include "slang/util/Hash.h"
#include <fstream>

namespace wolvrix::svvm::runtime {
namespace {
// Only clone the body for simple modports. Rewrite syntax nodes, never text
// in comments, strings, package-qualified names or unrelated identifiers.
void flatten(syntax::SyntaxPrinter& printer, const syntax::SyntaxNode& node,
             const std::unordered_map<std::string, std::string>& names) {
    if (auto* scoped = node.as_if<syntax::ScopedNameSyntax>()) {
        auto* left = scoped->left->as_if<syntax::IdentifierNameSyntax>();
        auto* right = scoped->right->as_if<syntax::IdentifierNameSyntax>();
        if (left && right && scoped->separator.rawText() == ".") {
            auto name = std::string(left->identifier.valueText()) + "." +
                        std::string(right->identifier.valueText());
            if (auto it = names.find(name); it != names.end()) {
                printer.append(" ").append(it->second);
                return;
            }
        }
    }
    for (size_t i = 0; i < node.getChildCount(); ++i) {
        if (auto* child = node.childNode(i))
            flatten(printer, *child, names);
        else if (auto token = node.childToken(i))
            printer.print(token);
    }
}
} // namespace

void Runtime::selectDuts(const std::vector<std::string>& paths, const char* plan, bool checkPlan) {
    if (paths.empty()) throw std::runtime_error("partition requires at least one --dut path");
    std::map<std::string, const InstanceSymbol*> selected;
    for (auto& path : paths) {
        if (!selected.emplace(path, nullptr).second) throw std::runtime_error("duplicate DUT path " + path);
        for (auto& other : paths)
            if (path.starts_with(other + "."))
                throw std::runtime_error("overlapping DUT paths " + path + " and " + other);
    }
    std::function<void(const Scope&)> visit = [&](const Scope& scope) {
        for (auto& sym : scope.members()) {
            if (sym.kind == SymbolKind::GenerateBlock) {
                auto& block = sym.as<GenerateBlockSymbol>();
                if (!block.isUninstantiated) visit(block);
            } else if (sym.kind == SymbolKind::GenerateBlockArray) {
                visit(sym.as<GenerateBlockArraySymbol>());
            } else if (sym.kind == SymbolKind::InstanceArray) {
                visit(sym.as<InstanceArraySymbol>());
            } else if (sym.kind == SymbolKind::Instance) {
                auto& inst = sym.as<InstanceSymbol>();
                auto path = inst.getHierarchicalPath();
                if (auto it = selected.find(path); it != selected.end()) {
                    if (!inst.isModule() || inst.body.flags.has(InstanceFlags::FromBind))
                        fail(inst.location, "expected a module DUT at " + path);
                    it->second = &inst;
                    dutInstances.insert(&inst);
                } else if (std::ranges::any_of(paths, [&](auto& p) { return p.starts_with(path + "."); })) {
                    visit(inst.body);
                }
            }
        }
    };
    for (auto* top : compilation.getRoot().topInstances)
        visit(top->body);
    for (auto& [path, inst] : selected)
        if (!inst) throw std::runtime_error("DUT instance not found: " + path);
    if (!plan) return;

    // Visit the interpreted side only. Use elaborated symbols so relative
    // and $root-qualified references share one probe per DUT instance.
    std::map<std::string, std::map<std::string, const ValueSymbol*>> probes;
    auto visitor = makeVisitor(
        [&](auto& self, const InstanceSymbol& inst) {
            if (!dutInstances.contains(&inst)) self.visitDefault(inst);
        },
        [&](auto& self, const GenerateBlockSymbol& block) {
            if (!block.isUninstantiated) self.visitDefault(block);
        },
        [&](auto&, const HierarchicalValueExpression& expr) {
            const auto& sym = expr.symbol;
            if (sym.kind != SymbolKind::Variable && sym.kind != SymbolKind::Net) return;
            auto full = sym.getHierarchicalPath();
            for (auto& [path, inst] : selected) {
                if (!full.starts_with(path + ".")) continue;
                if (!sym.getType().isIntegral())
                    fail(expr.sourceRange.start(), "expected packed DUT XMR: " + full);
                probes[path].emplace(full.substr(path.size() + 1), &sym);
            }
        });
    for (auto* top : compilation.getRoot().topInstances) top->visit(visitor);

    JsonWriter json;
    json.setPrettyPrint(true);
    // The launcher re-elaborates the TB. Reject stale compiled RTL even
    // when a changed source or include preserves all port widths.
    std::map<std::string, uint64_t> files;
    for (auto buffer : sources.getAllBuffers()) {
        const auto& file = sources.getFullPath(buffer);
        if (!file.empty())
            files[file.string()] = slang::hash<std::string_view>{}(sources.getSourceText(buffer));
    }
    json.startObject();
    json.writeProperty("sources");
    json.startObject();
    for (auto& [name, hash] : files) {
        json.writeProperty(name);
        json.writeValue(hash);
    }
    json.endObject();
    json.writeProperty("instances");
    json.startArray();
    for (auto& [path, inst] : selected) {
        json.startObject();
        json.writeProperty("path");
        json.writeValue(path);
        json.writeProperty("xmr");
        json.startObject();
        size_t index = 0;
        for (auto& [name, symbol] : probes[path]) {
            json.writeProperty(name);
            json.writeValue(uint64_t(symbol->getType().getBitWidth()));
            xmrs.emplace(symbol, Xmr{path, index++});
        }
        json.endObject();
        json.writeProperty("module");
        json.writeValue(inst->getDefinition().name);
        json.writeProperty("parameters");
        json.startObject();
        size_t params = 0;
        for (auto* param : inst->body.getParameters()) {
            if (param->isLocalParam()) continue;
            auto& sym = param->symbol;
            if (sym.kind != SymbolKind::Parameter || !sym.as<ParameterSymbol>().getValue().isInteger())
                fail(sym.location, "expected integral DUT parameter " + std::string(sym.name));
            auto& bits = sym.as<ParameterSymbol>().getValue().integer();
            if (bits.hasUnknown()) fail(sym.location, "X/Z in DUT parameter " + std::string(sym.name));
            json.writeProperty(sym.name);
            json.writeValue(bits.toString(LiteralBase::Hex, true, bits.getBitWidth()));
            ++params;
        }
        json.endObject();
        auto ports = connections(*inst);
        if (ports.empty()) fail(inst->location, "expected DUT ports at " + path);
        json.writeProperty("ports");
        json.startArray();
        std::unordered_map<std::string, std::string> names;
        for (auto& port : ports) {
            auto field = "svvmPort" + std::to_string(names.size());
            if (!names.emplace(port.name, field).second)
                fail(inst->location, "duplicate DUT port " + port.name);
            json.startObject();
            json.writeProperty("name");
            json.writeValue(port.name);
            json.writeProperty("field");
            json.writeValue(field);
            json.writeProperty("width");
            json.writeValue(uint64_t(port.type->getBitWidth()));
            json.writeProperty("signed");
            json.writeValue(port.type->isSigned());
            json.writeProperty("output");
            json.writeValue(port.output);
            json.endObject();
        }
        json.endArray();
        if (std::ranges::any_of(
                ports, [](const auto& port) { return port.name.find('.') != std::string::npos; })) {
            auto* syntax = inst->getDefinition().getSyntax();
            auto* decl = syntax ? syntax->as_if<slang::syntax::ModuleDeclarationSyntax>() : nullptr;
            if (!decl || params || !decl->header->imports.empty() ||
                std::ranges::any_of(
                    ports, [](const auto& port) { return port.name.find('.') == std::string::npos; }))
                fail(inst->location, "expected an unparameterized modport-only DUT at " + path);
            syntax::SyntaxPrinter printer(sources);
            printer.setExpandIncludes(true).setExpandMacros(true);
            // A portless child containing only plain scalar storage has no
            // internal drivers. Bring its parent-driven registers into the
            // wrapper so hierarchical assignments survive RTL ingest.
            json.writeProperty("storage");
            json.startObject();
            size_t count = 0;
            for (auto& member : inst->body.members()) {
                auto* child = member.as_if<InstanceSymbol>();
                if (!child || !child->isModule() || !child->body.getPortList().empty() ||
                    !child->body.getParameters().empty() || child->body.flags.has(InstanceFlags::FromBind))
                    continue;
                auto plain = [](const Symbol& sym) {
                    auto* var = sym.as_if<VariableSymbol>();
                    return sym.kind == SymbolKind::Variable && !var->getInitializer() &&
                           var->getType().isScalar() && var->getType().isFourState() &&
                           !var->getType().isSigned();
                };
                if (!std::ranges::all_of(child->body.members(), plain)) continue;
                for (auto& sym : child->body.members()) {
                    auto name = std::string(child->name) + "." + std::string(sym.name);
                    auto field = "svvmStorage" + std::to_string(count++);
                    names.emplace(name, field);
                    json.writeProperty(name);
                    json.writeValue(field);
                }
            }
            json.endObject();
            json.writeProperty("flat_body");
            flatten(printer, decl->members, names);
            json.writeValue(printer.str());
        }
        json.endObject();
    }
    json.endArray();
    json.endObject();
    json.writeNewLine();
    if (checkPlan) {
        std::ifstream stream(plan);
        std::string expected{std::istreambuf_iterator<char>(stream), {}};
        if (expected != json.view())
            throw std::runtime_error("stale SVVM partition, rebuild with grhsim --uvm");
        return;
    }
    std::ofstream stream(plan);
    stream.exceptions(std::ios::badbit | std::ios::failbit);
    stream << json.view();
    stream.close();
}

// Plain testbench hierarchy remains interpreted. Only simple same-type
// signal connections can be represented as aliases.
void Runtime::bindTestbench(const InstanceSymbol& inst) {
    for (auto* conn : inst.getPortConnections()) {
        if (conn->port.kind == SymbolKind::InterfacePort) continue;
        auto& port = conn->port.as<PortSymbol>();
        auto* expr = conn->getExpression();
        if (expr && expr->kind == K::Assignment) expr = &expr->as<AssignmentExpression>().left();
        if (!expr || !port.internalSymbol ||
            (port.direction != ArgumentDirection::In && port.direction != ArgumentDirection::Out) ||
            (expr->kind != K::NamedValue && expr->kind != K::HierarchicalValue) ||
            !port.getType().isEquivalent(*expr->type))
            fail(port.location, "expected simple testbench connection at " + inst.getHierarchicalPath());
        aliases[port.internalSymbol] = expr;
    }
}
} // namespace wolvrix::svvm::runtime
