#include "annotations.hpp"

#include <algorithm>
#include <charconv>
#include <set>

namespace wolvrix::lib::ingest::firrtl::detail {
namespace {

struct Group {
    const Annotation* source = nullptr;
    std::vector<const Annotation*> sinks;
};

struct Parent {
    std::size_t module;
    std::string_view instance;
};

// Static component paths are shared by type selection and AST construction.
struct Selection {
    std::string_view name;
    int64_t index = -1;
};

std::vector<Selection> selections(std::string_view path, Range range) {
    std::vector<Selection> result;
    for (;;) {
        if (!result.empty() && path.starts_with('[')) {
            path.remove_prefix(1);
            const auto end = path.find(']');
            if (end == std::string_view::npos) throw Error(range, "unterminated wiring index");
            const auto number = path.substr(0, end);
            int64_t index;
            const auto [next, ec] = std::from_chars(number.data(), number.data() + number.size(), index);
            if (ec != std::errc{} || next != number.data() + number.size() || index < 0 ||
                number.front() == '-' || (number.size() > 1 && number.front() == '0'))
                throw Error(range, "wiring requires a nonnegative static index");
            result.push_back({number, index});
            path.remove_prefix(end + 1);
        } else {
            if (!result.empty()) {
                if (!path.starts_with('.')) throw Error(range, "invalid wiring component path");
                path.remove_prefix(1);
            }
            const auto name = path.substr(0, path.find_first_of(".["));
            if (!identifier(name, !result.empty())) throw Error(range, "invalid wiring component name");
            result.push_back({name});
            path.remove_prefix(name.size());
        }
        if (path.empty()) return result;
    }
}

std::string component(const Annotation& a) {
    const auto sep = a.target.find('>');
    if (sep == std::string::npos || a.target.find('/') != std::string::npos)
        throw Error(a.range, "wiring requires a local component target: " + a.target);
    return a.target.substr(sep + 1);
}

// Type IDs are local to each arena. Keep names borrowed from the immutable source.
TypeId copyType(const Arena& from, TypeId id, Arena& to) {
    auto type = from.types.at(id);
    if (type.element) type.element = copyType(from, type.element, to);
    for (auto& field : type.fields) field.type = copyType(from, field.type, to);
    return to.intern(std::move(type));
}

TypeId sinkType(Source::Impl& impl, const ModuleBody& body, const Annotation& sink) {
    const auto target = component(sink);
    const auto path = selections(target, sink.range);
    TypeId id = 0;
    for (const auto& port : body.interface.ports)
        if (port.name == path.front().name) id = port.type;
    for (const auto& stmt : body.arena.statements)
        if (stmt.name == path.front().name && (stmt.kind == StmtKind::Wire || stmt.kind == StmtKind::Reg ||
                                               stmt.kind == StmtKind::RegReset)) id = stmt.type;
    if (!id) throw Error(sink.range, "expected a wire, register or port at wiring sink " + sink.target);
    id = copyType(body.arena, id, impl.arena);
    for (std::size_t i = 1; i < path.size(); ++i) {
        while (impl.arena.types[id].kind == TypeKind::Alias) {
            const auto name = impl.arena.types[id].name;
            const auto alias = std::find_if(impl.aliases.begin(), impl.aliases.end(),
                                            [&](const auto& a) { return a.name == name; });
            if (alias == impl.aliases.end()) throw Error(sink.range, "unknown wiring type alias");
            id = alias->type;
        }
        const auto& type = impl.arena.types[id];
        if (path[i].index >= 0) {
            if (type.kind != TypeKind::Vector || path[i].index >= type.extent)
                throw Error(sink.range, "invalid wiring vector index in " + sink.target);
            id = type.element;
        } else {
            const auto field = std::find_if(type.fields.begin(), type.fields.end(),
                                            [&](const auto& f) { return f.name == path[i].name; });
            if (field == type.fields.end()) throw Error(sink.range, "unknown wiring field in " + sink.target);
            id = field->type;
        }
    }
    return id;
}

ExprId reference(Arena& arena, std::string_view path, Range range) {
    ExprId id = 0;
    bool first = true;
    for (const auto& part : selections(path, range)) {
        Expression expr;
        expr.range = range;
        if (!first) expr.operands.push_back(id);
        if (part.index >= 0) {
            Expression index;
            index.kind = ExprKind::Integer;
            index.literal = part.name;
            index.range = range;
            expr.kind = ExprKind::Index;
            expr.operands.push_back(arena.expressions.size());
            arena.expressions.push_back(std::move(index));
        } else {
            expr.kind = first ? ExprKind::Reference : ExprKind::Field;
            expr.name = part.name;
        }
        first = false;
        id = arena.expressions.size();
        arena.expressions.push_back(std::move(expr));
    }
    return id;
}

} // namespace

void planWiring(const std::shared_ptr<Source>& source) {
    const auto text = source->annotations();
    if (text.find("firrtl.passes.wiring.") == text.npos && text.find("\\u") == text.npos) return;
    const auto annotations = readAnnotations(*source);
    std::map<std::string, Group> groups;
    std::set<std::pair<std::string, std::string>> destinations;
    for (const auto& a : annotations.records) {
        if (!a.kind.starts_with("firrtl.passes.wiring.")) continue;
        const auto& pin = a.fields.at("pin");
        if (pin.empty()) throw Error(a.range, "empty FIRRTL wiring pin");
        auto& group = groups[pin];
        if (a.kind.ends_with(".SourceAnnotation")) {
            if (group.source) throw Error(a.range, "duplicate wiring source for pin " + pin);
            group.source = &a;
        } else {
            if (!destinations.emplace(a.module, component(a)).second)
                throw Error(a.range, "multiple wiring drivers for " + a.target);
            group.sinks.push_back(&a);
        }
    }
    if (groups.empty()) return;

    auto& impl = Access::get(*source);
    std::vector<std::vector<Parent>> parents(impl.modules.size());
    std::unordered_set<std::string_view> names;
    std::vector<std::shared_ptr<const ModuleBody>> bodies;
    for (std::size_t i = 0; i < impl.modules.size(); ++i) {
        const auto parsed = parseSharedModule(source, i);
        if (!parsed.success()) return; // The normal scan reports these parser diagnostics.
        bodies.push_back(parsed.sharedBody);
        for (const auto& port : impl.modules[i].ports) names.insert(port.name);
        for (const auto& stmt : parsed.sharedBody->arena.statements) {
            if (!stmt.name.empty()) names.insert(stmt.name);
            if (stmt.kind == StmtKind::Instance)
                parents[*source->findModule(stmt.target)].push_back({i, stmt.name});
        }
    }
    // Do not add a port to a shared module when the target does not uniquely
    // identify an instance. Other instances would acquire an undriven port.
    const auto ancestry = [&](const Annotation& a) {
        auto m = *source->findModule(a.module);
        if (impl.modules[m].kind != ModuleKind::Module) throw Error(a.range, "wiring requires a module body");
        std::vector<std::size_t> path{m};
        while (impl.modules[m].name != source->circuit()) {
            if (parents[m].size() != 1 || path.size() >= impl.modules.size())
                throw Error(a.range, "missing, cyclic or ambiguous wiring instance path for " + a.target);
            m = parents[m].front().module;
            path.push_back(m);
        }
        return path;
    };

    std::size_t next = 0;
    for (const auto& [pin, group] : groups) {
        if (!group.source) throw Error(group.sinks.front()->range, "missing wiring source for pin " + pin);
        const auto& src = *group.source;
        if (group.sinks.empty()) throw Error(src.range, "missing wiring sink for pin " + pin);
        const auto up = ancestry(src);
        const auto signal = component(src);
        const auto root = selections(signal, src.range).front().name;
        const auto& body = *bodies[up.front()];
        const auto named = [&](const auto& decl) { return decl.name == root; };
        if (std::none_of(body.interface.ports.begin(), body.interface.ports.end(), named) &&
            std::none_of(body.arena.statements.begin(), body.arena.statements.end(), named))
            throw Error(src.range, "unknown wiring source " + src.target);
        std::string name;
        do { name = "_wiring_" + std::to_string(next++); } while (names.contains(name));
        std::set<std::size_t> routed;
        const auto port = [&](std::size_t m, LeafDirection direction, TypeId type, Range range) {
            auto& storage = impl.wiring[m].ports.emplace_back(name);
            impl.modules[m].ports.push_back({storage, direction, type, range});
        };
        for (const auto* sink : group.sinks) {
            const auto target = component(*sink);
            for (auto pos = target.find_first_of(".["); pos != target.npos; pos = target.find_first_of(".[", pos + 1))
                if (destinations.contains({sink->module, target.substr(0, pos)}))
                    throw Error(sink->range, "overlapping wiring sinks at " + sink->target);
            const auto down = ancestry(*sink);
            const auto type = sinkType(impl, *bodies[down.front()], *sink);
            auto i = up.size(), j = down.size();
            while (i && j && up[i - 1] == down[j - 1]) { --i; --j; }
            std::string value = signal;
            for (std::size_t k = 0; k < i; ++k) {
                const auto m = up[k];
                if (routed.insert(m).second) {
                    port(m, LeafDirection::Output, type, src.range);
                    impl.wiring[m].connects.push_back({name, value, src.range});
                }
                value = std::string(parents[m].front().instance) + "." + name;
            }
            while (j) {
                const auto m = down[--j];
                if (routed.insert(m).second) {
                    port(m, LeafDirection::Input, type, sink->range);
                    const auto& parent = parents[m].front();
                    const auto input = std::string(parent.instance) + "." + name;
                    impl.wiring[parent.module].connects.push_back({input, value, sink->range});
                }
                value = name;
            }
            impl.wiring[down.front()].connects.push_back({target, value, sink->range});
        }
    }
    // Reparse affected bodies with their expanded interfaces. Keep the plan in
    // Source so a later cache eviction and lazy parse produce the same AST.
    for (const auto& [m, wiring] : impl.wiring) releaseParsedModule(*source, m);
}

void applyWiring(const Source& source, std::size_t module, ModuleBody& body) {
    const auto& plans = Access::get(source).wiring;
    const auto plan = plans.find(module);
    if (plan == plans.end()) return;
    const auto& ports = source.modules()[module].ports;
    for (std::size_t i = body.interface.ports.size(); i < ports.size(); ++i) {
        auto p = ports[i];
        p.type = copyType(source.arena(), p.type, body.arena);
        body.interface.ports.push_back(p);
    }
    // Last-connect semantics replace a sink's default, including invalidation.
    for (const auto& link : plan->second.connects) {
        Statement stmt;
        stmt.kind = StmtKind::Connect;
        stmt.range = link.range;
        stmt.target = "wiring";
        stmt.operands = {reference(body.arena, link.sink, link.range), reference(body.arena, link.source, link.range)};
        body.statements.push_back(body.arena.statements.size());
        body.arena.statements.push_back(std::move(stmt));
    }
}

} // namespace wolvrix::lib::ingest::firrtl::detail
