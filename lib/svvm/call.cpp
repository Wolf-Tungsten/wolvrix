#include "runtime.hpp"
#include "slang/syntax/AllSyntax.h"

namespace wolvrix::svvm::runtime {
V Runtime::construct(const NewClassExpression& expr, Env f) {
    auto* call = expr.constructorCall() ? &expr.constructorCall()->as<CallExpression>() : nullptr;
    if (expr.isSuperClass) {
        auto* base = f->method->getParentScope()->asSymbol().as<ClassType>().getBaseClass();
        constructBase(base->getCanonicalType().as<ClassType>(), f->self, call, f);
        return id(f->self);
    }
    auto& type = expr.type->getCanonicalType().as<ClassType>();
    auto obj = heap.size();
    heap.emplace_back().type = &type;
    constructBase(type, obj, call, f);
    return id(obj);
}

void Runtime::constructBase(const ClassType& cls, uint64_t obj, const CallExpression* call, Env caller) {
    auto env = std::make_shared<Frame>();
    env->self = obj;
    if (auto* base = cls.getBaseClass()) {
        auto* parent = cls.getBaseConstructorCall();
        if (!parent || parent->kind == K::Call)
            constructBase(base->getCanonicalType().as<ClassType>(), obj,
                          parent ? &parent->as<CallExpression>() : nullptr, env);
    }
    for (auto& sym : cls.members()) {
        if (sym.kind != SymbolKind::ClassProperty) continue;
        auto& field = sym.as<ClassPropertySymbol>();
        if (field.lifetime == VariableLifetime::Static) continue;
        auto& v = heap[obj].fields[&field];
        v = initial(field.getType());
        if (auto* init = field.getInitializer()) v = eval(*init, env);
    }
    if (call)
        invoke(*call, caller, obj);
    else if (auto* ctor = cls.getConstructor()) {
        env->method = ctor;
        for (auto* arg : ctor->getArguments()) {
            if (!arg->getDefaultValue()) fail(ctor->location, "no default constructor argument");
            env->slots[arg] = eval(*arg->getDefaultValue(), env);
        }
        try {
            exec(ctor->getBody(), env);
        } catch (const Return&) {
        }
    }
}

V Runtime::invoke(const CallExpression& call, Env caller, uint64_t receiver) {
    auto loc = call.sourceRange.start();
    if (call.isSystemCall()) return builtin(call, caller);
    auto* method = std::get<0>(call.subroutine);
    auto scopeKind = method->getParentScope()->asSymbol().kind;
    if (scopeKind == SymbolKind::CovergroupBody || scopeKind == SymbolKind::Coverpoint ||
        scopeKind == SymbolKind::CoverCross)
        return coverageCall(call, caller);
    if (method->flags.has(MethodFlags::BuiltIn)) {
        auto type = method->getParentScope()->asSymbol().name;
        if (type == "mailbox" || type == "semaphore") {
            auto& obj = heap.at(receiver ? receiver : integer(eval(*call.thisClass(), caller)));
            auto name = method->name;
            auto arg = [&] { return eval(*call.arguments()[0], caller); };
            if (name == "new") {
                obj.capacity = integer(arg());
                return {};
            }
            if (name == "num") return num(obj.messages.size());
            if (type == "semaphore") {
                auto n = integer(arg());
                if (name == "put")
                    obj.capacity += n;
                else {
                    if (name == "try_get" && obj.capacity < n) return num(0);
                    wait([&obj, n] { return obj.capacity >= n; });
                    obj.capacity -= n;
                }
                return num(1);
            }
            if (name == "put" || name == "try_put") {
                auto available = [&obj] {
                    return !obj.capacity || int64_t(obj.messages.size()) < obj.capacity;
                };
                if (name == "try_put" && !available()) return num(0);
                wait(available);
                obj.messages.push_back(arg());
            } else {
                if (name.starts_with("try_") && obj.messages.empty()) return num(0);
                wait([&obj] { return !obj.messages.empty(); });
                store(*call.arguments()[0], caller, obj.messages.front());
                if (name.ends_with("get")) obj.messages.pop_front();
            }
            return num(1);
        }
    }
    if (method->flags.has(MethodFlags::DPIImport)) return dpi(call, caller);
    if (method->flags.has(MethodFlags::BuiltIn)) return builtin(call, caller);
    auto& owner = method->getParentScope()->asSymbol();
    // A virtual interface call is bound against a representative instance.
    // Execute the real instance's body so its fields, tasks and clock are local.
    if (auto* base = call.thisClass(); base && base->type->isVirtualInterface()) {
        auto index = integer(eval(*base, caller));
        if (!index) fail(loc, "null virtual interface");
        auto* target = interfaces.at(index)->body.find(method->name);
        if (!target || target->kind != SymbolKind::Subroutine)
            fail(loc, "unknown interface method " + std::string(method->name));
        method = &target->as<SubroutineSymbol>();
    }
    if (owner.kind == SymbolKind::ClassType && !method->flags.has(MethodFlags::Static)) {
        bool super = call.syntax && call.syntax->getFirstToken().kind == parsing::TokenKind::SuperKeyword;
        if (auto* base = call.thisClass()) {
            super = super ||
                    base->kind == K::NamedValue && base->as<NamedValueExpression>().symbol.name == "super";
            receiver = integer(eval(*base, caller));
        } else if (!receiver)
            receiver = caller->self;
        if (!receiver) fail(loc, "null receiver for " + std::string(method->name));
        if (method->isVirtual() && !super) {
            auto* sym = heap.at(receiver).type->find(method->name);
            if (sym && sym->kind == SymbolKind::Subroutine) method = &sym->as<SubroutineSymbol>();
        }
    }
    if (method->flags.has(MethodFlags::Pure)) fail(loc, "pure method " + std::string(method->name));
    auto f = std::make_shared<Frame>();
    f->self = receiver;
    f->method = method;
    f->site = loc;
    if (current->trace.size() > 160) fail(loc, "call depth exceeded");
    current->trace.push_back(std::string(owner.name) + "::" + std::string(method->name) + " @ " +
                             site(loc));
    if (verbose) std::cerr << current->pid << " " << current->trace.back() << " #" << receiver << '\n';
    std::vector<std::pair<const E*, const Symbol*>> outputs;
    size_t index = 0;
    for (auto* formal : method->getArguments()) {
        auto* arg = call.arguments()[index];
        auto* original = std::get<0>(call.subroutine)->getArguments()[index++];
        if (arg == original->getDefaultValue() && formal->direction == ArgumentDirection::In) {
            f->slots[formal] = eval(*arg, f);
            continue;
        }
        if (formal->direction == ArgumentDirection::Ref) {
            auto* target = ref(*arg, caller);
            if (target)
                f->refs[formal] = target;
            else
                f->slots[formal] = eval(*arg, caller);
        } else if (formal->direction == ArgumentDirection::Out ||
                   formal->direction == ArgumentDirection::InOut) {
            if (arg->kind == K::Assignment) arg = &arg->as<AssignmentExpression>().left();
            outputs.emplace_back(arg, formal);
            f->slots[formal] = formal->direction == ArgumentDirection::Out ? initial(formal->getType())
                                                                           : eval(*arg, caller);
        } else
            f->slots[formal] = eval(*arg, caller);
    }
    if (method->returnValVar) f->slots[method->returnValVar] = initial(method->getReturnType());
    try {
        exec(method->getBody(), f);
    } catch (const Return&) {
    }
    for (auto [target, key] : outputs) {
        auto value = f->slots.at(key);
        auto& type = *target->type;
        if (type.isIntegral() && value.isInteger())
            value = value.convertToInt(type.getBitWidth(), type.isSigned(), type.isFourState());
        store(*target, caller, std::move(value));
    }
    if (!f->result && method->returnValVar) f->result = f->slots.at(method->returnValVar);
    if (verbose)
        std::cerr << "return " << owner.name << "::" << method->name << " = "
                  << f->result.toString().substr(0, 120) << '\n';
    current->trace.pop_back();
    return std::move(f->result);
}
} // namespace wolvrix::svvm::runtime
