#include "svvm/edge_vm.hpp"

#include "slang/ast/Compilation.h"
#include "slang/ast/EvalContext.h"
#include "slang/ast/TimingControl.h"
#include "slang/ast/expressions/AssignmentExpressions.h"
#include "slang/ast/expressions/CallExpression.h"
#include "slang/ast/expressions/ConversionExpression.h"
#include "slang/ast/expressions/LiteralExpressions.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/expressions/OperatorExpressions.h"
#include "slang/ast/expressions/SelectExpressions.h"
#include "slang/ast/statements/ConditionalStatements.h"
#include "slang/ast/statements/LoopStatements.h"
#include "slang/ast/statements/MiscStatements.h"
#include "slang/ast/symbols/BlockSymbols.h"
#include "slang/ast/symbols/ClassSymbols.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/types/Type.h"
#include "slang/diagnostics/DiagnosticEngine.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceManager.h"

#include <algorithm>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wolvrix::svvm {
namespace {
using namespace slang;
using namespace slang::ast;

enum class Op { Store, StoreResult, Call, Super, Return, Rising, Falling, Jump, Unless };

struct Instruction {
    Op op;
    SourceLocation location;
    const ValueSymbol* target = nullptr;
    const Expression* expr = nullptr;
    std::size_t jump = 0;
    const Expression* receiver = nullptr;
};

using Code = std::vector<Instruction>;

struct Object {
    explicit Object(const ClassType& type) : type(type) {}
    const ClassType& type;
    std::unordered_map<const ValueSymbol*, ConstantValue> fields;
    std::unordered_map<const ValueSymbol*, std::shared_ptr<Object>> handles;

    // Until a tracing heap is available, reject reference cycles explicitly.
    bool reaches(const Object* target) const {
        std::vector<const Object*> pending{this};
        std::unordered_set<const Object*> seen;
        while (!pending.empty()) {
            auto* object = pending.back();
            pending.pop_back();
            if (object == target)
                return true;
            if (seen.insert(object).second) {
                for (const auto& entry : object->handles) {
                    if (entry.second)
                        pending.push_back(entry.second.get());
                }
            }
        }
        return false;
    }
};
using Handle = std::shared_ptr<Object>;

struct Frame {
    Frame(const Symbol& scope, const Code& code, Handle self = {}) :
        context(scope), code(code), self(std::move(self)) {}
    EvalContext context;
    const Code& code;
    Handle self;
    ConstantValue result;
    std::unordered_map<const ValueSymbol*, Handle> handles;
    std::size_t pc = 0;
};

struct Process {
    Code initial;
    std::unordered_map<const SubroutineSymbol*, Code> routines;
    std::vector<std::unique_ptr<Frame>> stack;
    Event waiting = Event::Start;
};

} // namespace

struct EdgeVm::Impl {
    SourceManager sources;
    Compilation compilation;
    std::vector<Port> ports;
    std::vector<const ValueSymbol*> symbols;
    std::unordered_map<const ValueSymbol*, std::size_t> bindings;
    std::unordered_map<const ValueSymbol*, Process*> writers;
    std::unordered_map<const ValueSymbol*, Process*> readers;
    std::vector<std::unique_ptr<Process>> processes;
    std::unordered_map<const ValueSymbol*, ConstantValue> statics;
    Event next = Event::Start;
    bool finished = false;

    [[noreturn]] void fail(SourceLocation loc, const std::string& message) const {
        throw std::runtime_error(std::string(sources.getFileName(loc)) + ":" +
                                 std::to_string(sources.getLineNumber(loc)) + ": " + message);
    }

    void checkType(const ValueSymbol& symbol, bool allowString = true) const {
        const auto& type = symbol.getType();
        if (allowString && type.isString())
            return;
        if (!type.isIntegral() || type.isFourState() || type.getBitWidth() > 64)
            fail(symbol.location, "expected a two-state integral value up to 64 bits");
    }

    Impl(std::string_view source, std::string_view file, std::span<const Port> schema,
         std::span<const std::filesystem::path> packages) :
        ports(schema.begin(), schema.end()), symbols(ports.size()) {
        for (const auto& path : packages) {
            if (auto ec = sources.addUserDirectories(std::filesystem::absolute(path).parent_path().string()))
                throw std::system_error(ec, path.string());
            auto tree = syntax::SyntaxTree::fromFile(path.string(), sources);
            if (!tree)
                throw std::runtime_error("cannot read package " + path.string());
            compilation.addSyntaxTree(*tree);
        }
        compilation.addSyntaxTree(syntax::SyntaxTree::fromText(source, sources, file));
        const auto& diagnostics = compilation.getAllDiagnostics();
        if (compilation.hasIssuedErrors())
            throw std::runtime_error(DiagnosticEngine::reportAll(sources, diagnostics));
        const auto& tops = compilation.getRoot().topInstances;
        if (tops.size() != 1)
            throw std::runtime_error("expected one testbench top");
        const auto& body = tops.front()->body;
        if (std::ranges::count(ports, Direction::Clock, &Port::direction) != 1)
            throw std::runtime_error("expected one host clock");
        for (const auto* sym : body.getPortList()) {
            if (sym->kind != SymbolKind::Port)
                fail(sym->location, "expected a simple port");
            const auto& port = sym->as<PortSymbol>();
            auto it = std::ranges::find(ports, sym->name, &Port::name);
            if (it == ports.end() || !port.internalSymbol ||
                port.internalSymbol->kind != SymbolKind::Variable || port.getInitializer())
                fail(sym->location, "unbound or unsupported port " + std::string(sym->name));
            const auto* var = &port.internalSymbol->as<VariableSymbol>();
            const auto index = std::size_t(it - ports.begin());
            const auto direction = it->direction == Direction::Drive ? ArgumentDirection::Out :
                                                                       ArgumentDirection::In;
            checkType(*var, false);
            if (port.direction != direction || it->width != var->getType().getBitWidth() ||
                (it->direction == Direction::Clock && it->width != 1) ||
                !bindings.emplace(var, index).second)
                fail(sym->location, "port mismatch for " + it->name);
            symbols[index] = var;
        }
        if (std::ranges::find(symbols, nullptr) != symbols.end())
            throw std::runtime_error("missing or duplicate port binding");
        for (const auto& member : body.members()) {
            switch (member.kind) {
                case SymbolKind::Port:
                case SymbolKind::ClassType:
                case SymbolKind::StatementBlock:
                case SymbolKind::Subroutine:
                    break;
                case SymbolKind::Variable:
                    if (!bindings.contains(&member.as<VariableSymbol>()) ||
                        member.as<VariableSymbol>().getInitializer())
                        fail(member.location, "unsupported module variable");
                    break;
                case SymbolKind::ProceduralBlock: {
                    const auto& block = member.as<ProceduralBlockSymbol>();
                    if (block.procedureKind != ProceduralBlockKind::Initial)
                        fail(member.location, "expected initial process");
                    auto& proc = *processes.emplace_back(std::make_unique<Process>());
                    lower(proc, proc.initial, block.getBody());
                    proc.stack.push_back(std::make_unique<Frame>(block, proc.initial));
                    break;
                }
                default:
                    fail(member.location, "unsupported module member " + std::string(toString(member.kind)));
            }
        }
        if (processes.empty())
            throw std::runtime_error("missing initial process");
    }

    // Keep expression evaluation in slang for SV width, conversion and signedness
    // rules. Only accept side-effect-free expressions on local, two-state data.
    void validate(Process& proc, const Expression& expr) {
        const auto loc = expr.sourceRange.start();
        if (expr.kind == ExpressionKind::StringLiteral)
            return;
        if (!expr.type->isString() && (!expr.type->isIntegral() || expr.type->getBitWidth() > 64))
            fail(loc, "unsupported expression type");
        switch (expr.kind) {
            case ExpressionKind::IntegerLiteral:
                if (expr.as<IntegerLiteral>().getValue().hasUnknown())
                    fail(loc, "X/Z literal");
                return;
            case ExpressionKind::NamedValue: {
                const auto* var = &expr.as<NamedValueExpression>().symbol;
                if (bindings.contains(var) && ports[bindings.at(var)].direction == Direction::Drive) {
                    if (readers.emplace(var, &proc).first->second != &proc ||
                        (writers.contains(var) && writers.at(var) != &proc))
                        fail(loc, "cross-process read of driven port");
                } else if (!bindings.contains(var) && var->kind != SymbolKind::ClassProperty &&
                           var->kind != SymbolKind::FormalArgument &&
                           (var->kind != SymbolKind::Variable ||
                            var->as<VariableSymbol>().lifetime != VariableLifetime::Automatic)) {
                    fail(loc, "unknown variable");
                }
                return;
            }
            case ExpressionKind::Conversion:
                validate(proc, expr.as<ConversionExpression>().operand());
                return;
            case ExpressionKind::Call: {
                const auto& call = expr.as<CallExpression>();
                if (call.isSystemCall() || call.thisClass())
                    fail(loc, "expected a standalone function");
                const auto* fn = std::get<0>(call.subroutine);
                if (fn->subroutineKind != SubroutineKind::Function ||
                    fn->defaultLifetime != VariableLifetime::Automatic || fn->hasOutputArgs() ||
                    fn->flags.has(MethodFlags::DPIImport) || fn->getReturnType().isFourState())
                    fail(loc, "expected an automatic function with input arguments");
                for (auto* arg : call.arguments())
                    validate(proc, *arg);
                return;
            }
            case ExpressionKind::BinaryOp: {
                const auto& bin = expr.as<BinaryExpression>();
                switch (bin.op) {
                    case BinaryOperator::Add:
                    case BinaryOperator::Subtract:
                    case BinaryOperator::Equality:
                    case BinaryOperator::Inequality:
                        validate(proc, bin.left());
                        validate(proc, bin.right());
                        return;
                    default:
                        break;
                }
                break;
            }
            default:
                break;
        }
        fail(loc, "unsupported expression " + std::string(toString(expr.kind)));
    }

    static const ClassPropertySymbol* incrementedStatic(const Expression& expr) {
        if (expr.kind != ExpressionKind::UnaryOp)
            return nullptr;
        const auto& unary = expr.as<UnaryExpression>();
        if (unary.op != UnaryOperator::Postincrement ||
            unary.operand().kind != ExpressionKind::NamedValue)
            return nullptr;
        const auto& var = unary.operand().as<NamedValueExpression>().symbol;
        if (var.kind != SymbolKind::ClassProperty)
            return nullptr;
        const auto& field = var.as<ClassPropertySymbol>();
        return field.lifetime == VariableLifetime::Static ? &field : nullptr;
    }

    void store(Process& proc, Code& code, const ValueSymbol& var, const Expression* rhs,
               SourceLocation loc, const Expression* receiver = nullptr) {
        if (bindings.contains(&var)) {
            if (ports[bindings.at(&var)].direction != Direction::Drive)
                fail(loc, "cannot drive input");
            if (writers.emplace(&var, &proc).first->second != &proc)
                fail(loc, "multiple drivers");
            if (readers.contains(&var) && readers.at(&var) != &proc)
                fail(loc, "cross-process read of driven port");
        } else if (var.kind != SymbolKind::ClassProperty &&
                   ((var.kind != SymbolKind::Variable && var.kind != SymbolKind::FormalArgument) ||
                    var.as<VariableSymbol>().lifetime != VariableLifetime::Automatic)) {
            fail(loc, "unknown target");
        }
        if (!var.getType().isClass()) {
            checkType(var);
            if (rhs && rhs->kind == ExpressionKind::Call && rhs->as<CallExpression>().thisClass()) {
                code.push_back({Op::Call, loc, nullptr, rhs});
                code.push_back({Op::StoreResult, loc, &var, nullptr, 0, receiver});
                return;
            }
            if (rhs && rhs->kind != ExpressionKind::MemberAccess && !incrementedStatic(*rhs))
                validate(proc, *rhs);
        }
        code.push_back({Op::Store, loc, &var, rhs, 0, receiver});
    }

    void lower(Process& proc, Code& code, const Statement& stmt) {
        const auto loc = stmt.sourceRange.start();
        switch (stmt.kind) {
            case StatementKind::Empty:
                return;
            case StatementKind::List:
                for (auto* sub : stmt.as<StatementList>().list)
                    lower(proc, code, *sub);
                return;
            case StatementKind::Block: {
                const auto& block = stmt.as<BlockStatement>();
                if (block.blockKind != StatementBlockKind::Sequential)
                    fail(loc, "unsupported fork");
                lower(proc, code, block.body);
                return;
            }
            case StatementKind::VariableDeclaration: {
                const auto& var = stmt.as<VariableDeclStatement>().symbol;
                if (var.lifetime != VariableLifetime::Automatic)
                    fail(loc, "expected automatic local");
                store(proc, code, var, var.getInitializer(), loc);
                return;
            }
            case StatementKind::Timed: {
                const auto& timed = stmt.as<TimedStatement>();
                if (timed.timing.kind != TimingControlKind::SignalEvent)
                    fail(loc, "expected host clock edge");
                const auto& event = timed.timing.as<SignalEventControl>();
                if (event.iffCondition || event.expr.kind != ExpressionKind::NamedValue ||
                    (event.edge != EdgeKind::PosEdge && event.edge != EdgeKind::NegEdge))
                    fail(loc, "unsupported event");
                const auto* var = &event.expr.as<NamedValueExpression>().symbol;
                if (!bindings.contains(var) || ports[bindings.at(var)].direction != Direction::Clock)
                    fail(loc, "expected host clock edge");
                code.push_back({event.edge == EdgeKind::PosEdge ? Op::Rising : Op::Falling, loc});
                lower(proc, code, timed.stmt);
                return;
            }
            case StatementKind::ForeverLoop: {
                const auto begin = code.size();
                lower(proc, code, stmt.as<ForeverLoopStatement>().body);
                code.push_back({Op::Jump, loc, nullptr, nullptr, begin});
                return;
            }
            case StatementKind::Conditional: {
                const auto& branch = stmt.as<ConditionalStatement>();
                if (branch.conditions.size() != 1 || branch.conditions[0].pattern ||
                    branch.check != UniquePriorityCheck::None)
                    fail(loc, "unsupported conditional");
                const auto& test = *branch.conditions[0].expr;
                validate(proc, test);
                const auto index = code.size();
                code.push_back({Op::Unless, loc, nullptr, &test});
                lower(proc, code, branch.ifTrue);
                if (branch.ifFalse) {
                    const auto skip = code.size();
                    code.push_back({Op::Jump, loc});
                    code[index].jump = code.size();
                    lower(proc, code, *branch.ifFalse);
                    code[skip].jump = code.size();
                } else {
                    code[index].jump = code.size();
                }
                return;
            }
            case StatementKind::Return: {
                auto* value = stmt.as<ReturnStatement>().expr;
                if (value)
                    validate(proc, *value);
                code.push_back({Op::Return, loc, nullptr, value});
                return;
            }
            case StatementKind::ExpressionStatement: {
                const auto& expr = stmt.as<ExpressionStatement>().expr;
                if (expr.kind == ExpressionKind::NewClass && expr.as<NewClassExpression>().isSuperClass) {
                    if (auto* call = expr.as<NewClassExpression>().constructorCall())
                        code.push_back({Op::Super, loc, nullptr, call});
                    return;
                }
                if (expr.kind == ExpressionKind::Assignment) {
                    const auto& assign = expr.as<AssignmentExpression>();
                    if (assign.isNonBlocking() || assign.timingControl || assign.op)
                        fail(loc, "expected simple blocking assignment");
                    const auto& lhs = assign.left();
                    if (lhs.kind == ExpressionKind::NamedValue) {
                        store(proc, code, lhs.as<NamedValueExpression>().symbol, &assign.right(), loc);
                    } else if (lhs.kind == ExpressionKind::MemberAccess &&
                               lhs.as<MemberAccessExpression>().member.kind == SymbolKind::ClassProperty) {
                        const auto& field = lhs.as<MemberAccessExpression>();
                        store(proc, code, field.member.as<ClassPropertySymbol>(), &assign.right(),
                              loc, &field.value());
                    } else {
                        fail(loc, "expected simple blocking assignment");
                    }
                    return;
                }
                if (expr.kind == ExpressionKind::Call) {
                    const auto& call = expr.as<CallExpression>();
                    if (call.isSystemCall())
                        fail(loc, "unsupported system call");
                    code.push_back({Op::Call, loc, nullptr, &expr});
                    return;
                }
                break;
            }
            default:
                break;
        }
        fail(loc, "unsupported statement " + std::string(toString(stmt.kind)));
    }

    Handle lookup(Frame& frame, const Expression& expr) {
        if (expr.kind == ExpressionKind::Conversion &&
            expr.as<ConversionExpression>().isImplicit())
            return lookup(frame, expr.as<ConversionExpression>().operand());
        if (expr.kind == ExpressionKind::NullLiteral)
            return {};
        if (expr.kind == ExpressionKind::MemberAccess) {
            const auto& access = expr.as<MemberAccessExpression>();
            auto owner = lookup(frame, access.value());
            if (!owner)
                fail(expr.sourceRange.start(), "null object handle");
            if (access.member.kind != SymbolKind::ClassProperty ||
                !owner->handles.contains(&access.member.as<ClassPropertySymbol>()))
                fail(expr.sourceRange.start(), "unbound object field");
            return owner->handles.at(&access.member.as<ClassPropertySymbol>());
        }
        if (expr.kind != ExpressionKind::NamedValue)
            fail(expr.sourceRange.start(), "expected a local object handle");
        const auto* var = &expr.as<NamedValueExpression>().symbol;
        if (frame.self && frame.self->handles.contains(var))
            return frame.self->handles.at(var);
        auto it = frame.handles.find(var);
        if (it == frame.handles.end())
            fail(expr.sourceRange.start(), "unbound object handle");
        return it->second;
    }

    ConstantValue evaluate(Frame& frame, const Expression& expr) {
        if (expr.kind == ExpressionKind::MemberAccess) {
            const auto& access = expr.as<MemberAccessExpression>();
            auto obj = lookup(frame, access.value());
            if (!obj)
                fail(expr.sourceRange.start(), "null object handle");
            if (access.member.kind != SymbolKind::ClassProperty)
                fail(expr.sourceRange.start(), "expected instance property");
            auto it = obj->fields.find(&access.member.as<ClassPropertySymbol>());
            if (it == obj->fields.end())
                fail(expr.sourceRange.start(), "unbound instance property");
            return it->second;
        }
        auto value = expr.eval(frame.context);
        if (auto* field = incrementedStatic(expr)) {
            if (!statics.contains(field) || !frame.context.findLocal(field))
                fail(expr.sourceRange.start(), "unbound static property");
            statics.at(field) = *frame.context.findLocal(field);
        }
        if (!value.isString() && (!value.isInteger() || value.integer().hasUnknown()))
            fail(expr.sourceRange.start(), "invalid expression result " +
                 DiagnosticEngine::reportAll(sources, frame.context.getAllDiagnostics()));
        return value;
    }

    // Compile only methods that are actually dispatched. A frame survives
    // suspension, while each activation gets fresh argument and local storage.
    void invoke(Process& proc, Frame& caller, const CallExpression& call, Handle self = {}) {
        const auto loc = call.sourceRange.start();
        if (proc.stack.size() >= 256)
            fail(loc, "call depth exceeded");
        const auto* method = std::get<0>(call.subroutine);
        if (call.thisClass()) {
            self = lookup(caller, *call.thisClass());
            if (!self)
                fail(loc, "null object handle");
            if (method->isVirtual()) {
                const auto* symbol = self->type.find(method->name);
                if (!symbol || symbol->kind != SymbolKind::Subroutine)
                    fail(loc, "unresolved virtual method");
                const auto* selected = &symbol->as<SubroutineSymbol>();
                auto* base = selected;
                while (base && base != method)
                    base = base->getOverride();
                if (!base)
                    fail(loc, "unrelated virtual method");
                method = selected;
            }
        } else if (method->thisVar && !self) {
            fail(loc, "expected explicit method receiver");
        }
        if (method->defaultLifetime != VariableLifetime::Automatic ||
            method->flags.has(MethodFlags::Pure | MethodFlags::DPIImport | MethodFlags::BuiltIn))
            fail(loc, "expected an implemented automatic subroutine");
        auto [it, fresh] = proc.routines.try_emplace(method);
        if (fresh)
            lower(proc, it->second, method->getBody());
        auto frame = std::make_unique<Frame>(*method, it->second, std::move(self));
        std::size_t index = 0;
        for (auto* arg : method->getArguments()) {
            if (arg->direction != ArgumentDirection::In)
                fail(loc, "expected input argument");
            const auto& actual = *call.arguments()[index++];
            if (arg->getType().isClass()) {
                frame->handles[arg] = lookup(caller, actual);
            } else {
                checkType(*arg);
                validate(proc, actual);
                frame->context.createLocal(arg, evaluate(caller, actual));
            }
        }
        proc.stack.push_back(std::move(frame));
    }

    void assignHandle(Process& proc, Frame& frame, const Instruction& ins) {
        Handle owner;
        if (ins.target->kind == SymbolKind::ClassProperty) {
            owner = ins.receiver ? lookup(frame, *ins.receiver) : frame.self;
            if (!owner || !owner->handles.contains(ins.target))
                fail(ins.location, "unbound object field");
        }
        auto& dest = owner ? owner->handles.at(ins.target) : frame.handles[ins.target];
        if (!ins.expr) {
            dest.reset();
            return;
        }
        if (ins.expr->kind != ExpressionKind::NewClass) {
            auto rhs = lookup(frame, *ins.expr);
            if (owner && rhs && rhs->reaches(owner.get()))
                fail(ins.location, "cyclic object graph is unsupported");
            dest = std::move(rhs);
            return;
        }
        const auto& creation = ins.expr->as<NewClassExpression>();
        const auto& type = creation.type->getCanonicalType().as<ClassType>();
        dest = std::make_shared<Object>(type);
        for (const auto* cls = &type; cls;) {
            auto* base = cls->getBaseClass();
            auto* parent = base ? &base->getCanonicalType().as<ClassType>() : nullptr;
            if (parent && parent->getConstructor() &&
                (!cls->getBaseConstructorCall() ||
                 cls->getBaseConstructorCall()->kind != ExpressionKind::NewClass))
                fail(ins.location, "expected explicit super.new");
            for (auto& member : cls->members()) {
                if (member.kind != SymbolKind::ClassProperty)
                    continue;
                const auto& field = member.as<ClassPropertySymbol>();
                if (field.lifetime == VariableLifetime::Static) {
                    checkType(field);
                    if (!statics.contains(&field)) {
                        EvalContext init(field);
                        auto value = field.getInitializer() ? field.getInitializer()->eval(init) :
                                                             field.getType().getDefaultValue();
                        if (!value)
                            fail(field.location, "expected constant static initializer");
                        statics.emplace(&field, std::move(value));
                    }
                    continue;
                }
                if (field.getInitializer())
                    fail(field.location, "expected uninitialized instance field");
                if (field.getType().isClass()) {
                    dest->handles.emplace(&field, nullptr);
                    continue;
                }
                checkType(field);
                dest->fields.emplace(&field, field.getType().getDefaultValue());
            }
            cls = parent;
        }
        if (auto* init = creation.constructorCall())
            invoke(proc, frame, init->as<CallExpression>(), dest);
    }

    void execute(Process& proc, Event event, std::span<std::uint64_t> values, std::size_t& budget) {
        while (!proc.stack.empty()) {
            auto& frame = *proc.stack.back();
            // Refresh host values and shared fields on entry, wakeup and return.
            for (std::size_t i = 0; i < ports.size(); ++i)
                frame.context.createLocal(symbols[i], SVInt(ports[i].width, values[i],
                                                           symbols[i]->getType().isSigned()));
            for (const auto& [field, value] : statics)
                frame.context.createLocal(field, value);
            if (frame.self) {
                for (const auto& [field, value] : frame.self->fields)
                    frame.context.createLocal(field, value);
            }
            while (frame.pc < frame.code.size()) {
                const auto& ins = frame.code[frame.pc++];
                if (!budget--)
                    fail(ins.location, "zero-time instruction budget exceeded");
                if (ins.op == Op::Rising || ins.op == Op::Falling) {
                    proc.waiting = ins.op == Op::Rising ? Event::Rising : Event::Falling;
                    return;
                }
                if (ins.op == Op::Jump) {
                    frame.pc = ins.jump;
                    continue;
                }
                if (ins.op == Op::Return) {
                    if (ins.expr) {
                        if (proc.stack.size() < 2)
                            fail(ins.location, "missing caller");
                        proc.stack[proc.stack.size() - 2]->result = evaluate(frame, *ins.expr);
                    }
                    break;
                }
                if (ins.op == Op::Call || ins.op == Op::Super) {
                    frame.result = nullptr;
                    invoke(proc, frame, ins.expr->as<CallExpression>(),
                           ins.op == Op::Super ? frame.self : nullptr);
                    break;
                }
                if (ins.op == Op::Unless) {
                    if (!evaluate(frame, *ins.expr).isTrue())
                        frame.pc = ins.jump;
                    continue;
                }
                if (ins.target->getType().isClass()) {
                    assignHandle(proc, frame, ins);
                    if (&frame != proc.stack.back().get())
                        break;
                    continue;
                }
                auto value = ins.op == Op::StoreResult ? std::move(frame.result) :
                             ins.expr ? evaluate(frame, *ins.expr) : ins.target->getType().getDefaultValue();
                if (!value || (ins.target->getType().isString() ? !value.isString() :
                    (!value.isInteger() || value.integer().hasUnknown() ||
                     value.integer().getBitWidth() != ins.target->getType().getBitWidth())))
                    fail(ins.location, "missing or incompatible result");
                if (auto it = bindings.find(ins.target); it != bindings.end()) {
                    if (event == Event::Rising)
                        fail(ins.location, "drive on sampling edge");
                    values[it->second] = *value.integer().getRawPtr();
                } else if (statics.contains(ins.target)) {
                    statics.at(ins.target) = value;
                } else if (ins.target->kind == SymbolKind::ClassProperty) {
                    auto owner = ins.receiver ? lookup(frame, *ins.receiver) : frame.self;
                    if (!owner || !owner->fields.contains(ins.target))
                        fail(ins.location, "unbound instance property");
                    owner->fields[ins.target] = value;
                    if (owner != frame.self)
                        continue;
                }
                frame.context.createLocal(ins.target, std::move(value));
            }
            if (&frame == proc.stack.back().get())
                proc.stack.pop_back();
        }
    }

    bool resume(Event event, std::span<std::uint64_t> values, std::size_t budget) {
        if (finished || event != next || values.size() != ports.size())
            throw std::runtime_error("unexpected host event or port count");
        for (std::size_t i = 0; i < ports.size(); ++i) {
            if (ports[i].direction == Direction::Clock && values[i] != (event == Event::Rising))
                throw std::runtime_error("clock does not match event");
            if (ports[i].width < 64 && (values[i] >> ports[i].width))
                throw std::runtime_error("port value exceeds width");
        }
        next = event == Event::Rising ? Event::Falling : Event::Rising;
        finished = true;
        for (auto& proc : processes) {
            if (!proc->stack.empty() && proc->waiting == event)
                execute(*proc, event, values, budget);
            finished &= proc->stack.empty();
        }
        return finished;
    }
};

EdgeVm::EdgeVm(std::string_view source, std::string_view file, std::span<const Port> ports,
               std::span<const std::filesystem::path> packages) :
    impl_(std::make_unique<Impl>(source, file, ports, packages)) {}
EdgeVm::~EdgeVm() = default;

bool EdgeVm::resume(Event event, std::span<std::uint64_t> values, std::size_t budget) {
    return impl_->resume(event, values, budget);
}
} // namespace wolvrix::svvm
