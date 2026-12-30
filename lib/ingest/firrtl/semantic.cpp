#include "semantic.hpp"
#include "core/generation_options.hpp"
#include "../coverage.hpp"

#include <algorithm>
#include <charconv>
#include <deque>
#include <limits>
#include <set>

namespace wolvrix::lib::ingest::firrtl::detail {
namespace {
constexpr int64_t kMaximumWidth = std::numeric_limits<int32_t>::max();
int64_t checked(int64_t width, Range range) {
    if (width < 0 || width > kMaximumWidth) throw Error(range, "FIRRTL width is outside the GRH range");
    return width;
}
bool integerKind(TypeKind kind) { return kind == TypeKind::UInt || kind == TypeKind::SInt; }
bool storable(const TypePtr& type) {
    if (type->constant) return false;
    if (type->kind == TypeKind::Vector) return storable(type->element);
    if (type->kind == TypeKind::Bundle)
        return std::all_of(type->fields.begin(), type->fields.end(), [](const auto& field) { return !field.flip && storable(field.type); });
    return integerKind(type->kind);
}
int reversed(int flow) { return flow == 3 ? 3 : 3 - flow; }

template <typename Value>
void solveWidths(const std::vector<Width>& widths, const std::vector<WidthConstraint>& constraints,
                 Value&& value) {
    std::deque<std::size_t> pending;
    std::vector<bool> queued(constraints.size(), true);
    std::size_t steps = 0;
    const auto limit = std::max<std::size_t>(1000000, constraints.size() * 64);
    for (std::size_t i = 0; i < constraints.size(); ++i) pending.push_back(i);
    std::vector<int64_t> args;
    while (!pending.empty()) {
        const auto id = pending.front(); pending.pop_front(); queued[id] = false;
        const auto& constraint = constraints[id];
        if (++steps > limit)
            throw Error(constraint.range, "FIRRTL width inference resource limit exceeded (cyclic constraints may be unbounded)");
        args.clear(); bool ready = true;
        for (const auto arg : constraint.arguments) { args.push_back(value(arg)); ready &= args.back() >= 0; }
        if (!ready) continue;
        auto& result = value(constraint.result);
        const auto next = checked(constraint.calculate(args), constraint.range);
        if (result >= next) continue;
        result = next;
        for (const auto user : widths[constraint.result].users)
            if (!queued[user]) { queued[user] = true; pending.push_back(user); }
    }
}
}

Literal literal(std::string_view text, bool isSigned, Range range) {
    Literal result;
    result.negative = !text.empty() && text.front() == '-';
    if (result.negative) text.remove_prefix(1);
    unsigned radix = 10;
    if (text.size() > 2 && text[0] == '0') {
        const auto code = text[1];
        if (code == 'h') radix = 16;
        else if (code == 'o') radix = 8;
        else if (code == 'b') radix = 2;
        else if (code == 'd') radix = 10;
        if (code == 'h' || code == 'o' || code == 'b' || code == 'd') text.remove_prefix(2);
    }
    std::vector<unsigned> bits{0};
    for (const char c : text) {
        unsigned carry = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c - 'A' + 10;
        for (auto& bit : bits) { const auto value = bit * radix + carry; bit = value & 1; carry = value >> 1; }
        while (carry) { bits.push_back(carry & 1); carry >>= 1; }
    }
    while (bits.size() > 1 && !bits.back()) bits.pop_back();
    const bool zero = bits.size() == 1 && !bits[0];
    result.negative &= !zero;
    if (result.negative && !zero && !isSigned) throw Error(range, "a UInt literal cannot be negative");
    if (isSigned && !zero) {
        const auto ones = std::count(bits.begin(), bits.end(), 1u);
        if (!result.negative || ones != 1) bits.push_back(0);
    }
    if (result.negative && !zero) {
        unsigned carry = 1;
        for (auto& bit : bits) { const unsigned value = (bit ^ 1) + carry; bit = value & 1; carry = value >> 1; }
    }
    result.minimum = static_cast<int64_t>(bits.size());
    for (auto bit = bits.rbegin(); bit != bits.rend(); ++bit) result.bits += char('0' + *bit);
    return result;
}

int Guards::make(int variable, int low, int high) {
    if (low == high) return low;
    const auto key = std::tuple{variable, low, high};
    if (const auto found = unique_.find(key); found != unique_.end()) return found->second;
    const auto id = static_cast<int>(branches.size());
    branches.push_back({variable, low, high}); unique_.emplace(key, id); return id;
}
int Guards::variable(std::string key, ExprId expression) {
    const auto [found, inserted] = variables_.emplace(std::move(key), static_cast<int>(expressions.size()));
    if (inserted) expressions.push_back(expression);
    return make(found->second, 0, 1);
}
int Guards::apply(bool conjunction, int left, int right) {
    if (left > right) std::swap(left, right);
    if (conjunction) { if (!left || right == 1 || left == right) return left; if (left == 1) return right; }
    else { if (!left || left == right) return right; if (left == 1 || right == 1) return 1; }
    const auto key = std::tuple{conjunction, left, right};
    if (const auto found = memo_.find(key); found != memo_.end()) return found->second;
    const auto a = branches[left], b = branches[right];
    const int variable = std::min(a.variable, b.variable);
    const auto low = apply(conjunction, a.variable == variable ? a.low : left, b.variable == variable ? b.low : right);
    const auto high = apply(conjunction, a.variable == variable ? a.high : left, b.variable == variable ? b.high : right);
    const auto result = make(variable, low, high); memo_.emplace(key, result); return result;
}
int Guards::conjunction(int left, int right) { return apply(true, left, right); }
int Guards::disjunction(int left, int right) { return apply(false, left, right); }
int Guards::negate(int value) {
    if (value < 2) return 1 - value;
    const auto branch = branches[value]; return make(branch.variable, negate(branch.low), negate(branch.high));
}

Semantics::Semantics(const Source& source, const ModuleBody& body, const FirrtlOptions& options,
                     const std::map<std::string, ModuleSignature>* interfaces, const InterfaceIndex* index)
    : source(source), body(body), expressions(body.arena.expressions.size()), interfaceIndex_(index),
      enabledLayers_(options.enabledLayers), interfaces_(interfaces) {
    declarations.reserve(body.arena.statements.size() + body.interface.ports.size());
    memoryPorts.reserve(body.arena.statements.size() / 4 + 1);
    const auto visit = [&](auto&& self, std::span<const Layer> layers, const std::string& parent) -> void {
        for (const auto& layer : layers) {
            const auto path = parent.empty() ? std::string(layer.name) : parent + "." + std::string(layer.name);
            knownLayers_.insert(path); self(self, layer.children, path);
        }
    };
    visit(visit, source.layers(), {});
    for (const auto& selection : enabledLayers_) {
        const auto path = selection.ends_with(".*") ? selection.substr(0, selection.size() - 2) : selection;
        if (!knownLayers_.contains(path))
            throw Error(body.interface.range, "unknown enabled FIRRTL layer '" + selection + "'");
    }
    for (const auto path : body.interface.enabledLayers) {
        if (!knownLayers_.contains(std::string(path))) throw Error(body.interface.range, "unknown module enabled layer");
        if (!layerEnabled(path)) throw Error(body.interface.range, "module requires explicitly enabled layer '" + std::string(path) + "'");
    }
}
const ModuleSignature* Semantics::findInterface(std::string_view name) const {
    if (interfaceIndex_) {
        const auto it = interfaceIndex_->find(name);
        return it == interfaceIndex_->end() ? nullptr : it->second;
    }
    if (!interfaces_) return nullptr;
    const auto it = interfaces_->find(std::string(name));
    return it == interfaces_->end() ? nullptr : &it->second;
}
const PortLeafSignature* Semantics::resolvedPort(std::string_view module,
                                                 const std::vector<std::string>& fields) const {
    if (!interfaces_) return nullptr;
    auto cached = interfacePorts_.find(module);
    if (cached == interfacePorts_.end()) {
        const auto* signature = findInterface(module);
        if (!signature) return nullptr;
        std::map<std::vector<std::string>, const PortLeafSignature*> ports;
        for (const auto& port : signature->ports)
            ports.emplace(port.fieldPath, &port); // preserve find_if's first duplicate
        cached = interfacePorts_.emplace(signature->name, std::move(ports)).first;
    }
    const auto port = cached->second.find(fields);
    return port == cached->second.end() ? nullptr : port->second;
}
bool layerSelected(std::string_view path, std::span<const std::string> selections) {
    if (path.empty()) return true;
    const auto within = [](std::string_view child, std::string_view parent) {
        return child.starts_with(parent) && (child.size() == parent.size() || child[parent.size()] == '.');
    };
    for (std::string_view selection : selections) {
        const bool subtree = selection.ends_with(".*");
        if (subtree) selection.remove_suffix(2);
        if (within(selection, path) || (subtree && within(path, selection))) return true;
    }
    return false;
}
bool Semantics::layerEnabled(std::string_view path) const {
    return layerSelected(path, enabledLayers_);
}
std::string Semantics::layerPath(const Statement& statement) const {
    const auto path = activeLayer_.empty() ? std::string(statement.target) : activeLayer_ + "." + std::string(statement.target);
    if (!knownLayers_.contains(path)) throw Error(statement.range, "unknown or incorrectly nested layerblock '" + path + "'");
    return path;
}
uint32_t Semantics::newWidth(int64_t value, Range range) {
    const auto id = static_cast<uint32_t>(widths_.size());
    widths_.push_back({value, value >= 0, range, {}}); return id;
}
uint32_t Semantics::newReset(unsigned flags) {
    const auto id = static_cast<uint32_t>(resetParents_.size()); resetParents_.push_back(id); resetFlags_.push_back(flags); return id;
}
uint32_t Semantics::resetRoot(uint32_t id) {
    if (resetParents_[id] != id) resetParents_[id] = resetRoot(resetParents_[id]);
    return resetParents_[id];
}
unsigned Semantics::resetFlags(uint32_t id) const {
    while (resetParents_[id] != id) id = resetParents_[id]; return resetFlags_[id];
}
void Semantics::unifyReset(const TypePtr& left, const TypePtr& right, Range range) {
    const auto a = resetRoot(left->reset), b = resetRoot(right->reset);
    resetParents_[b] = a; resetFlags_[a] |= resetFlags_[b];
    if (resetFlags_[a] == 3) throw Error(range, "Reset is connected to both synchronous and asynchronous resets");
    for (const auto& type : {left, right}) if (type->kind == TypeKind::UInt) {
        constrain(type->width, {}, [](const auto&) { return 1; }, range);
        defer([this, type, range] { if (width(type) != 1) throw Error(range, "Reset requires a one-bit UInt"); });
        if (summarizing_) summaryChecks_.push_back({InterfaceCheck::Kind::ExactlyOne, type->width, 0, range, "Reset requires a one-bit UInt"});
    }
}
void Semantics::resolvePortReset(const TypePtr& type, const PortLeafSignature& port, Range range) {
    if (type->kind != TypeKind::Reset) return;
    const auto payload = portPayload(port.sourceType);
    if (payload == "Reset") return;
    const auto kind = payload == "AsyncReset" ? TypeKind::AsyncReset : TypeKind::UInt;
    unifyReset(type, ground(kind, 1, range), range);
}
void Semantics::constrain(uint32_t result, std::vector<uint32_t> args,
                          std::function<int64_t(const std::vector<int64_t>&)> calculate, Range range) {
    if (widths_[result].fixed) return;
    const auto id = constraints_.size();
    for (const auto arg : args) widths_[arg].users.push_back(id);
    constraints_.push_back({result, std::move(args), std::move(calculate), range});
}
TypePtr Semantics::ground(TypeKind kind, int64_t bits, Range range, bool constant) {
    if (bits >= 0) checked(bits, range);
    auto result = std::make_shared<SemanticType>(); result->kind = kind; result->constant = constant;
    result->width = newWidth(bits, range);
    result->reset = newReset(kind == TypeKind::AsyncReset ? 2 : kind == TypeKind::UInt ? 1 : 0);
    return result;
}
TypePtr Semantics::declaredType(const Arena& arena, TypeId id, Range range, bool constant) {
    const auto& type = arena.types.at(id); constant |= type.constant;
    if (type.kind == TypeKind::Alias) {
        const auto found = std::find_if(source.aliases().begin(), source.aliases().end(), [&](const auto& alias) { return alias.name == type.name; });
        if (found == source.aliases().end()) throw Error(range, "unknown type alias");
        return declaredType(source.arena(), found->type, range, constant);
    }
    if (integerKind(type.kind)) return ground(type.kind, type.width, range, constant);
    if (type.kind == TypeKind::Clock || type.kind == TypeKind::Reset || type.kind == TypeKind::AsyncReset)
        return ground(type.kind, 1, range, constant);
    auto result = std::make_shared<SemanticType>(); result->kind = type.kind; result->constant = constant;
    if (type.kind == TypeKind::Probe || type.kind == TypeKind::RWProbe) {
        const auto firstWidth = widths_.size();
        result->element = declaredType(arena, type.element, range, constant);
        result->layer = type.layer;
        if (!result->layer.empty() && !knownLayers_.contains(result->layer)) throw Error(range, "unknown probe layer color");
        // An elided probe has no drivers. Keep its type for diagnostics, but
        // give its private, unsized leaves zero bits in both width solvers.
        if (!layerEnabled(result->layer)) {
            for (auto i = firstWidth; i < widths_.size(); ++i) {
                if (!widths_[i].fixed) {
                    widths_[i].value = 0;
                    widths_[i].fixed = true;
                }
            }
        }
    } else if (type.kind == TypeKind::Vector) { result->extent = type.extent; result->element = declaredType(arena, type.element, range, constant); }
    else if (type.kind == TypeKind::Bundle) {
        for (const auto& field : type.fields) result->fields.push_back({std::string(field.name), field.flip, declaredType(arena, field.type, range, constant)});
    } else throw Error(range, "FIRRTL type lowering is not supported yet for this construct (F06/F07)");
    return result;
}
bool Semantics::passive(const TypePtr& type) const {
    if (type->element && !passive(type->element)) return false;
    for (const auto& field : type->fields) if (field.flip || !passive(field.type)) return false;
    return true;
}
void Semantics::requireEqualWidth(const TypePtr& left, const TypePtr& right, Range range, std::string_view message) {
    if (summarizing_) {
        summaryChecks_.push_back({InterfaceCheck::Kind::Equal, left->width, right->width, range, message});
    } else {
        defer([this, left, right, range, message] {
            if (width(left) != width(right)) throw Error(range, std::string(message));
        });
    }
}

void Semantics::equivalent(const TypePtr& left, const TypePtr& right, Range range) {
    const auto resetCompatible = [](TypeKind kind) { return kind == TypeKind::UInt || kind == TypeKind::Reset || kind == TypeKind::AsyncReset; };
    if ((left->kind == TypeKind::Reset || right->kind == TypeKind::Reset) && resetCompatible(left->kind) && resetCompatible(right->kind)) {
        unifyReset(left, right, range); return;
    }
    if (left->kind != right->kind) throw Error(range, "FIRRTL operands have non-equivalent types or signedness");
    if (left->kind == TypeKind::Vector) {
        if (left->extent != right->extent) throw Error(range, "FIRRTL Vector lengths do not match");
        equivalent(left->element, right->element, range);
    } else if (left->kind == TypeKind::Bundle) {
        if (left->fields.size() != right->fields.size()) throw Error(range, "FIRRTL Bundle fields do not match");
        for (std::size_t i = 0; i < left->fields.size(); ++i) {
            const auto& a = left->fields[i]; const auto& b = right->fields[i];
            if (a.name != b.name || a.flip != b.flip) throw Error(range, "FIRRTL Bundle field order or flips do not match");
            equivalent(a.type, b.type, range);
        }
    }
}
TypePtr Semantics::merge(const TypePtr& left, const TypePtr& right, Range range) {
    equivalent(left, right, range);
    auto result = std::make_shared<SemanticType>(*left); result->constant = left->constant && right->constant;
    if (left->kind == TypeKind::Vector) result->element = merge(left->element, right->element, range);
    else if (left->kind == TypeKind::Bundle) {
        for (std::size_t i = 0; i < left->fields.size(); ++i) result->fields[i].type = merge(left->fields[i].type, right->fields[i].type, range);
    } else {
        const auto bits = widths_[left->width].fixed && widths_[right->width].fixed
            ? std::max(width(left), width(right)) : -1;
        result->width = newWidth(bits > 0 ? bits : -1, range);
        if (bits <= 0)
            constrain(result->width, {left->width, right->width}, [](const auto& args) { return std::max(args[0], args[1]); }, range);
    }
    return result;
}

void Semantics::collect(std::span<const StmtId> statements) {
    for (const auto id : statements) {
        const auto& statement = body.arena.statements[id];
        // Chisel forwards probes between instances outside layerblocks.
        // Drop the definition with its sink before inferring uses of the RHS.
        if (statement.kind == StmtKind::Define && activeLayer_.empty() &&
            !layerEnabled(expression(statement.operands[0])->layer)) continue;
        activeStatements.insert(id);
        if (statement.kind == StmtKind::LayerBlock) {
            const auto path = layerPath(statement);
            if (layerEnabled(path)) { auto previous = activeLayer_; activeLayer_ = path; collect(statement.body); activeLayer_ = std::move(previous); }
            continue;
        }
        if (statement.kind == StmtKind::Wire || statement.kind == StmtKind::Reg || statement.kind == StmtKind::RegReset) {
            Declaration declaration{std::string(statement.name), declaredType(body.arena, statement.type, statement.range), statement.range};
            declaration.layer = activeLayer_;
            if (statement.kind != StmtKind::Wire) {
                if (!storable(declaration.type)) throw Error(statement.range, "register data must have a passive, non-const storable type");
                declaration.state = Declaration::Register{statement.operands[0]};
                if (statement.kind == StmtKind::RegReset) {
                    declaration.state->reset = statement.operands[1];
                    declaration.state->initial = statement.operands[2];
                    if (statement.operands.size() > 3) declaration.state->asyncFullReset = statement.operands[3];
                } else if (statement.operands.size() > 1) {
                    declaration.state->reset = statement.operands[1];
                    declaration.state->fullResetZero = true;
                }
            }
            declarations.emplace(declaration.name, declaration); declarationOrder.push_back(declaration.name);
        } else if (statement.kind == StmtKind::Memory || statement.kind == StmtKind::CMem || statement.kind == StmtKind::SMem) {
            collectMemory(statement);
        } else if (statement.kind == StmtKind::MPort) {
            collectMemoryPort(statement);
        } else if (statement.kind == StmtKind::Node) {
            nodeDeclarations_.emplace(statement.name, NodeSite{id, activeLayer_});
            if (!summarizing_) declarationOrder.emplace_back(statement.name);
        } else if (statement.kind == StmtKind::Instance) {
            const auto target = source.findModule(statement.target);
            const auto& signature = source.modules()[*target];
            auto type = std::make_shared<SemanticType>(); type->kind = TypeKind::Bundle;
            for (const auto& port : signature.ports)
                type->fields.push_back({std::string(port.name), port.direction == LeafDirection::Input,
                    declaredType(source.arena(), port.type, port.range)});
            if (const auto* fullReset = findFullReset(source, *target); fullReset && fullReset->addedPort) {
                type->fields.push_back({fullReset->signal, true,
                    ground(fullReset->kind == FullResetKind::Async ? TypeKind::AsyncReset : TypeKind::UInt, 1, statement.range)});
            }
            if (findInterface(statement.target)) {
                for (const auto& leaf : leavesCached(type)) {
                    const auto* port = resolvedPort(statement.target, leaf.fields);
                    if (!port) throw Error(statement.range, "instance port missing from resolved interface");
                    if (port->shape != leaf.shape) throw Error(statement.range, "instance array geometry differs from resolved interface");
                    if (port->elementWidth >= 0)
                        constrain(leaf.type->width, {}, [bits = port->elementWidth](const auto&) { return bits; }, statement.range);
                    resolvePortReset(leaf.type, *port, statement.range);
                }
            }
            Declaration declaration{std::string(statement.name), type, statement.range, 1};
            declaration.layer = activeLayer_;
            declarations.emplace(declaration.name, declaration); declarationOrder.push_back(declaration.name);
            instances.push_back({declaration.name, std::string(statement.target), statement.range});
        } else if (statement.kind != StmtKind::Connect && statement.kind != StmtKind::Define && statement.kind != StmtKind::Invalidate && statement.kind != StmtKind::When && statement.kind != StmtKind::Skip &&
                   statement.kind != StmtKind::Printf && statement.kind != StmtKind::Stop && statement.kind != StmtKind::Assert && statement.kind != StmtKind::Assume &&
                   statement.kind != StmtKind::Cover && statement.kind != StmtKind::Intrinsic) {
            throw Error(statement.range, "FIRRTL statement lowering is not supported yet for this construct (F06)");
        }
        collect(statement.body); collect(statement.otherwise);
    }
}

const Declaration* Semantics::findDeclaration(std::string_view name) const {
    if (const auto cached = declarationCache_.find(name); cached != declarationCache_.end())
        return cached->second;
    const auto found = declarations.find(name);
    if (found == declarations.end()) return nullptr;
    declarationCache_.emplace(found->first, &found->second);
    return &found->second;
}
const Declaration& Semantics::declaration(std::string_view name) const {
    const auto* found = findDeclaration(name);
    if (!found) throw std::out_of_range("map::at");
    return *found;
}
const Declaration* Semantics::resolveReference(std::string_view name, Range range) {
    const auto* found = findDeclaration(name);
    if (!found) {
        const std::string key(name);
        const auto node = nodeDeclarations_.find(key);
        if (node == nodeDeclarations_.end()) throw Error(range, "unknown FIRRTL component");
        if (!activeNodes_.insert(key).second) throw Error(range, "cyclic node definition");
        const auto& definition = body.arena.statements[node->second.statement];
        auto previous = activeLayer_; activeLayer_ = node->second.layer;
        auto type = expression(definition.operands[0]);
        activeLayer_ = std::move(previous);
        if (!passive(type)) throw Error(definition.range, "a node expression must have a passive type");
        const auto entry = declarations.emplace(key, Declaration{key, type, definition.range, 1, definition.operands[0]}).first;
        entry->second.layer = node->second.layer;
        activeNodes_.erase(key);
        found = &entry->second;
    }
    return found;
}

const SemanticField* Semantics::findField(const TypePtr& type, std::string_view name) const {
    if (type->fields.size() < 24) {
        for (const auto& field : type->fields)
            if (field.name == name) return &field;
        return nullptr;
    }
    // Selection only sees completed bundle types. Keep the first matching field.
    auto [index, inserted] = fieldIndices_.try_emplace(type.get());
    if (inserted) {
        index->second.owner = type;
        index->second.fields.reserve(type->fields.size());
        for (const auto& field : type->fields) index->second.fields.emplace(field.name, &field);
    }
    const auto& fields = index->second.fields;
    const auto it = fields.find(name);
    return it == fields.end() ? nullptr : it->second;
}

const TypePtr& Semantics::expression(ExprId id) {
    if (expressions.at(id)) return expressions[id];
    const auto& expr = body.arena.expressions[id];
    TypePtr result;
    if (expr.kind == ExprKind::Reference) {
        result = resolveReference(expr.name, expr.range)->type;
    } else if (expr.kind == ExprKind::Field) {
        const auto& base = expression(expr.operands[0]);
        if (base->kind != TypeKind::Bundle) throw Error(expr.range, "field selection requires a Bundle");
        const auto* field = findField(base, expr.name);
        if (!field) throw Error(expr.range, "unknown Bundle field '" + std::string(expr.name) + "'");
        result = field->type;
    } else if (expr.kind == ExprKind::Index) {
        const auto& base = expression(expr.operands[0]);
        if (base->kind != TypeKind::Vector) throw Error(expr.range, "index selection requires a Vector");
        const auto& index = body.arena.expressions[expr.operands[1]];
        if (index.kind == ExprKind::Integer) {
            const auto value = integer64({TokenKind::Number, index.literal, index.range}, true);
            if (value >= base->extent) throw Error(index.range, "static Vector index is out of range");
        } else {
            auto type = expression(expr.operands[1]);
            if (type->kind != TypeKind::UInt) throw Error(index.range, "dynamic Vector index must have UInt type");
        }
        result = base->element;
    } else if (expr.kind == ExprKind::UInt || expr.kind == ExprKind::SInt) {
        result = declaredType(body.arena, expr.type, expr.range, true);
        const auto value = literal(expr.literal, result->kind == TypeKind::SInt, expr.range);
        auto& bits = widths_[result->width];
        if (!bits.fixed) { bits.value = value.minimum; bits.fixed = true; }
        else if (bits.value < value.minimum && !(bits.value == 0 && value.bits == "0"))
            throw Error(expr.range, "integer literal does not fit its explicit FIRRTL width");
    } else if (expr.kind == ExprKind::Mux) {
        const auto select = expression(expr.operands[0]);
        if (select->kind != TypeKind::UInt) throw Error(expr.range, "mux selector must have UInt type");
        defer([this, select, range = expr.range] { if (width(select) > 1) throw Error(range, "mux selector must have at most one bit"); });
        if (summarizing_) summaryChecks_.push_back({InterfaceCheck::Kind::AtMostOne, select->width, 0, expr.range, "mux selector must have at most one bit"});
        const auto a = expression(expr.operands[1]), b = expression(expr.operands[2]);
        if (!passive(a) || !passive(b)) throw Error(expr.range, "mux arguments must have passive types");
        result = merge(a, b, expr.range);
        if (!select->constant) {
            const auto clear = [](auto&& self, const TypePtr& type) -> void {
                type->constant = false;
                if (type->element) self(self, type->element);
                for (const auto& field : type->fields) self(self, field.type);
            };
            clear(clear, result);
        }
    } else if (expr.kind == ExprKind::Probe || expr.kind == ExprKind::RWProbe) {
        auto element = expression(expr.operands[0]);
        const auto unflip = [&](auto&& self, const TypePtr& type) -> TypePtr {
            auto copy = std::make_shared<SemanticType>(*type);
            if (type->element) copy->element = self(self, type->element);
            for (auto& field : copy->fields) { field.flip = false; field.type = self(self, field.type); }
            return copy;
        };
        result = std::make_shared<SemanticType>();
        result->kind = expr.kind == ExprKind::Probe ? TypeKind::Probe : TypeKind::RWProbe; result->element = unflip(unflip, element);
    } else if (expr.kind == ExprKind::Read) {
        auto probe = expression(expr.operands[0]);
        if (probe->kind != TypeKind::Probe && probe->kind != TypeKind::RWProbe) throw Error(expr.range, "read requires a probe");
        if (!layerEnabled(probe->layer)) throw Error(expr.range, "probe color is not enabled");
        if (!probe->layer.empty() && activeLayer_ != probe->layer && !activeLayer_.starts_with(probe->layer + ".") &&
            std::find(body.interface.enabledLayers.begin(), body.interface.enabledLayers.end(), probe->layer) == body.interface.enabledLayers.end())
            throw Error(expr.range, "probe read is outside its layer color");
        result = probe->element;
    } else if (expr.kind == ExprKind::Primitive) {
        const auto word = expr.name;
        std::vector<TypePtr> args;
        std::vector<uint32_t> widths;
        std::vector<int64_t> parameters;
        bool constant = true;
        for (const auto arg : expr.operands) {
            const auto& operand = body.arena.expressions[arg];
            if (operand.kind == ExprKind::Integer) parameters.push_back(integer64({TokenKind::Number, operand.literal, operand.range}, true));
            else { args.push_back(expression(arg)); widths.push_back(args.back()->width); constant &= args.back()->constant; }
        }
        const bool cast = word == "asUInt" || word == "asSInt" || word == "asClock" || word == "asAsyncReset" || word == "asReset";
        for (const auto& arg : args) {
            if ((!cast && !integerKind(arg->kind)) || (cast && arg->kind != TypeKind::UInt && arg->kind != TypeKind::SInt && arg->kind != TypeKind::Clock && arg->kind != TypeKind::Reset && arg->kind != TypeKind::AsyncReset))
                throw Error(expr.range, "primitive requires legal ground operands");
        }
        const bool shift = word == "dshl" || word == "dshr";
        if (args.size() > 1) {
            if (shift) { if (args[1]->kind != TypeKind::UInt) throw Error(expr.range, "dynamic shift amount must have UInt type"); }
            else for (const auto& arg : args)
                if (args[0]->kind != arg->kind) throw Error(expr.range, "primitive operands must have the same signedness");
        }
        TypeKind kind = args.empty() ? TypeKind::UInt : args[0]->kind;
        if (word == "eq" || word == "neq" || word == "lt" || word == "leq" || word == "gt" || word == "geq" || word == "and" || word == "or" || word == "xor" || word == "not" || word == "cat" || word == "bits" || word == "head" || word == "tail" || word == "andr" || word == "orr" || word == "xorr" || word == "asUInt") kind = TypeKind::UInt;
        if (word == "cvt" || word == "neg" || word == "asSInt") kind = TypeKind::SInt;
        if (word == "asClock") kind = TypeKind::Clock;
        if (word == "asAsyncReset") kind = TypeKind::AsyncReset;
        if (word == "asReset") kind = TypeKind::Reset;
        if (word == "asReset" && args[0]->kind != TypeKind::UInt) throw Error(expr.range, "asReset requires UInt<1>");
        if (word == "asReset") defer([this, arg = args[0], range = expr.range] { if (width(arg) != 1) throw Error(range, "asReset requires UInt<1>"); });
        if (summarizing_ && word == "asReset") summaryChecks_.push_back({InterfaceCheck::Kind::ExactlyOne, args[0]->width, 0, expr.range, "asReset requires UInt<1>"});
        const bool signedArgument = !args.empty() && args[0]->kind == TypeKind::SInt;
        auto calculate = [word, parameters, signedArgument, range = expr.range](const std::vector<int64_t>& w) -> int64_t {
            const int64_t a = w.empty() ? 0 : w[0], b = w.size() > 1 ? w[1] : 0;
            if (word == "add" || word == "sub") return checked(std::max(a, b) + 1, range);
            if (word == "mul") return checked(a + b, range);
            if (word == "div") return checked(a + signedArgument, range);
            if (word == "rem") return std::min(a, b);
            if (word == "eq" || word == "neq" || word == "lt" || word == "leq" || word == "gt" || word == "geq" || word == "andr" || word == "orr" || word == "xorr" || word == "asClock" || word == "asAsyncReset" || word == "asReset") return 1;
            if (word == "and" || word == "or" || word == "xor") return std::max(a, b);
            if (word == "cat") { int64_t sum = 0; for (const auto width : w) sum = checked(sum + width, range); return sum; }
            if (word == "cvt") return checked(a + !signedArgument, range);
            if (word == "neg") return checked(a + 1, range);
            if (word == "pad") return checked(std::max(a, parameters[0]), range);
            if (word == "shl") {
                if (parameters[0] > kMaximumWidth - a) throw Error(range, "FIRRTL shift width is outside the GRH range");
                return a + parameters[0];
            }
            if (word == "shr") return std::max<int64_t>(signedArgument ? 1 : 0, a - parameters[0]);
            if (word == "dshl") {
                if (b > 31) throw Error(range, "dynamic shift result width exceeds GRH range");
                return checked(a + (int64_t{1} << b) - 1, range);
            }
            if (word == "bits") {
                if (parameters[0] < parameters[1] || parameters[0] >= a) throw Error(range, "bits range is outside its operand width");
                return checked(parameters[0] - parameters[1] + 1, range);
            }
            if (word == "head" || word == "tail") {
                if (parameters[0] > a) throw Error(range, "head/tail parameter exceeds operand width");
                return word == "head" ? parameters[0] : a - parameters[0];
            }
            return a;
        };
        int64_t bits = -1;
        if (std::all_of(widths.begin(), widths.end(), [&](auto index) { return widths_[index].fixed; })) {
            std::vector<int64_t> values;
            values.reserve(widths.size());
            for (const auto index : widths) values.push_back(widths_[index].value);
            try {
                bits = checked(calculate(values), expr.range);
            } catch (const Error&) {
                bits = -1;
            }
        }
        result = ground(kind, bits > 0 ? bits : -1, expr.range, constant);
        if (bits <= 0) constrain(result->width, std::move(widths), std::move(calculate), expr.range);
    } else throw Error(expr.range, "FIRRTL expression lowering is not supported yet for this construct (F06)");
    expressions[id] = std::move(result);
    return expressions[id];
}

int Semantics::flow(ExprId id) const {
    const auto& expr = body.arena.expressions[id];
    if (expr.kind == ExprKind::Reference) return declaration(expr.name).flow;
    if (expr.kind == ExprKind::Index) return flow(expr.operands[0]);
    if (expr.kind == ExprKind::Field) {
        const auto& base = expressions[expr.operands[0]];
        const auto* field = findField(base, expr.name);
        return field->flip ? reversed(flow(expr.operands[0])) : flow(expr.operands[0]);
    }
    return 1;
}
void Semantics::connect(Projection left, const TypePtr& leftType, Projection right, const TypePtr& rightType,
                        int guard, Range range, bool invalid) {
    if (leftType->kind == TypeKind::Probe || leftType->kind == TypeKind::RWProbe) {
        if (invalid) return;
        throw Error(range, "probes require define, not connect");
    }
    if (!invalid) equivalent(leftType, rightType, range);
    if (leftType->kind == TypeKind::Vector) {
        connect(std::move(left), leftType->element, std::move(right), invalid ? nullptr : rightType->element, guard, range, invalid); return;
    }
    if (leftType->kind == TypeKind::Bundle) {
        for (std::size_t i = 0; i < leftType->fields.size(); ++i) {
            const auto& a = leftType->fields[i]; auto l = left, r = right;
            l.fields.push_back(a.name); r.fields.push_back(a.name);
            if (a.flip && !invalid) connect(std::move(r), rightType->fields[i].type, std::move(l), a.type, guard, range);
            else connect(std::move(l), a.type, std::move(r), invalid ? nullptr : rightType->fields[i].type, guard, range, invalid);
        }
        return;
    }
    int destination = flow(left.expression);
    auto type = expressions[left.expression];
    for (const auto& fieldName : left.fields) {
        while (type->kind == TypeKind::Vector) type = type->element;
        const auto field = std::find_if(type->fields.begin(), type->fields.end(), [&](const auto& field) { return field.name == fieldName; });
        if (field->flip) destination = reversed(destination); type = field->type;
    }
    if (!(destination & 2)) {
        if (invalid) return; // Invalidating an aggregate only acts on sink leaves.
        throw Error(range, "connect destination does not have sink or duplex flow");
    }
    auto root = left.expression;
    while (body.arena.expressions[root].kind == ExprKind::Index || body.arena.expressions[root].kind == ExprKind::Field)
        root = body.arena.expressions[root].operands[0];
    const auto& base = body.arena.expressions[root];
    if (base.kind != ExprKind::Reference) throw Error(range, "connect requires a component destination");
    if (!activeLayer_.empty() && declaration(base.name).layer != activeLayer_)
        throw Error(range, "layerblock cannot drive a component declared outside its layer");
    const auto port = memoryPorts.find(base.name);
    const auto depth = port == memoryPorts.end() ? declaration(base.name).conditionDepth : 0;
    // Hardware declarations are unconditional; only interleaving conditions
    // (blocks not containing the destination declaration) control a connect.
    guard = 1;
    if (!summarizing_ || captureSummaryConnections_)
        for (std::size_t i = depth; i < conditionGuards_.size(); ++i) guard = guards.conjunction(guard, conditionGuards_[i]);
    if (!invalid) {
        if (leftType->constant && !rightType->constant) throw Error(range, "non-constant source drives a const destination");
        if (leftType->constant)
            for (std::size_t i = depth; i < conditions_.size(); ++i)
                if (!conditions_[i]->constant) throw Error(range, "non-constant when predicate controls a const destination");
        constrain(leftType->width, {rightType->width}, [](const auto& args) { return args[0]; }, range);
    }
    if (!summarizing_ || captureSummaryConnections_) connections.push_back({std::move(left), std::move(right), guard, invalid, range});
}
std::string Semantics::expressionKey(ExprId id) const {
    const auto& expr = body.arena.expressions[id];
    std::string result = std::to_string(static_cast<int>(expr.kind)) + ":" + std::to_string(expr.type) + ":";
    const auto append = [&](std::string_view part) { result += std::to_string(part.size()) + ":"; result += part; };
    append(expr.name); append(expr.literal);
    for (const auto arg : expr.operands) append(expressionKey(arg));
    return result;
}
void Semantics::statements(std::span<const StmtId> statements, int guard) {
    const auto coverage = summarizing_ ? std::string_view{} : moduleCoverage(body.interface.name);
    const bool branches = coverage.find("branch") != std::string_view::npos;
    const bool conditions = coverage.find("condition") != std::string_view::npos;
    auto predicate = [&](ExprId id) {
        const auto fixed = staticIndex(id);
        return fixed ? int(*fixed != 0) : guards.variable(expressionKey(id), id);
    };
    auto terms = [&](auto&& self, ExprId id, int path) -> void {
        const auto& expr = body.arena.expressions[id];
        if (expr.kind != ExprKind::Primitive || expr.operands.size() != 2) return;
        if (expr.name == "eq" || expr.name == "neq" || expr.name == "lt" || expr.name == "leq" ||
            expr.name == "gt" || expr.name == "geq") {
            const auto test = predicate(id);
            coverageSites.push_back({expr.range, guards.conjunction(path, test), "true", true});
            coverageSites.push_back({expr.range, guards.conjunction(path, guards.negate(test)), "false", true});
            return;
        }
        if (expr.name != "and" && expr.name != "or" && expr.name != "xor") return;
        const auto op = expr.name == "and" ? ConditionOp::And :
                        expr.name == "or" ? ConditionOp::Or : ConditionOp::Parity;
        std::vector<ExprId> leaves;
        auto collect = [&](auto&& visit, ExprId child) -> void {
            if (op == ConditionOp::Parity && leaves.size() > maxParityInputs) return;
            const auto& term = body.arena.expressions[child];
            if (term.kind == ExprKind::Primitive && term.name == expr.name && term.operands.size() == 2) {
                for (auto operand : term.operands) visit(visit, operand);
            } else leaves.push_back(child);
        };
        collect(collect, id);
        if (op == ConditionOp::Parity && leaves.size() > maxParityInputs)
            leaves.assign(expr.operands.begin(), expr.operands.end());
        std::string pattern;
        for (auto child : leaves) {
            const auto fixed = staticIndex(child);
            if (fixed && (op == ConditionOp::And ? !*fixed : op == ConditionOp::Or && *fixed)) return;
            pattern += fixed ? '-' : '0';
        }
        std::vector<int> inputs;
        for (size_t i = 0; i < leaves.size(); ++i) {
            if (pattern[i] == '-') continue;
            const auto child = leaves[i];
            self(self, child, path);
            inputs.push_back(predicate(child));
        }
        conditionPatterns(op, inputs, std::move(pattern),
            [&](int a, int b) { return guards.conjunction(a, b); },
            [&](int a) { return guards.negate(a); },
            [&](const std::string& pattern, int hit) {
                coverageSites.push_back({expr.range, guards.conjunction(path, hit), pattern, true});
            });
    };
    const bool machines = coverage.find("fsm") != std::string_view::npos;
    auto inspect = [&](auto&& self, ExprId id, int path) -> void {
        const auto& expr = body.arena.expressions[id];
        if (machines && expr.kind == ExprKind::Primitive && expr.operands.size() == 2 &&
            (expr.name == "eq" || expr.name == "neq")) {
            for (unsigned side : {0u, 1u}) {
                const auto& operand = body.arena.expressions[expr.operands[side]];
                if (operand.kind != ExprKind::Reference) continue;
                const auto it = declarations.find(operand.name);
                if (it == declarations.end() || !it->second.state) continue;
                if (const auto code = staticIndex(expr.operands[1 - side]); code && *code >= 0)
                    fsmCodes[it->second.name].insert(static_cast<uint64_t>(*code));
            }
        }
        if ((!branches && !conditions) || expr.kind != ExprKind::Mux || expr.operands.size() != 3) {
            for (auto child : expr.operands) self(self, child, path);
            return;
        }
        const auto test = expr.operands[0];
        self(self, test, path);
        const auto cond = guards.variable(expressionKey(test), test);
        const auto yes = guards.conjunction(path, cond);
        const auto no = guards.conjunction(path, guards.negate(cond));
        if (conditions) {
            coverageSites.push_back({expr.range, yes, "true", true});
            coverageSites.push_back({expr.range, no, "false", true});
            terms(terms, test, path);
        }
        if (branches) {
            coverageSites.push_back({expr.range, yes, "then"});
            coverageSites.push_back({expr.range, no, "else"});
        }
        self(self, expr.operands[1], yes);
        self(self, expr.operands[2], no);
    };
    for (const auto id : statements) {
        const auto& statement = body.arena.statements[id];
        if (!activeStatements.contains(id)) continue;
        if ((branches || conditions || machines) &&
            (statement.kind == StmtKind::Node || statement.kind == StmtKind::Connect || statement.kind == StmtKind::When))
            for (auto operand : statement.operands) inspect(inspect, operand, guard);
        if (coverage.find("line") != std::string_view::npos) {
            switch (statement.kind) {
            case StmtKind::Node: case StmtKind::Connect: case StmtKind::Invalidate:
            case StmtKind::When:
                coverageSites.push_back({statement.range, guard, "-"});
                break;
            default: break;
            }
        }
        if (statement.kind == StmtKind::LayerBlock) {
            const auto path = layerPath(statement);
            if (layerEnabled(path)) { auto previous = activeLayer_; activeLayer_ = path; this->statements(statement.body, guard); activeLayer_ = std::move(previous); }
            continue;
        }
        if (statement.kind == StmtKind::Wire || statement.kind == StmtKind::Reg || statement.kind == StmtKind::RegReset ||
            statement.kind == StmtKind::Instance) {
            auto& declaration = declarations.at(std::string(statement.name));
            declaration.conditionDepth = conditions_.size();
            if (declaration.state) {
                const auto clock = expression(declaration.state->clock);
                if (clock->kind != TypeKind::Clock) throw Error(statement.range, "register clock must have Clock type");
                if (declaration.state->reset) {
                    const auto reset = expression(*declaration.state->reset);
                    if (reset->kind != TypeKind::UInt && reset->kind != TypeKind::Reset && reset->kind != TypeKind::AsyncReset)
                        throw Error(statement.range, "register reset must have Reset, AsyncReset or one-bit UInt type");
                    constrain(reset->width, {}, [](const auto&) { return 1; }, statement.range);
                    if (declaration.state->initial) {
                        const auto initial = expression(*declaration.state->initial);
                        equivalent(declaration.type, initial, statement.range);
                        const auto& data = leavesCached(declaration.type), values = leavesCached(initial);
                        for (std::size_t i = 0; i < data.size(); ++i)
                            constrain(data[i].type->width, {values[i].type->width}, [](const auto& args) { return args[0]; }, statement.range);
                        defer([this, reset, initial, expression = *declaration.state->initial, range = statement.range] {
                            if (width(reset) != 1) throw Error(range, "register reset requires a one-bit UInt");
                            if (resolvedKind(reset) == TypeKind::AsyncReset) {
                                const auto& values = leavesCached(initial);
                                if (std::any_of(values.begin(), values.end(), [](const auto& leaf) { return !leaf.type->constant; }) &&
                                    !constantValue(expression))
                                    throw Error(range, "asynchronous reset value must have const type or provably constant drivers");
                            }
                        });
                        if (summarizing_) {
                            summaryChecks_.push_back({InterfaceCheck::Kind::ExactlyOne, reset->width, 0, statement.range, "register reset requires a one-bit UInt"});
                            const auto& values = leavesCached(initial);
                            InterfaceCheck check{InterfaceCheck::Kind::ResetConstant, reset->width, reset->reset, statement.range,
                                "asynchronous reset value must have const type or provably constant drivers"};
                            check.resetKind = reset->kind; check.expression = *declaration.state->initial;
                            check.provenConstant = std::none_of(values.begin(), values.end(), [](const auto& leaf) { return !leaf.type->constant; });
                            summaryChecks_.push_back(check);
                        }
                    } else {
                        defer([this, reset, range = statement.range] {
                            if (width(reset) != 1) throw Error(range, "register reset requires a one-bit UInt");
                        });
                        if (summarizing_)
                            summaryChecks_.push_back({InterfaceCheck::Kind::ExactlyOne, reset->width, 0, statement.range, "register reset requires a one-bit UInt"});
                    }
                }
                if (declaration.state->asyncFullReset) {
                    const auto asyncReset = expression(*declaration.state->asyncFullReset);
                    if (asyncReset->kind != TypeKind::Reset && asyncReset->kind != TypeKind::AsyncReset)
                        throw Error(statement.range, "FullResetAnnotation with resetType 'async' requires Reset or AsyncReset");
                }
            }
        } else if (statement.kind == StmtKind::Node) {
            if (!summaryLive_.empty() && !summaryLive_[statement.operands[0]]) continue;
            auto type = expression(statement.operands[0]);
            if (!passive(type)) throw Error(statement.range, "a node expression must have a passive type");
            const auto entry = declarations.try_emplace(std::string(statement.name),
                Declaration{std::string(statement.name), type, statement.range, 1, statement.operands[0]}).first;
            entry->second.layer = activeLayer_;
        } else if (statement.kind == StmtKind::MPort) {
            const auto& entry = memoryPorts.at(std::string(statement.name));
            auto& port = memories.at(entry.first).ports[entry.second]; port.guard = guard;
            const auto& addressExpr = body.arena.expressions[*port.address];
            auto address = addressExpr.kind == ExprKind::Integer ? ground(TypeKind::UInt, 64, addressExpr.range, true) : expression(*port.address);
            expressions[*port.address] = address;
            auto clock = expression(*port.clock);
            if (clock->kind != TypeKind::Clock) throw Error(statement.range, "mport clock must have Clock type");
            if (address->kind != TypeKind::UInt && body.arena.expressions[*port.address].kind != ExprKind::Integer)
                throw Error(statement.range, "mport address must have UInt type");
        } else if (statement.kind == StmtKind::Define) {
            auto a = expression(statement.operands[0]), b = expression(statement.operands[1]);
            if ((a->kind != TypeKind::Probe && a->kind != TypeKind::RWProbe) || (b->kind != TypeKind::Probe && b->kind != TypeKind::RWProbe))
                throw Error(statement.range, "define requires probe operands");
            if (a->kind == TypeKind::RWProbe && b->kind != TypeKind::RWProbe) throw Error(statement.range, "read-only probe cannot define RWProbe");
            if (!layerEnabled(a->layer)) throw Error(statement.range, "probe definition color is not enabled");
            if (!(flow(statement.operands[0]) & 2)) throw Error(statement.range, "probe definition requires a sink or duplex destination");
            auto root = statement.operands[0];
            while (body.arena.expressions[root].kind == ExprKind::Index || body.arena.expressions[root].kind == ExprKind::Field)
                root = body.arena.expressions[root].operands[0];
            const auto& destination = body.arena.expressions[root];
            const bool local = destination.kind == ExprKind::Reference && declaration(destination.name).layer == activeLayer_;
            if (!activeLayer_.empty() && !local && a->layer != activeLayer_)
                throw Error(statement.range, "probe definition in a layerblock requires the same layer color");
            if (!b->layer.empty() && a->layer != b->layer && !a->layer.starts_with(b->layer + "."))
                throw Error(statement.range, "probe definition would expose a disabled source color");
            equivalent(a->element, b->element, statement.range);
            const auto& left = leavesCached(a->element), right = leavesCached(b->element);
            for (std::size_t i = 0; i < left.size(); ++i) {
                constrain(left[i].type->width, {right[i].type->width}, [](const auto& args) { return args[0]; }, statement.range);
                requireEqualWidth(left[i].type, right[i].type, statement.range,
                                  "probe definition requires matching element widths");
                if (!summarizing_ || captureSummaryConnections_)
                    connections.push_back({{statement.operands[0], left[i].fields}, {statement.operands[1], right[i].fields}, 1, false, statement.range, true});
            }
        } else if (statement.kind == StmtKind::Connect) {
            auto a = expression(statement.operands[0]), b = expression(statement.operands[1]);
            if (a->kind == TypeKind::Probe || a->kind == TypeKind::RWProbe || b->kind == TypeKind::Probe || b->kind == TypeKind::RWProbe)
                throw Error(statement.range, "probes require define, not connect");
            connect({statement.operands[0], {}}, a, {statement.operands[1], {}}, b, guard, statement.range);
            if (statement.target == "wiring") {
                if (!passive(a)) throw Error(statement.range, "wiring requires passive types");
                const auto& left = leavesCached(a);
                const auto& right = leavesCached(b);
                for (std::size_t i = 0; i < left.size(); ++i)
                    requireEqualWidth(left[i].type, right[i].type, statement.range,
                                      "wiring requires matching element widths");
            }
        } else if (statement.kind == StmtKind::Invalidate) {
            auto type = expression(statement.operands[0]);
            connect({statement.operands[0], {}}, type, {}, nullptr, guard, statement.range, true);
        } else if (statement.kind == StmtKind::When) {
            auto type = expression(statement.operands[0]);
            if (type->kind != TypeKind::UInt) throw Error(statement.range, "when predicate must have UInt type");
            defer([this, type, range = statement.range] { if (width(type) > 1) throw Error(range, "when predicate must have at most one bit"); });
            if (summarizing_) summaryChecks_.push_back({InterfaceCheck::Kind::AtMostOne, type->width, 0, statement.range, "when predicate must have at most one bit"});
            conditions_.push_back(type);
            if (summarizing_ && !captureSummaryConnections_) {
                this->statements(statement.body, 1);
                this->statements(statement.otherwise, 1);
                conditions_.pop_back();
                continue;
            }
            const auto fixed = staticIndex(statement.operands[0]);
            const int condition = fixed ? (*fixed != 0) : guards.variable(expressionKey(statement.operands[0]), statement.operands[0]);
            if (!summarizing_) whenPredicates.push_back({statement.operands[0], statement.range, condition});
            if (conditions) terms(terms, statement.operands[0], guard);
            if (branches) {
                coverageSites.push_back({statement.range, guards.conjunction(guard, condition), "true"});
                coverageSites.push_back({statement.range, guards.conjunction(guard, guards.negate(condition)), "false"});
            }
            conditionGuards_.push_back(condition);
            this->statements(statement.body, guards.conjunction(guard, condition));
            conditionGuards_.back() = guards.negate(condition);
            this->statements(statement.otherwise, guards.conjunction(guard, guards.negate(condition)));
            conditionGuards_.pop_back();
            conditions_.pop_back();
        } else if (statement.kind == StmtKind::Printf || statement.kind == StmtKind::Stop || statement.kind == StmtKind::Assert ||
                   statement.kind == StmtKind::Assume || statement.kind == StmtKind::Cover || statement.kind == StmtKind::Intrinsic) {
            auto operands = statement.operands;
            if (statement.kind == StmtKind::Intrinsic) {
                const auto& call = body.arena.expressions[operands.at(0)];
                if (call.name != "circt_chisel_ifelsefatal" || call.type || call.operands.size() < 3)
                    throw Error(statement.range, "unsupported effect intrinsic '" + std::string(call.name) + "'");
                bool format = false;
                for (const auto& parameter : call.parameters) {
                    if ((parameter.name != "format" && parameter.name != "label") || parameter.kind != LiteralKind::String)
                        throw Error(parameter.range, "unsupported ifelsefatal parameter");
                    format |= parameter.name == "format";
                }
                if (!format) throw Error(statement.range, "ifelsefatal requires a format parameter");
                operands = call.operands;
            }
            if (expression(operands[0])->kind != TypeKind::Clock) throw Error(statement.range, "effect clock must have Clock type");
            const auto booleans = statement.kind == StmtKind::Assert || statement.kind == StmtKind::Assume || statement.kind == StmtKind::Cover || statement.kind == StmtKind::Intrinsic ? 3u : 2u;
            for (std::size_t i = 1; i < booleans; ++i) {
                auto type = expression(operands[i]);
                if (type->kind != TypeKind::UInt) throw Error(statement.range, "effect predicate and enable must have UInt<1> type");
                constrain(type->width, {}, [](const auto&) { return 1; }, statement.range);
                defer([this, type, range = statement.range] { if (width(type) != 1) throw Error(range, "effect predicate and enable must have UInt<1> type"); });
                if (summarizing_) summaryChecks_.push_back({InterfaceCheck::Kind::ExactlyOne, type->width, 0, statement.range, "effect predicate and enable must have UInt<1> type"});
            }
            if (statement.kind == StmtKind::Printf || statement.kind == StmtKind::Assert || statement.kind == StmtKind::Assume || statement.kind == StmtKind::Intrinsic) {
                const auto start = statement.kind == StmtKind::Printf || statement.kind == StmtKind::Intrinsic ? 3u : 4u;
                for (std::size_t i = start; i < operands.size(); ++i) {
                    auto type = expression(operands[i]);
                    if (!integerKind(type->kind) && type->kind != TypeKind::Clock && type->kind != TypeKind::Reset && type->kind != TypeKind::AsyncReset)
                        throw Error(statement.range, "print argument must have a ground hardware type");
                }
            }
            if (!summarizing_) effects.push_back({id, guard});
        }
    }
}
void Semantics::solve(bool allowUnknownWidths) {
    solveWidths(widths_, constraints_, [&](uint32_t id) -> int64_t& { return widths_[id].value; });
    for (const auto& bits : widths_) if (bits.value < 0) {
        if (allowUnknownWidths) return;
        throw Error(bits.range, "FIRRTL width cannot be inferred from its drivers");
    }
    for (const auto& check : checks_) check();
}
bool Semantics::constantValue(ExprId id) const {
    // Chisel aggregate reset literals are often connected through ordinary
    // wires. Only the selected leaf and overlapping elements constrain it.
    struct Path { ExprId base; std::vector<std::string> fields; std::vector<ExprId> indices; };
    const auto path = [&](auto&& self, ExprId id) -> Path {
        const auto& expr = body.arena.expressions[id];
        if (expr.kind != ExprKind::Field && expr.kind != ExprKind::Index) return {id, {}, {}};
        auto result = self(self, expr.operands[0]);
        if (expr.kind == ExprKind::Field) result.fields.emplace_back(expr.name);
        else result.indices.push_back(expr.operands[1]);
        return result;
    };
    // Checks run after collecting every connection. Share this index and leaf
    // proofs across all register resets in the module.
    if (!constantDriversReady_) {
        for (std::size_t i = 0; i < connections.size(); ++i) {
            const auto& connection = connections[i];
            auto sink = path(path, connection.sink.expression);
            sink.fields.insert(sink.fields.end(), connection.sink.fields.begin(), connection.sink.fields.end());
            const auto& base = body.arena.expressions[sink.base];
            constantDrivers_[{std::string(base.name), sink.fields}].push_back({i, std::move(sink.indices)});
        }
        constantDriversReady_ = true;
    }
    std::set<ConstantSelection> active;
    std::function<bool(ExprId, std::vector<std::string>, std::vector<ExprId>)> expression;
    std::function<bool(int)> guard;
    guard = [&](int id) {
        if (id < 2) return true;
        const auto& branch = guards.branches[id];
        return expression(guards.expressions[branch.variable], {}, {}) && guard(branch.low) && guard(branch.high);
    };
    expression = [&](ExprId id, std::vector<std::string> fields, std::vector<ExprId> indices) {
        auto access = path(path, id);
        access.fields.insert(access.fields.end(), fields.begin(), fields.end());
        access.indices.insert(access.indices.end(), indices.begin(), indices.end());
        id = access.base; fields = std::move(access.fields); indices = std::move(access.indices);
        std::vector<std::optional<int64_t>> selected;
        for (const auto index : indices) {
            selected.push_back(staticIndex(index));
            if (!selected.back() && !expression(index, {}, {})) return false;
        }
        if (expressions[id] && fields.empty()) {
            const auto& values = leavesCached(expressions[id]);
            if (std::any_of(values.begin(), values.end(), [](const auto& leaf) { return !leaf.fields.empty(); }))
                return std::all_of(values.begin(), values.end(), [&](const auto& leaf) { return expression(id, leaf.fields, indices); });
        }
        if (expressions[id] && projected(expressions[id], fields)->constant) return true;
        const auto& expr = body.arena.expressions[id];
        if (expr.kind == ExprKind::Integer || expr.kind == ExprKind::UInt || expr.kind == ExprKind::SInt) return true;
        if (expr.kind == ExprKind::Reference) {
            const std::string name(expr.name);
            const ConstantSelection key{name, fields, selected};
            if (const auto cached = constantValues_.find(key); cached != constantValues_.end()) return cached->second;
            const auto* found = findDeclaration(name);
            if (!found || found->state || found->port || !active.insert(key).second) return false;
            bool result = false;
            if (found->definition) result = expression(*found->definition, fields, indices);
            else if (const auto drivers = constantDrivers_.find({name, fields}); drivers != constantDrivers_.end()) {
                for (const auto& driver : drivers->second) {
                    const auto& connection = connections[driver.connection];
                    if (!connection.guard) continue;
                    bool overlaps = true;
                    for (std::size_t i = 0; i < std::min(selected.size(), driver.indices.size()); ++i) {
                        const auto index = staticIndex(driver.indices[i]);
                        if (index && selected[i] && *index != *selected[i]) { overlaps = false; break; }
                    }
                    if (!overlaps) continue;
                    const bool staticIndices = std::all_of(driver.indices.begin(), driver.indices.end(),
                        [&](const auto index) { return staticIndex(index) || expression(index, {}, {}); });
                    std::vector<ExprId> remaining;
                    if (indices.size() > driver.indices.size()) remaining.assign(indices.begin() + driver.indices.size(), indices.end());
                    if (!staticIndices || !guard(connection.guard) || (!connection.invalid &&
                        !expression(connection.source.expression, connection.source.fields, std::move(remaining)))) {
                        result = false; break;
                    }
                    result = true;
                }
            }
            active.erase(key); constantValues_.emplace(key, result); return result;
        }
        if (expr.kind == ExprKind::Mux)
            return expression(expr.operands[0], {}, {}) && expression(expr.operands[1], fields, indices) && expression(expr.operands[2], fields, indices);
        if (expr.kind != ExprKind::Primitive) return false;
        return std::all_of(expr.operands.begin(), expr.operands.end(), [&](ExprId arg) { return expression(arg, {}, {}); });
    };
    return expression(id, {}, {});
}
void Semantics::normalizeGuards() {
    Guards normalized;
    std::unordered_map<ExprId, int> predicates;
    std::function<int(ExprId)> predicate = [&](ExprId id) {
        if (const auto found = predicates.find(id); found != predicates.end()) return found->second;
        const auto& expr = body.arena.expressions[id];
        int result;
        if (!width(expressions[id])) result = 0;
        else if (expr.kind == ExprKind::UInt || expr.kind == ExprKind::SInt)
            result = literal(expr.literal, expr.kind == ExprKind::SInt, expr.range).bits.back() == '1';
        else if (expr.kind == ExprKind::Primitive && expr.name == "not") result = normalized.negate(predicate(expr.operands[0]));
        else if (expr.kind == ExprKind::Primitive && (expr.name == "and" || expr.name == "or" || expr.name == "xor")) {
            const auto a = predicate(expr.operands[0]), b = predicate(expr.operands[1]);
            if (expr.name == "and") result = normalized.conjunction(a, b);
            else if (expr.name == "or") result = normalized.disjunction(a, b);
            else result = normalized.disjunction(normalized.conjunction(a, normalized.negate(b)), normalized.conjunction(normalized.negate(a), b));
        } else result = normalized.variable(expressionKey(id), id);
        predicates.emplace(id, result); return result;
    };
    std::map<int, int> converted{{0, 0}, {1, 1}};
    std::function<int(int)> convert = [&](int id) {
        if (const auto found = converted.find(id); found != converted.end()) return found->second;
        const auto branch = guards.branches[id];
        const auto condition = predicate(guards.expressions[branch.variable]);
        const auto result = normalized.disjunction(normalized.conjunction(condition, convert(branch.high)),
                                                   normalized.conjunction(normalized.negate(condition), convert(branch.low)));
        converted.emplace(id, result); return result;
    };
    for (auto& connection : connections) connection.guard = convert(connection.guard);
    for (auto& effect : effects) effect.guard = convert(effect.guard);
    for (auto& site : coverageSites) site.guard = convert(site.guard);
    for (auto& [name, declaration] : declarations) declaration.guard = convert(declaration.guard);
    for (auto& [name, memory] : memories) for (auto& port : memory.ports) port.guard = convert(port.guard);
    for (auto& when : whenPredicates) when.guard = predicate(when.expression);
    guards = std::move(normalized);
    constantValues_.clear();
}
void Semantics::prepare() {
    for (const auto& port : body.interface.ports) {
        auto type = declaredType(body.arena, port.type, port.range);
        if (findInterface(body.interface.name)) {
            for (const auto& leaf : leavesCached(type)) {
                auto path = leaf.fields; path.insert(path.begin(), std::string(port.name));
                const auto* resolved = resolvedPort(body.interface.name, path);
                if (!resolved) continue;
                if (resolved->elementWidth >= 0)
                    constrain(leaf.type->width, {}, [bits = resolved->elementWidth](const auto&) { return bits; }, port.range);
                resolvePortReset(leaf.type, *resolved, port.range);
            }
        }
        declarations.emplace(std::string(port.name), Declaration{std::string(port.name), type, port.range, port.direction == LeafDirection::Input ? 1 : 2, {}, true});
        declarationOrder.emplace_back(port.name);
    }
    collect(body.statements); inferMemoryPorts(body.statements);
    declarationCache_.reserve(declarationOrder.size());
    for (const auto& [name, entry] : memoryPorts) {
        const auto& port = memories.at(entry.first).ports[entry.second];
        declarations.at(name).flow = (port.read ? 1 : 0) | (port.write ? 2 : 0);
    }
}
void Semantics::constrainFullReset() {
    const auto module = source.findModule(body.interface.name);
    if (!module) return;
    const auto* fullReset = findFullReset(source, *module);
    if (!fullReset || fullReset->kind == FullResetKind::None) return;
    const auto* target = resolveReference(fullReset->signal, fullReset->range);
    const auto sigType = target->type;
    if (fullReset->kind == FullResetKind::Async) {
        if (sigType->kind != TypeKind::Reset && sigType->kind != TypeKind::AsyncReset)
            throw Error(fullReset->range, "FullResetAnnotation with resetType 'async' requires Reset or AsyncReset");
        unifyReset(sigType, ground(TypeKind::AsyncReset, 1, fullReset->range), fullReset->range);
    } else {
        if (sigType->kind != TypeKind::Reset && sigType->kind != TypeKind::UInt)
            throw Error(fullReset->range, "FullResetAnnotation with resetType 'sync' requires Reset or one-bit UInt");
        unifyReset(sigType, ground(TypeKind::UInt, 1, fullReset->range), fullReset->range);
    }
}
void Semantics::analyze(bool allowUnknownWidths) {
    prepare();
    statements(body.statements, 1); constrainFullReset(); solve(allowUnknownWidths); normalizeGuards();
    for (const auto& [name, declaration] : declarations) {
        if (integerKind(declaration.type->kind)) continue;
        for (const auto& leaf : leavesCached(declaration.type, declaration.flow))
            if (!allowUnknownWidths || width(leaf.type) >= 0) total(leaf);
    }
    analyzed_ = true;
}

std::vector<bool> Semantics::reachableExpressions(std::span<const std::string_view> roots) const {
    const auto& arena = body.arena;
    std::vector<bool> live(arena.expressions.size());
    std::vector<ExprId> pending;
    const auto enqueue = [&](ExprId id) {
        if (!live[id]) {
            live[id] = true;
            pending.push_back(id);
        }
    };
    const auto follow = [&](std::string_view name) {
        const auto found = nodeDeclarations_.find(name);
        if (found != nodeDeclarations_.end()) enqueue(arena.statements[found->second.statement].operands.front());
    };
    const auto containsMux = [&](auto&& self, ExprId id) -> bool {
        const auto& expr = arena.expressions[id];
        if (expr.kind == ExprKind::Mux) return true;
        for (const auto child : expr.operands) if (self(self, child)) return true;
        return false;
    };
    for (const auto id : activeStatements) {
        const auto& statement = arena.statements[id];
        if (statement.kind == StmtKind::Node &&
            (!summarizing_ || !containsMux(containsMux, statement.operands.front()))) continue;
        for (const auto operand : statement.operands) enqueue(operand);
    }
    for (const auto name : roots) follow(name);
    while (!pending.empty()) {
        const auto& expression = arena.expressions[pending.back()];
        pending.pop_back();
        if (expression.kind == ExprKind::Reference) follow(expression.name);
        for (const auto operand : expression.operands) enqueue(operand);
    }
    return live;
}

InterfaceSummary Semantics::interfaceSummary() {
    summarizing_ = true;
    prepare();
    if (core::generationFlag("ingest-prune-nodes") && !nodeDeclarations_.empty()) {
        std::vector<std::string_view> roots;
        if (const auto module = source.findModule(body.interface.name)) {
            if (const auto* fullReset = findFullReset(source, *module); fullReset && fullReset->kind != FullResetKind::None)
                roots.push_back(fullReset->signal);
        }
        summaryLive_ = reachableExpressions(roots);
    }
    // Only a non-literal register initialization can require a driver/guard
    // constant proof. Build those temporary records once for such modules,
    // then retain the proof bit rather than the connections or guard DAG.
    const auto literalExpression = [&](auto&& self, ExprId id) -> bool {
        const auto& expression = body.arena.expressions[id];
        if (expression.kind == ExprKind::UInt || expression.kind == ExprKind::SInt || expression.kind == ExprKind::Integer) return true;
        if (expression.kind != ExprKind::Primitive && expression.kind != ExprKind::Mux) return false;
        return std::all_of(expression.operands.begin(), expression.operands.end(), [&](ExprId operand) { return self(self, operand); });
    };
    for (const auto id : activeStatements) {
        const auto& statement = body.arena.statements[id];
        if (statement.kind == StmtKind::RegReset && !literalExpression(literalExpression, statement.operands[2])) {
            captureSummaryConnections_ = true;
            break;
        }
    }
    statements(body.statements, 1);
    constrainFullReset();
    InterfaceSummary result;
    for (const auto& name : declarationOrder) {
        const auto& decl = declarations.at(name);
        if (!decl.state) continue;
        if (!decl.state->reset) {
            result.hasReg = true;
        } else {
            const auto resetType = expressions.at(*decl.state->reset);
            if (!resetType || resetType->kind != TypeKind::AsyncReset ||
                !decl.state->initial || !literalExpression(literalExpression, *decl.state->initial))
                result.hasNonAsyncRegReset = true;
        }
    }
    result.module_ = body.interface.name;
    std::map<std::string, std::string> targets;
    for (const auto& instance : instances) targets.emplace(instance.name, instance.target);
    for (const auto& name : declarationOrder) {
        const auto& declaration = declarations.at(name);
        const auto instance = targets.find(name);
        if (!declaration.port && instance == targets.end()) continue;
        for (const auto& leaf : leavesCached(declaration.type, declaration.flow)) {
            InterfaceLeaf endpoint;
            endpoint.declaration = name; endpoint.fields = leaf.fields;
            if (instance != targets.end()) endpoint.target = instance->second;
            endpoint.width = leaf.type->width;
            endpoint.resetGroup = resetGroup(leaf.type);
            endpoint.kind = leaf.type->kind; endpoint.range = declaration.range;
            auto& port = endpoint.port;
            port.name = name; port.fieldPath = leaf.fields; port.fieldPath.insert(port.fieldPath.begin(), name);
            for (const auto& field : leaf.fields) port.name += "__DOT__" + field;
            port.direction = leaf.flow == 1 ? LeafDirection::Input : LeafDirection::Output;
            port.elementWidth = static_cast<int32_t>(width(leaf.type)); port.shape = leaf.shape;
            port.shapeFieldDepths = leaf.shapeFieldDepths;
            port.isSigned = leaf.type->kind == TypeKind::SInt; port.isConst = leaf.type->constant;
            port.requiresTypeResolution = port.elementWidth <= 0 ||
                std::find(port.shape.begin(), port.shape.end(), 0) != port.shape.end() || leaf.probe != TypeKind::Unknown;
            const auto kind = leaf.type->kind;
            port.sourceType = kind == TypeKind::Reset ? "Reset" : kind == TypeKind::AsyncReset ? "AsyncReset" :
                kind == TypeKind::Clock ? "Clock" : kind == TypeKind::SInt ? "SInt" : "UInt";
            if (leaf.probe != TypeKind::Unknown)
                port.sourceType = std::string(leaf.probe == TypeKind::Probe ? "Probe<" : "RWProbe<") + port.sourceType + ">";
            result.leaves.push_back(std::move(endpoint));
        }
    }
    result.resets_.reserve(resetParents_.size());
    for (uint32_t i = 0; i < resetParents_.size(); ++i) result.resets_.push_back(resetFlags(i));
    for (auto& check : summaryChecks_) if (check.kind == InterfaceCheck::Kind::ResetConstant) {
        check.right = resetRoot(check.right);
        if (!check.provenConstant) check.provenConstant = constantValue(check.expression);
    }
    result.checks_ = std::move(summaryChecks_);
    // Match analyze(true)'s declaration/leaf order, including known arrays
    // when another local width is still unknown.
    for (const auto& [name, declaration] : declarations) {
        if (integerKind(declaration.type->kind)) continue;
        for (const auto& leaf : leavesCached(declaration.type, declaration.flow)) {
            if (leaf.shape.empty() || std::find(leaf.shape.begin(), leaf.shape.end(), 0) != leaf.shape.end()) continue;
            int64_t maximum = kMaximumWidth;
            for (const auto extent : leaf.shape) maximum /= extent;
            result.limits_.push_back({leaf.type->width, maximum, widths_[leaf.type->width].range});
        }
    }
    result.widths_ = std::move(widths_);
    result.constraints_ = std::move(constraints_);
    // Every calculate closure captures only source views and scalar width-rule
    // operands. No closure in this network borrows the temporary Semantics.
    return result;
}

InterfaceSummary summarizeInterface(const Source& source, const ModuleBody& body,
                                     const FirrtlOptions& options) {
    std::vector<std::string> dependencies;
    std::vector<InterfaceInstance> instances;
    bool scanHasReg = false;
    bool scanHasRegReset = false;
    const auto collectDependencies = [&](auto&& self, std::span<const StmtId> statements,
                                         const std::string& layer) -> void {
        for (const auto id : statements) {
            const auto& statement = body.arena.statements[id];
            if (statement.kind == StmtKind::LayerBlock) {
                const auto path = layer.empty() ? std::string(statement.target) : layer + "." + std::string(statement.target);
                if (layerSelected(path, options.enabledLayers))
                    self(self, statement.body, path);
                continue;
            }
            if (statement.kind == StmtKind::Instance) {
                dependencies.emplace_back(statement.target);
                instances.push_back({std::string(statement.name), std::string(statement.target), statement.range});
            } else if (statement.kind == StmtKind::Reg) {
                scanHasReg = true;
            } else if (statement.kind == StmtKind::RegReset) {
                scanHasRegReset = true;
            }
            self(self, statement.body, layer); self(self, statement.otherwise, layer);
        }
    };
    collectDependencies(collectDependencies, body.statements, {});
    uint32_t nextFullResetSuffix = 0;
    const auto recordFullResetSuffix = [&](std::string_view name) {
        constexpr std::string_view kPrefix = "_full_reset_";
        if (!name.starts_with(kPrefix)) return;
        const auto tail = name.substr(kPrefix.size());
        if (tail.empty()) return;
        uint32_t value = 0;
        const auto [end, ec] = std::from_chars(tail.data(), tail.data() + tail.size(), value);
        if (ec == std::errc{} && end == tail.data() + tail.size() && value < std::numeric_limits<uint32_t>::max())
            nextFullResetSuffix = std::max(nextFullResetSuffix, value + 1);
    };
    for (const auto& port : body.interface.ports) recordFullResetSuffix(port.name);
    for (const auto& stmt : body.arena.statements)
        if (!stmt.name.empty()) recordFullResetSuffix(stmt.name);
    InterfaceSummary result;
    try {
        Semantics semantics(source, body, options);
        result = semantics.interfaceSummary();
    } catch (const Error&) {
        // Keep dependency order available even when this module has an error.
        // The coordinator reports it after visiting children, as before.
        result.failure_ = std::current_exception();
        result.hasReg = scanHasReg;
        result.hasNonAsyncRegReset = scanHasRegReset;
    }
    result.dependencies = std::move(dependencies);
    result.instances = std::move(instances);
    result.nextFullResetSuffix = nextFullResetSuffix;
    return result;
}

InterfaceSummary InterfaceSummary::withAddedFullResetPort(const std::string& name, FullResetKind kind, Range range) const {
    InterfaceSummary copy = *this;
    const auto widthId = static_cast<uint32_t>(copy.widths_.size());
    copy.widths_.push_back({1, true, range, {}});
    InterfaceLeaf endpoint;
    endpoint.declaration = name;
    endpoint.width = widthId;
    endpoint.resetGroup = 0;
    endpoint.kind = kind == FullResetKind::Async ? TypeKind::AsyncReset : TypeKind::UInt;
    endpoint.range = range;
    auto& port = endpoint.port;
    port.name = name;
    port.fieldPath = {name};
    port.direction = LeafDirection::Input;
    port.elementWidth = 1;
    port.isSigned = false;
    port.isConst = false;
    port.requiresTypeResolution = false;
    port.sourceType = kind == FullResetKind::Async ? "AsyncReset" : "UInt";
    copy.leaves.push_back(std::move(endpoint));
    return copy;
}

std::shared_ptr<const InterfaceSummary> sharedInterfaceSummary(std::shared_ptr<const Source> source,
                                                              std::size_t module,
                                                              const FirrtlOptions& options, bool discardBody) {
    if (!source || module >= source->modules().size()) throw std::invalid_argument("invalid FIRRTL module index");
    auto cached = moduleCache(*source, module);
    std::lock_guard lock(cached->mutex);
    if (!cached->summarized || cached->summaryLayers != options.enabledLayers) {
        cached->parseLocked(*source, module);
        if (!cached->body || std::any_of(cached->diagnostics.begin(), cached->diagnostics.end(),
            [](const auto& diagnostic) { return diagnostic.kind == IngestSeverity::Error; }))
            throw std::invalid_argument("cannot summarize an unparsed FIRRTL module");
        cached->summary.reset(); cached->summaryFailure = {};
        cached->summaryLayers = options.enabledLayers;
        try {
            cached->summary = std::make_shared<const InterfaceSummary>(
                summarizeInterface(*source, *cached->body, options));
        } catch (...) {
            cached->summaryFailure = std::current_exception();
        }
        cached->summarized = true;
    }
    if (cached->summaryFailure) std::rethrow_exception(cached->summaryFailure);
    if (discardBody) {
        cached->body.reset();
        cached->parsed = false;
        cached->fullResetApplied = false;
    }
    return cached->summary;
}

InterfaceEvaluation InterfaceSummary::evaluate(const std::map<std::string, ModuleSignature>& interfaces) const {
    if (failure_) std::rethrow_exception(failure_);
    InterfaceEvaluation result;
    result.widths.reserve(widths_.size());
    for (const auto& width : widths_) result.widths.push_back(width.value);
    result.resets = resets_;
    std::map<std::string_view, std::map<std::vector<std::string>, const PortLeafSignature*>> ports;
    for (const auto& endpoint : leaves) {
        const std::string_view module = endpoint.target.empty() ? std::string_view(module_) : std::string_view(endpoint.target);
        auto indexed = ports.find(module);
        if (indexed == ports.end()) {
            const auto signature = interfaces.find(std::string(module));
            if (signature == interfaces.end()) continue;
            std::map<std::vector<std::string>, const PortLeafSignature*> byPath;
            for (const auto& port : signature->second.ports) byPath.emplace(port.fieldPath, &port);
            indexed = ports.emplace(module, std::move(byPath)).first;
        }
        const auto& path = endpoint.target.empty() ? endpoint.port.fieldPath : endpoint.fields;
        const auto found = indexed->second.find(path);
        if (found == indexed->second.end()) {
            if (endpoint.target.empty()) continue;
            throw Error(endpoint.range, "instance port missing from resolved interface");
        }
        const auto& port = *found->second;
        if (!endpoint.target.empty() && port.shape != endpoint.port.shape)
            throw Error(endpoint.range, "instance array geometry differs from resolved interface");
        if (!widths_[endpoint.width].fixed && port.elementWidth >= 0)
            result.widths[endpoint.width] = std::max(result.widths[endpoint.width], static_cast<int64_t>(port.elementWidth));
        if (endpoint.kind == TypeKind::Reset) {
            const auto payload = portPayload(port.sourceType);
            if (payload == "Reset") continue;
            auto& flags = result.resets[endpoint.resetGroup];
            flags |= payload == "AsyncReset" ? 2 : 1;
            if (flags == 3) throw Error(endpoint.range, "Reset is connected to both synchronous and asynchronous resets");
        }
    }
    solveWidths(widths_, constraints_, [&](uint32_t id) -> int64_t& { return result.widths[id]; });
    if (std::none_of(result.widths.begin(), result.widths.end(), [](int64_t width) { return width < 0; })) {
        for (const auto& check : checks_) {
            bool valid = true;
            if (check.kind == InterfaceCheck::Kind::ExactlyOne) valid = result.widths[check.left] == 1;
            else if (check.kind == InterfaceCheck::Kind::AtMostOne) valid = result.widths[check.left] <= 1;
            else if (check.kind == InterfaceCheck::Kind::Equal) valid = result.widths[check.left] == result.widths[check.right];
            else if (check.kind == InterfaceCheck::Kind::ResetConstant) {
                const bool asynchronous = check.resetKind == TypeKind::AsyncReset ||
                    (check.resetKind == TypeKind::Reset && result.resets[check.right] == 2);
                valid = !asynchronous || check.provenConstant;
            }
            if (!valid) throw Error(check.range, std::string(check.message));
        }
    }
    for (const auto& limit : limits_)
        if (result.widths[limit.width] >= 0 && result.widths[limit.width] > limit.maximum)
            throw Error(limit.range, "FIRRTL Vector total width exceeds GRH range");
    return result;
}

int64_t Semantics::width(const TypePtr& type) const { return widths_.at(type->width).value; }
TypeKind Semantics::resolvedKind(const TypePtr& type) const {
    return type->kind == TypeKind::Reset ? (resetFlags(type->reset) == 2 ? TypeKind::AsyncReset : TypeKind::UInt) : type->kind;
}
uint32_t Semantics::resetGroup(const TypePtr& type) const {
    auto id = type->reset;
    while (resetParents_[id] != id) id = resetParents_[id];
    return id;
}
unsigned Semantics::resetConstraint(const TypePtr& type) const { return resetFlags(type->reset); }
std::vector<Leaf> Semantics::leaves(const TypePtr& type, int flow) const {
    return computeLeaves(type, flow);
}
const std::vector<Leaf>& Semantics::leavesCached(const TypePtr& type, int flow) const {
    const auto key = std::pair{type.get(), flow};
    if (const auto found = leavesCache_.find(key); found != leavesCache_.end())
        return found->second->leaves;
    const auto& entry = leafStorage_.emplace_back(CachedLeaves{type, computeLeaves(type, flow)});
    leavesCache_.emplace(key, &entry);
    return entry.leaves;
}
std::vector<Leaf> Semantics::computeLeaves(const TypePtr& type, int flow) const {
    std::vector<Leaf> result;
    const auto visit = [&](auto&& self, const TypePtr& current, Leaf leaf) -> void {
        if (current->kind == TypeKind::Probe || current->kind == TypeKind::RWProbe) {
            leaf.probe = current->kind;
            if (layerEnabled(current->layer)) self(self, current->element, std::move(leaf));
        }
        else if (current->kind == TypeKind::Vector) {
            leaf.shape.push_back(current->extent);
            leaf.shapeFieldDepths.push_back(leaf.fields.size() + 1);
            self(self, current->element, std::move(leaf));
        }
        else if (current->kind == TypeKind::Bundle) {
            for (const auto& field : current->fields) { auto child = leaf; child.fields.push_back(field.name); if (field.flip) child.flow = reversed(child.flow); self(self, field.type, std::move(child)); }
        } else { leaf.type = current; result.push_back(std::move(leaf)); }
    };
    visit(visit, type, Leaf{nullptr, {}, {}, flow}); return result;
}
int64_t Semantics::total(const Leaf& leaf) const {
    int64_t bits = width(leaf.type);
    if (leaf.shape.empty()) return bits;
    if (std::find(leaf.shape.begin(), leaf.shape.end(), 0) != leaf.shape.end()) return 0;
    for (const auto extent : leaf.shape) {
        if (extent && bits > kMaximumWidth / extent) throw Error(widths_[leaf.type->width].range, "FIRRTL Vector total width exceeds GRH range");
        bits *= extent;
    }
    return bits;
}
TypePtr Semantics::projected(const TypePtr& type, const std::vector<std::string>& fields) const {
    const TypePtr* current = &type;
    const auto unwrap = [&] {
        while ((*current)->kind == TypeKind::Vector || (*current)->kind == TypeKind::Probe ||
               (*current)->kind == TypeKind::RWProbe) current = &(*current)->element;
    };
    for (const auto& name : fields) {
        unwrap();
        const auto* found = findField(*current, name);
        if (!found) throw std::logic_error("invalid FIRRTL leaf projection");
        current = &found->type;
    }
    unwrap();
    return *current;
}
std::optional<int64_t> Semantics::staticIndex(ExprId id) const {
    const auto& expr = body.arena.expressions[id];
    if (expr.kind == ExprKind::Integer) return integer64({TokenKind::Number, expr.literal, expr.range}, true);
    if (expr.kind == ExprKind::UInt) {
        const auto value = literal(expr.literal, false, expr.range);
        if (value.bits.size() > 62) return {};
        int64_t result = 0; for (const char bit : value.bits) result = result * 2 + bit - '0'; return result;
    }
    return {};
}
} // namespace wolvrix::lib::ingest::firrtl::detail
