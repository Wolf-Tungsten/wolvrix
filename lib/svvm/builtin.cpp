#include "runtime.hpp"
#include <cmath>
#include <iomanip>
#include <set>
#include <sstream>

namespace wolvrix::svvm::runtime {
std::string Runtime::format(const CallExpression& c, size_t first, Env f) {
    auto a = c.arguments();
    std::ostringstream output;
    for (size_t n = first; n < a.size(); ++n) {
        auto v = eval(*a[n], f);
        if (!v.isString() && a[n]->kind != K::StringLiteral) {
            output << (v.isInteger() ? std::to_string(integer(v)) : v.toString());
            continue;
        }
        auto text = str(v);
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] != '%' || i + 1 == text.size()) {
                output << text[i];
                continue;
            }
            const auto start = ++i;
            while (i < text.size() && (isdigit(text[i]) || text[i] == '-' || text[i] == '.'))
                ++i;
            if (i >= text.size()) fail(c.sourceRange.start(), "invalid format");
            if (text[i] == '%') {
                output << '%';
                continue;
            }
            if (text[i] == 'm') {
                if (f->method)
                    output << f->method->getParentScope()->asSymbol().name << "::" << f->method->name;
                else
                    output << compilation.getRoot().topInstances.front()->name;
                continue;
            }
            if (++n >= a.size()) fail(c.sourceRange.start(), "missing format argument " + text);
            V arg = eval(*a[n], f);
            switch (tolower(text[i])) {
                case 's':
                    output << str(arg);
                    break;
                case 't': {
                    auto t = ticks(arg, timeScale(f), c.sourceRange.start());
                    if (!timeFormat) {
                        output << t;
                        break;
                    }
                    auto& fmt = *timeFormat;
                    std::ostringstream time;
                    time << std::fixed << std::setprecision(fmt.digits)
                         << t * static_cast<long double>(precisionFs) * std::pow(10.L, -15 - fmt.units)
                         << fmt.suffix;
                    output << std::setw(i == start ? fmt.width : 0) << time.str();
                    break;
                }
                case 'f': {
                    auto dot = text.find('.', start);
                    int digits = dot < i && dot + 1 < i ? std::stoi(text.substr(dot + 1, i - dot - 1)) : 6;
                    if (digits > 100) fail(c.sourceRange.start(), "format precision too large");
                    output << std::fixed << std::setprecision(digits) << arg.convertToReal().real().v;
                    break;
                }
                case 'd':
                    output << arg.integer().toString(LiteralBase::Decimal, false);
                    break;
                case 'h':
                case 'x':
                    output << arg.integer().toString(LiteralBase::Hex, false);
                    break;
                case 'b':
                    output << arg.integer().toString(LiteralBase::Binary, false);
                    break;
                case 'c':
                    output << char(integer(arg));
                    break;
                case 'p':
                    output << arg.toString();
                    break;
                default:
                    fail(c.sourceRange.start(), "format " + text);
            }
        }
    }
    return output.str();
}

V Runtime::builtin(const CallExpression& c, Env f) {
    auto loc = c.sourceRange.start();
    auto name = c.getSubroutineName();
    auto a = c.arguments();
    auto get = [&](size_t i) {
        if (i >= a.size()) fail(loc, "missing argument for " + std::string(name));
        return eval(*a[i], f);
    };
    auto target = [&](size_t i) -> V& {
        auto* t = i < a.size() ? ref(*a[i], f) : nullptr;
        if (!t) fail(loc, "expected variable for " + std::string(name));
        return *t;
    };
    if (name == "$dumpfile") {
        if (vcd.is_open()) fail(loc, "$dumpfile after tracing started");
        vcdPath = str(get(0));
        return {};
    }
    if (name == "$dumpvars") {
        selectDump(c, f);
        return {};
    }
    if (name == "constraint_mode" && c.isSystemCall()) {
        auto* expr = a[0];
        auto* sym = expr->getSymbolReference();
        if (!sym || sym->kind != SymbolKind::ConstraintBlock)
            fail(loc, "expected named constraint block " + std::string(toString(expr->kind)));
        if (sym->as<ConstraintBlockSymbol>().flags.has(ConstraintBlockFlags::Static))
            fail(loc, "static constraint_mode is unsupported");
        auto receiver = f->self;
        if (expr->kind == K::MemberAccess)
            receiver = integer(eval(expr->as<MemberAccessExpression>().value(), f));
        if (!receiver) fail(loc, "null constraint receiver");
        auto& disabled = heap.at(receiver).disabledConstraints;
        if (a.size() == 1) return num(!disabled.contains(sym->name));
        if (get(1).isTrue())
            disabled.erase(sym->name);
        else
            disabled.insert(sym->name);
        return {};
    }
    if (name == "$past" || name == "$fell" || name == "$rose" || name == "$stable" || name == "$changed") {
        if (f != sampled || !sampled ||
            (a.size() != 1 && !(name == "$past" && a.size() == 2 && integer(get(1)) == 1)))
            fail(loc, "expected a one-cycle sampled value in a clocked property");
        auto old = current->previousSample ? eval(*a[0], current->previousSample) : initial(*a[0]->type);
        if (name == "$past") return old;
        auto value = get(0);
        if (name == "$stable") return flag(old == value);
        if (name == "$changed") return flag(old != value);
        V lsb = value.integer().slice(0, 0);
        V prev = old.integer().slice(0, 0);
        return flag(name == "$rose" ? lsb.isTrue() && !prev.isTrue() : lsb.isFalse() && !prev.isFalse());
    }
    if (name == "$signed" || name == "$unsigned") {
        auto value = get(0);
        value.integer().setSigned(name == "$signed");
        return value;
    }
    if (name == "$isunknown") return flag(get(0).hasUnknown());
    if (name == "$finish") throw Finish{};
    if (name == "$fatal" || name == "$error") fail(loc, format(c, name == "$fatal" ? 1 : 0, f));
    if (name == "$fopen") {
        if (a.size() != 2) fail(loc, "expected $fopen(path, mode)");
        auto path = str(get(0));
        auto mode = str(get(1));
        static const std::set<std::string> modes{
            "r", "w", "a", "r+", "w+", "a+", "rb", "wb", "ab",
            "r+b", "w+b", "a+b", "rb+", "wb+", "ab+"};
        if (!modes.contains(mode) || path.find('\0') != std::string::npos) return num(0);
        auto* file = std::fopen(path.c_str(), mode.c_str());
        if (!file) return num(0);
        auto fd = nextFile++;
        files.emplace(fd, std::shared_ptr<std::FILE>(file, std::fclose));
        return num(fd);
    }
    if (name == "$fclose") {
        files.erase(uint32_t(integer(get(0))));
        return {};
    }
    if (name == "$fflush" || name == "$fdisplay" || name == "$fwrite") {
        if (name == "$fflush" && a.empty()) {
            std::cout.flush();
            std::fflush(nullptr);
            return {};
        }
        auto fd = uint32_t(integer(get(0)));
        // Formatting can call user functions that close the descriptor.
        std::string text;
        if (name != "$fflush") text = format(c, 1, f);
        auto it = files.find(fd);
        auto* stream = it != files.end() ? it->second.get() :
                       fd == 1 || fd == 0x80000001u ? stdout : fd == 0x80000002u ? stderr : nullptr;
        if (name == "$fflush") {
            if (stream) std::fflush(stream);
            return {};
        }
        if (name == "$fdisplay") text += '\n';
        if (stream) std::fwrite(text.data(), 1, text.size(), stream);
        return {};
    }
    if (name == "$display" || name == "$write") {
        std::cout << format(c, 0, f);
        if (name.ends_with("display")) std::cout << '\n';
        return {};
    }
    if (name == "$sformatf" || name == "$psprintf") return format(c, 0, f);
    if (name == "$sformat" || name == "$swrite") {
        target(0) = format(c, 1, f);
        return {};
    }
    if (name == "$timeformat") {
        if (a.size() != 4) fail(loc, "expected four arguments to $timeformat");
        auto unit = integer(get(0)), digits = integer(get(1)), width = integer(get(3));
        if (unit < -15 || unit > 0 || digits < 0 || digits > 100 || width < 0 || width > 10000)
            fail(loc, "invalid $timeformat");
        timeFormat = TimeFormat{int(unit), int(digits), str(get(2)), int(width)};
        return {};
    }
    if (name == "$time") return id(uint64_t(localTime(f) + 0.5));
    if (name == "$realtime") return real_t(localTime(f));
    if (name == "rand_mode" && c.isSystemCall()) {
        auto* field = &target(0);
        if (a.size() == 1) return num(!randDisabled.contains(field));
        if (get(1).isTrue())
            randDisabled.erase(field);
        else
            randDisabled.insert(field);
        return {};
    }
    if (name == "randomize") return randomize(c, f);
    if (name == "$urandom" || name == "$random") {
        if (!a.empty()) random.seed(integer(get(0)));
        return SVInt(32, random(), name == "$random");
    }
    if (name == "$urandom_range") {
        auto hi = uint32_t(integer(get(0))), lo = a.size() > 1 ? uint32_t(integer(get(1))) : 0;
        if (lo > hi) std::swap(lo, hi);
        return SVInt(32, std::uniform_int_distribution<uint32_t>(lo, hi)(random), false);
    }
    if (name == "$test$plusargs" || name == "$value$plusargs") {
        auto fmt = str(get(0));
        auto prefix = "+" + fmt.substr(0, fmt.find('%'));
        for (auto& arg : args)
            if (arg.starts_with(prefix)) {
                if (a.size() > 1)
                    target(1) = fmt.ends_with("s") ? V(arg.substr(prefix.size()))
                                                   : num(std::stoll(arg.substr(prefix.size())));
                return flag(true);
            }
        return flag(false);
    }
    if (name == "$cast") {
        auto value = get(1);
        auto* dest = a[0];
        if (dest->kind == K::Assignment) dest = &dest->as<AssignmentExpression>().left();
        if (dest->type->isEnum()) {
            auto& type = dest->type->getCanonicalType().as<EnumType>();
            for (auto& item : type.membersOfType<EnumValueSymbol>()) {
                if (item.getValue() == value) {
                    store(*dest, f, item.getValue());
                    return flag(true);
                }
            }
            return flag(false);
        }
        if (dest->type->isClass() && integer(value)) {
            auto* cls = heap.at(integer(value)).type;
            while (cls && cls != &dest->type->getCanonicalType()) {
                auto* base = cls->getBaseClass();
                cls = base ? &base->getCanonicalType().as<ClassType>() : nullptr;
            }
            if (!cls) return flag(false);
        }
        store(*dest, f, value);
        return flag(true);
    }
    if (name == "$bits") return num(a[0]->type->getBitstreamWidth());
    if (name == "$typename") return a[0]->type->toString();
    if (name == "self") return id(current->pid);
    auto stateGenerator = [&]() -> std::mt19937& {
        if (c.thisClass() && c.thisClass()->type->getCanonicalType().name != "process") {
            auto handle = integer(eval(*c.thisClass(), f));
            if (!handle) fail(loc, "null random state receiver");
            return generator(handle);
        }
        return random;
    };
    if (name == "get_randstate") {
        std::ostringstream out;
        out << stateGenerator();
        return out.str();
    }
    if (name == "set_randstate") {
        std::istringstream in(str(get(a.size() - 1)));
        std::mt19937 restored;
        if (!(in >> restored)) fail(loc, "invalid random state");
        stateGenerator() = restored;
        return {};
    }
    if (name == "srandom") {
        auto seed = integer(get(a.size() - 1));
        stateGenerator().seed(seed);
        return {};
    }
    if (name == "kill" || name == "status" || name == "await") {
        auto pid = integer(c.thisClass() ? eval(*c.thisClass(), f) : get(0));
        auto& p = processes.at(pid - 1);
        if (name == "kill") {
            kill(pid);
            if (current->killed) throw Stop{};
            return {};
        }
        if (name == "await") {
            wait([&p] { return p.done; });
            return {};
        }
        return num(p.killed ? 4 : p.done ? 0 : p.queued || &p == current ? 1 : 2);
    }
    if (name == "len") return num(str(get(0)).size());
    if (name == "substr") {
        auto s = str(get(0));
        auto first = integer(get(1)), last = integer(get(2));
        if (first < 0 || last < first || size_t(last) >= s.size()) return std::string();
        return s.substr(first, last - first + 1);
    }
    if (name == "getc") {
        auto s = str(get(0));
        auto i = integer(get(1));
        return num(size_t(i) < s.size() ? uint8_t(s[i]) : 0);
    }
    if (name == "tolower" || name == "toupper") {
        auto s = str(get(0));
        for (auto& ch : s)
            ch = char(name == "tolower" ? tolower(uint8_t(ch)) : toupper(uint8_t(ch)));
        return s;
    }
    if (name == "itoa") {
        target(0) = std::to_string(integer(get(1)));
        return {};
    }
    if (name == "atoi") return num(std::atoi(str(get(0)).c_str()));
    if (!a.empty() && a[0]->type->isEnum()) {
        auto& type = a[0]->type->getCanonicalType().as<EnumType>();
        std::vector<const EnumValueSymbol*> entries;
        for (auto& item : type.membersOfType<EnumValueSymbol>())
            entries.push_back(&item);
        if (name == "num") return num(entries.size());
        if (name == "first") return entries.front()->getValue();
        if (name == "last") return entries.back()->getValue();
        auto value = get(0);
        for (size_t i = 0; i < entries.size(); ++i) {
            if (entries[i]->getValue() != value) continue;
            if (name == "name") return std::string(entries[i]->name);
            auto step = a.size() > 1 ? integer(get(1)) : 1;
            if (name == "prev") step = -step;
            return entries[(int64_t(i) + step % int64_t(entries.size()) + entries.size()) % entries.size()]
                ->getValue();
        }
        return name == "name" ? V(std::string()) : initial(type);
    }
    if (name == "size" || name == "num") return num(get(0).size());
    if ((name == "sort" || name == "rsort") && c.isSystemCall()) {
        auto [expr, var] = std::get<1>(c.subroutine).getIteratorInfo();
        auto& q = *target(0).queue();
        std::vector<std::pair<V, V>> keyed;
        for (auto& value : q) {
            if (var) f->slots[var] = value;
            keyed.emplace_back(expr ? eval(*expr, f) : value, value);
        }
        if (var) f->slots.erase(var);
        std::stable_sort(keyed.begin(), keyed.end(), [&](auto& x, auto& y) {
            return name == "sort" ? x.first < y.first : x.first > y.first;
        });
        for (size_t i = 0; i < q.size(); ++i)
            q[i] = std::move(keyed[i].second);
        return {};
    }
    if ((name == "unique" || name == "unique_index" || name == "max" || name == "min") &&
        c.isSystemCall()) {
        auto [expr, var] = std::get<1>(c.subroutine).getIteratorInfo();
        auto input = get(0);
        SVQueue result;
        std::set<V> seen;
        V best;
        auto append = [&](const V& key, const V& value) {
            if (var) f->slots[var] = value;
            auto score = expr ? eval(*expr, f) : value;
            if (name == "max" || name == "min") {
                if (result.empty() || (name == "max" ? score > best : score < best)) {
                    best = score;
                    result.clear();
                    result.push_back(value);
                }
            } else if (seen.insert(score).second)
                result.push_back(name == "unique" ? value : key);
        };
        if (input.isMap()) {
            for (auto& [key, v] : *input.map())
                append(key, v);
        } else
            for (size_t i = 0; i < input.size(); ++i)
                append(num(i), input.isQueue() ? input.queue()->at(i) : input.elements()[i]);
        if (var) f->slots.erase(var);
        return result;
    }
    if (name.starts_with("find") && c.isSystemCall()) {
        auto [predicate, var] = std::get<1>(c.subroutine).getIteratorInfo();
        auto input = get(0);
        SVQueue result;
        auto take = [&](const V& key, const V& value) {
            f->slots[var] = value;
            if (eval(*predicate, f).isTrue()) {
                if (name.starts_with("find_last")) result.clear();
                result.push_back(name.ends_with("index") ? key : value);
                return name.starts_with("find_first");
            }
            return false;
        };
        if (input.isMap()) {
            for (auto& [k, v] : *input.map())
                if (take(k, v)) break;
        } else {
            for (size_t i = 0; i < input.size(); ++i)
                if (take(num(i), input.isQueue() ? input.queue()->at(i) : input.elements()[i])) break;
        }
        f->slots.erase(var);
        return result;
    }
    if (name == "exists") return flag(target(0).map()->contains(get(1)));
    if (name == "first" || name == "last" || name == "next" || name == "prev") {
        auto& map = *target(0).map();
        auto& key = target(1);
        if (map.empty()) return num(0);
        auto it = map.begin();
        if (name == "last") it = std::prev(map.end());
        if (name == "next") it = map.upper_bound(key);
        if (name == "prev") {
            it = map.lower_bound(key);
            if (it == map.begin()) return num(0);
            --it;
        }
        if (it == map.end()) return num(0);
        key = it->first;
        return num(1);
    }
    if (name == "delete") {
        auto& value = target(0);
        if (value.isMap()) {
            if (a.size() > 1)
                value.map()->erase(get(1));
            else
                value.map()->clear();
        } else if (value.isQueue()) {
            auto& q = *value.queue();
            if (a.size() > 1) {
                auto i = integer(get(1));
                if (size_t(i) < q.size()) q.erase(q.begin() + i);
            } else
                q.clear();
        } else
            value = V::Elements{};
        return {};
    }
    if (name == "push_back" || name == "push_front" || name == "insert") {
        auto& q = *target(0).queue();
        if (name == "push_back")
            q.push_back(get(1));
        else if (name == "push_front")
            q.push_front(get(1));
        else {
            auto i = integer(get(1));
            if (size_t(i) <= q.size()) q.insert(q.begin() + i, get(2));
        }
        return {};
    }
    if (name == "pop_front" || name == "pop_back") {
        auto& q = *target(0).queue();
        if (q.empty()) return initial(*c.type);
        if (name == "pop_front") {
            auto v = q.front();
            q.pop_front();
            return v;
        }
        auto v = q.back();
        q.pop_back();
        return v;
    }
    fail(loc, "unsupported builtin " + std::string(name));
}
} // namespace wolvrix::svvm::runtime
